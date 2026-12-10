#include "graphics/host_gpu/renderer/gpuBreadcrumbs.h"

#include "common/assert.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/hackNotice.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/command_processor/computeDispatchOrigin.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/pm4.h"
#include "gpu_tiler_shaders/indirect_thread_dispatch_spv.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/image/imageInfo.h"
#include "graphics/host_gpu/renderer/dispatchGuard.h"
#include "graphics/host_gpu/renderer/opTimestamps.h"
#include "graphics/host_gpu/renderer/occlusionQueries.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "prx/libSceAgcDriver/Execution/include/FrameCaptureHook.hpp"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/rayTracingCheck.h"
#include "graphics/host_gpu/renderer/waveSplitCheck.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/native_backend/adapter/memoryTrackerBacking.h"
#include "graphics/native_backend/backend/vulkanBackend.h"
#include "graphics/native_backend/resourceBroker/resourceBroker.h"
#include "graphics/native_backend/production/productionBroker.h"
#include "graphics/native_backend/prefixScan.h"
#include "graphics/native_backend/visibility.h"
#include "graphics/native_backend/argsGen.h"
#include <unordered_map>
#include "graphics/host_gpu/renderer/renderContext.h"
#include "common/skipLog.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shader.h"
#include "kernel/eventQueue.h"
#include "kernel/memory.h"
#include "loader/game6Title.h"
#include "kernel/pthread.h"
#include "libs/errno.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <fmt/format.h>
#include <limits>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

// L3 shadow tokens (ENC-IMPL Phase 1): implemented host-side in KytyShim
// EntryGpu.cpp (minted by the stub30 builder, stamped at the submit seam).
// Declared here (no header owns this ABI) for the DispatchDirect 817d gate.
// Weak: in DLL mode the shim TU defining these is replaced by DllHost.cpp
// (no definitions); a null weak address then disables consumption instead
// of failing the link.
#if defined(__GNUC__) || defined(__clang__)
extern "C" __attribute__((weak)) bool AgcDriverL3BuilderShadowConsumeNext_nid_no_patch(
    std::uint64_t* builderSeq, std::uint64_t* submitSerial, std::uint32_t* ordinal, std::uint64_t* dataAddr,
    std::uint64_t* callerReturn, std::uint32_t* stamped);
extern "C" __attribute__((weak)) void AgcDriverL3BuilderShadowCounters_nid_no_patch(
    std::uint64_t* minted, std::uint64_t* dropped, std::uint64_t* rejectedAddr, std::uint64_t* unresolved,
    std::uint64_t* stamped);
#else
extern "C" bool AgcDriverL3BuilderShadowConsumeNext_nid_no_patch(std::uint64_t* builderSeq,
                                                                std::uint64_t* submitSerial, std::uint32_t* ordinal,
                                                                std::uint64_t* dataAddr, std::uint64_t* callerReturn,
                                                                std::uint32_t* stamped);
extern "C" void AgcDriverL3BuilderShadowCounters_nid_no_patch(std::uint64_t* minted, std::uint64_t* dropped,
                                                              std::uint64_t* rejectedAddr, std::uint64_t* unresolved,
                                                              std::uint64_t* stamped);
#endif

namespace Libs::Graphics {
static void NoteLinkedDispatch(const ShaderModule& module, PipelineCache::Pipeline& pipeline) {
#if defined(ANYPS5_KYTY)
	if (!module.linked_prepared || module.shared_variant || pipeline.linked_dispatch_noted) return;
	pipeline.linked_dispatch_noted = true;
	static const bool trace = [] {
		const char* value = std::getenv("KYTY_SHADER_VARIANT_LOG");
		return value != nullptr && (std::strcmp(value, "1") == 0 || std::strcmp(value, "2") == 0);
	}();
	if (trace) Log::WriteToConsoleAndLog(fmt::format("[kyty-variant] linked-dispatch shader={:016x} module={:016x}\n",
	                                                 module.info.shader_hash, module.id));
#endif
}

static bool FillSourcesDisjoint(std::span<const ShaderRecompiler::IR::DescriptorValue> sources,
                                 GuestRange destination, uint32_t output_buffer = UINT32_MAX) {
	for (uint32_t i = 0; i < sources.size(); ++i) {
		if (i == output_buffer) continue;
		const auto source = DecodeNativeDescriptor<ShaderBufferResource>(sources[i]);
		const auto bytes  = source.GetSize();
		if (source.Base48() < destination.End() && destination.address < source.Base48() + bytes)
			return false;
	}
	return true;
}

static bool MayWriteThroughDeviceAddresses(const ShaderRecompiler::IR::CompiledShaderInfo& program) {
	return program.has_address_writes ||
	       std::ranges::any_of(program.info.self_sized_buffers,
	                           [](const auto& buffer) { return buffer.written; }) ||
	       (program.bindings.descriptor_counts[static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::Buffers)] != 0 &&
	        std::ranges::any_of(program.info.buffers, [](const auto& buffer) {
		        return buffer.indirect_write_table;
	        }));
}

static bool PrepareSelfSizedBuffers(RenderContext& context, const ShaderStageRuntime& stage) {
	if (stage.module->info.info.self_sized_buffers.empty() || !context.CacheSelfSizedBuffers(stage)) {
		return false;
	}
	context.GetIndirectWriteTables().TrackWriteBitmap();
	return true;
}

static bool PrepareNativeRayTracing(RenderContext& context, const CommandRecorder& command,
                                    const HW::ComputeShaderInfo& cs_regs, const PreparedBindings& bindings,
                                    bool count_rays = false, bool note_guest = true) {
	auto& native_rt = *context.GetRayTracing();
	if (!native_rt.Enabled()) {
		return false;
	}
	const auto& module = *bindings.runtime->module;
	const auto& info   = module.info.info;
	if (RayTracing::TlasSource source; RayTracing::FindTlasSource(info, source)) {
		const auto& user     = cs_regs.cs_user_sgpr.value;
		const auto  prepare  = [&](const RayTracing::TlasSource& each, uint32_t index) {
			if (each.user_sgpr + 1 >= HW::UserSgprInfo::SGPRS_MAX) {
				native_rt.InvalidateContext(command, index);
				return;
			}
			const auto pointer = context.RayQueryUserPointer(each, user);
			native_rt.Prepare(command, pointer, each, bindings.flattened_srt, context.GetGpu().GetFrameNum(),
			                  module.info.shader_hash, count_rays, false, index);
		};
		prepare(source, 0);
		for (uint32_t index = 0; index < info.ray_query_extra_sources.size(); index++) {
			prepare(RayTracing::ExtraTlasSource(info.ray_query_extra_sources[index]), index + 1);
		}
		return true;
	}
	if (info.bvh && note_guest) {
		RayTracing::NoteGuestDispatch(RayTracing::GuestDispatch::Empty, module.info.shader_hash);
	}
	return false;
}

static bool PrepareIndirectWriteTargets(RenderContext& context, const PreparedBindings& bindings) {
	const auto& program = bindings.runtime->module->info;
	bool        prepared = false;
	for (const auto& resource: program.info.buffers) {
		if (!resource.indirect_write_table || resource.descriptor_index == UINT32_MAX ||
		    resource.descriptor_index >= bindings.buffer_sources.size()) {
			continue;
		}
		const auto& table = bindings.buffer_sources[resource.descriptor_index];
		if (table.address == 0 || table.size <= resource.indirect_table_offset) {
			continue;
		}
		prepared |= context.GetIndirectWriteTables().Prepare(
		    table.address + resource.indirect_table_offset,
		    table.size - resource.indirect_table_offset);
	}
	return prepared;
}

bool RenderExecutor::TryConsumeComputeMetaClear(const ShaderComputeInputInfo& input,
                                                const CommandBuffer&          buffer) {
	const auto& program   = input.stage.module->info;
	const auto& resources = *input.stage.resources;
	if (resources.buffers.size() != program.info.buffers.size()) {
		EXIT("compute runtime buffer count does not match shader metadata\n");
	}
	if (program.info.has_bitwise_xor) {
		return false;
	}
	auto& cache  = buffer.GetContext().GetTextureCache();
	bool  clears = false;
	for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
		if (!program.info.buffers[i].written) {
			continue;
		}
		const auto descriptor = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
		if (!cache.CoversMeta(descriptor.Base48(), descriptor.GetSize())) {
			return false;
		}
		clears = true;
	}
	if (!clears) {
		return false;
	}
	for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
		const auto& resource = program.info.buffers[i];
		if (!resource.written || resource.read) {
			const auto descriptor = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
			if (cache.IsMeta(descriptor.Base48())) {
				return false;
			}
		}
	}
	for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
		if (program.info.buffers[i].written) {
			const auto descriptor =
			    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
			(void)cache.ClearMeta({descriptor.Base48(), descriptor.GetSize()});
		}
	}
	return true;
}

bool ResolveComputeBufferFill(const ShaderComputeInputInfo& input, uint32_t group_x,
                              uint32_t group_y, uint32_t group_z, uint32_t mode,
                              ShaderBufferResource& resolved_descriptor, uint32_t& resolved_clear,
                              uint64_t& resolved_size) {
	const auto& resources = *input.stage.resources;
	const auto& fill      = resources.uniform_fill;
	if (fill.kind != ShaderRecompiler::IR::UniformFillKind::Buffer) {
		return false;
	}
	const auto element_size = fill.words * sizeof(uint32_t);
	const auto descriptor =
	    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[fill.resource]);
	constexpr std::array formats {
	    Prospero::BufferFormat::k32UInt, Prospero::BufferFormat::k32_32UInt,
	    Prospero::BufferFormat::k32_32_32UInt, Prospero::BufferFormat::k32_32_32_32UInt};
	if (descriptor.Stride() != element_size || descriptor.Format() != formats[fill.words - 1] ||
	    descriptor.SwizzleEnabled() || descriptor.IndexStride() != 0 || descriptor.AddTid() ||
	    descriptor.OutOfBounds() == 3 || descriptor.Base48() == 0) {
		return false;
	}
	if (input.threads_num[0] == 0 || input.threads_num[0] != fill.group_stride[0] ||
	    input.threads_num[1] != 1 || input.threads_num[2] != 1 || group_x == 0 || group_y != 1 ||
	    group_z != 1 || mode != (input.dispatch_thread_dimensions ? 0x61u : 0x41u)) {
		return false;
	}
	const uint64_t invocations = input.dispatch_thread_dimensions
	                                 ? group_x
	                                 : static_cast<uint64_t>(group_x) * input.threads_num[0];
	const auto     size        = descriptor.GetSize();
	const auto elements = descriptor.NumRecords();
	const bool covered = fill.bounded_elements != 0
	                         ? fill.bounded_elements == elements && invocations >= elements
	                         : invocations == elements;
	if (!covered || invocations > uint64_t {UINT32_MAX} + 1 || size == 0 || size > UINT32_MAX ||
	    (input.dispatch_thread_dimensions &&
	     (group_x % input.threads_num[0] != 0 || input.dispatch_threads_num[0] != group_x ||
	      input.dispatch_threads_num[1] != 1 || input.dispatch_threads_num[2] != 1))) {
		return false;
	}
	if (!FillSourcesDisjoint(resources.buffers, {descriptor.Base48(), size}, fill.resource))
		return false;
	resolved_descriptor = descriptor;
	resolved_clear      = fill.value;
	resolved_size       = size;
	return true;
}

bool RenderExecutor::ConsumeReplicate(const ShaderBufferResource& destination, const ShaderBufferResource& source,
                                      uint64_t count, uint64_t pattern, uint32_t group_x) {
	const auto plain = [](const ShaderBufferResource& buffer) {
		const auto format = buffer.Format();
		return buffer.Stride() == 4 && !buffer.SwizzleEnabled() && buffer.IndexStride() == 0 &&
		       !buffer.AddTid() && buffer.Base48() != 0 &&
		       (format == Prospero::BufferFormat::k32UInt ||
		        format == Prospero::BufferFormat::k32SInt ||
		        format == Prospero::BufferFormat::k32Float);
	};
	if (!plain(destination) || !plain(source) || destination.Format() != source.Format() ||
	    destination.DstSelX() != source.DstSelX() || uint64_t {group_x} * 64u < count ||
	    count > destination.NumRecords() || pattern > source.NumRecords() ||
	    !m_context.IsMapped(destination.Base48(), count * 4u) ||
	    !m_context.IsMapped(source.Base48(), pattern * 4u) ||
	    m_context.GetTextureCache().IsRegionRegistered(destination.Base48(), count * 4u))
		return false;
	auto& buffers = m_context.GetBufferCache();
	if (buffers.ReplicateBuffer(destination.Base48(), count, source.Base48(), pattern)) {
		m_replicated = {destination.Base48(), source.Base48(), count, pattern};
		return true;
	}
	const uint64_t bytes = count * 4u;
	if (pattern < count || (destination.Base48() < source.Base48() + bytes &&
	                        source.Base48() < destination.Base48() + bytes))
		return false;
	buffers.CopyBuffer(destination.Base48(), source.Base48(), bytes, false, false);
	buffers.ScheduleCopyFeedback(destination.Base48(), bytes);
	m_replicated = {destination.Base48(), source.Base48(), count, pattern};
	return true;
}

bool RenderExecutor::TryLinearCopy(const HW::ComputeShaderInfo& cs, uint32_t group_x, uint32_t group_y,
                                   uint32_t group_z, uint32_t mode) {
	const auto& regs = cs.cs_regs;
	if (regs.user_sgpr != 12 || mode != 0x41u || regs.wave_size != 64 || regs.num_thread_x != 64 ||
	    regs.num_thread_y != 1 || regs.num_thread_z != 1 || !regs.tgid_x_en || regs.tgid_y_en || regs.tgid_z_en ||
	    regs.tg_size_en || regs.tidig_comp_cnt != 0 || group_y != 1 || group_z != 1)
		return false;
	ShaderBufferResource source, destination, parameters;
	std::memcpy(source.fields, cs.cs_user_sgpr.value, sizeof(source.fields));
	std::memcpy(destination.fields, cs.cs_user_sgpr.value + 4, sizeof(destination.fields));
	std::memcpy(parameters.fields, cs.cs_user_sgpr.value + 8, sizeof(parameters.fields));
	std::array<uint32_t, 2> controls {};
	if (parameters.Base48() == 0 || (parameters.Base48() & 3u) != 0 || parameters.GetSize() < sizeof(controls) ||
	    !LibKernel::Memory::TryReadGpuCleanBacking(parameters.Base48(), controls.data(), sizeof(controls)))
		return false;
	return controls[0] != 0 && ConsumeReplicate(destination, source, controls[0], controls[1], group_x);
}


namespace {

// RAGE-native compute PoC state (Phase 3, COMPUTE_POC.md §3): process-lifetime
// backend/broker/pipeline for the buffer-fill arm. Env-gated by
// KYTY_NATIVE_BACKEND_COMPUTE (default off); any failure falls back to the
// frozen FillBuffer path with nothing recorded.
struct NativeComputeState {
	// Shared production stack borrowed from RenderContext when available;
	// owned_stack keeps the fallback stack alive otherwise. backing/broker
	// are non-owning pointers into whichever stack is active.
	std::unique_ptr<NativeBackend::ProductionBrokerStack>    owned_stack;
	NativeBackend::MemoryTrackerBackingStore*                backing = nullptr;
	NativeBackend::ResourceBroker*                           broker = nullptr;
	std::unique_ptr<NativeBackend::VulkanBackend>             backend;
	NativeBackend::ComputePipeline                            pipeline{};
	bool                                                     tried = false;
	bool                                                     failed = false;
	vk::DescriptorPool                                     pool = nullptr;
	std::uint32_t                                          sets_used = 0;
	std::mutex                                             mutex;
	std::unordered_map<std::uint64_t, NativeBackend::ResourceHandle> handles;
};

NativeComputeState& NativeComputeStateInstance() {
	static NativeComputeState state;
	return state;
}

bool NativeComputeEnsure(RenderContext& context) {
	auto& graphics = context.GetGraphics();
	auto& state = NativeComputeStateInstance();
	std::lock_guard lock(state.mutex);
	if (state.tried) return !state.failed;
	state.tried = true;
	const auto fail = [&](const char* what) {
		Log::WriteToConsoleAndLog(
		    fmt::format("native-backend compute: disabled ({}); frozen fill path unchanged\n", what));
		state.failed = true;
		return false;
	};
	if (auto* shared = context.GetNativeBroker(); shared != nullptr && shared->valid()) {
		state.backing = shared->backing_store();
		state.broker = shared->broker();
	} else {
		state.owned_stack = NativeBackend::CreateProductionBrokerStack(nullptr, nullptr, nullptr);
		if (!state.owned_stack || !state.owned_stack->valid()) return fail("broker stack");
		state.backing = state.owned_stack->backing_store();
		state.broker = state.owned_stack->broker();
	}
	const auto device = static_cast<VkDevice>(graphics.device);
	state.backend = std::make_unique<NativeBackend::VulkanBackend>(
	    device, NativeBackend::LoadVulkanDispatch(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr, device),
	    *state.broker);
	NativeBackend::ComputePipelineDesc desc {};
	desc.queue_family = graphics.queue_family;
	const auto props = graphics.GetPhysicalDeviceProperties();
	desc.device_tag = fmt::format("vendor:{:x} device:{:x}", props.vendorID, props.deviceID);
	desc.driver_tag = fmt::format("vendor:{:x} driver:{:x}", props.vendorID, props.driverVersion);
	const auto created = state.backend->CreateComputePipeline(desc);
	if (!created) return fail("pipeline creation");
	state.pipeline = created.value;
	vk::DescriptorPoolSize pool_size {};
	pool_size.type = vk::DescriptorType::eStorageBuffer;
	pool_size.descriptorCount = 4096;
	vk::DescriptorPoolCreateInfo pool_info {};
	pool_info.maxSets = 4096;
	pool_info.poolSizeCount = 1;
	pool_info.pPoolSizes = &pool_size;
	if (graphics.device.createDescriptorPool(&pool_info, nullptr, &state.pool) != vk::Result::eSuccess) {
		return fail("descriptor pool creation");
	}
	Log::WriteToConsoleAndLog("native-backend compute: native buffer-fill arm enabled (KYTY_NATIVE_BACKEND_COMPUTE)\n");
	return true;
}

bool NativeComputeRecordFill(CommandBuffer& command, Buffer& dst, std::uint64_t dst_offset, std::uint64_t addr,
                           std::uint64_t size, std::uint32_t value) {
	auto& state = NativeComputeStateInstance();
	std::lock_guard lock(state.mutex);
	if (state.broker == nullptr || state.backend == nullptr || !state.pipeline.valid()) return false;
	if (state.sets_used >= 4096) return false;
	auto& graphics = command.GetContext().GetGraphics();
	auto handle_it = state.handles.find(addr);
	if (handle_it == state.handles.end()) {
		NativeBackend::MemoryTrackerBackingStore::GuestRangeDescriptor descriptor {};
		descriptor.vaddr = addr;
		descriptor.size = size;
		descriptor.kind = NativeBackend::ResourceKind::Buffer;
		descriptor.residency = NativeBackend::ResidencyTier::DeviceLocal;
		descriptor.name = "native.compute.fill.dst";
		const auto backing = state.backing->RegisterGuestRange(std::move(descriptor));
		if (backing == 0) return false;
		const auto attached = state.broker->AttachResource(backing);
		if (!attached) return false;
		handle_it = state.handles.emplace(addr, attached.value).first;
	}
	vk::DescriptorSetLayout layout {state.pipeline.set_layout};
	vk::DescriptorSetAllocateInfo alloc_info {};
	alloc_info.descriptorPool = state.pool;
	alloc_info.descriptorSetCount = 1;
	alloc_info.pSetLayouts = &layout;
	vk::DescriptorSet set = nullptr;
	if (graphics.device.allocateDescriptorSets(&alloc_info, &set) != vk::Result::eSuccess) return false;
	++state.sets_used;
	vk::DescriptorBufferInfo buffer_info {};
	buffer_info.buffer = dst.Handle();
	buffer_info.offset = dst_offset;
	buffer_info.range = size;
	vk::WriteDescriptorSet write {};
	write.dstSet = set;
	write.descriptorType = vk::DescriptorType::eStorageBuffer;
	write.descriptorCount = 1;
	write.pBufferInfo = &buffer_info;
	graphics.device.updateDescriptorSets(1, &write, 0, nullptr);
	NativeBackend::PassDesc pass_desc {};
	pass_desc.id = {1};
	pass_desc.usages = {{handle_it->second, NativeBackend::AccessMode::ReadWrite,
	                     NativeBackend::PipelineStageAbstract::ComputeShader}};
	if (!state.backend->BeginPass(pass_desc)) return false;
	const auto elements = static_cast<std::uint32_t>(size / sizeof(std::uint32_t));
	if (elements == 0 || set == nullptr) {
		state.backend->EndPass();
		return false;
	}
	// RecordComputeFill validates all inputs before recording; those inputs
	// are fixed here, so success is deterministic in both direct and stream
	// modes. The stream stores the callable by value: capture scalars only.
	auto* const backend = state.backend.get();
	const auto* const pipeline = &state.pipeline;
	const auto vk_set = static_cast<VkDescriptorSet>(set);
	command.Handle().RecordRaw([backend, pipeline, vk_set, elements, value](vk::CommandBuffer c) {
		backend->RecordComputeFillReplay(static_cast<VkCommandBuffer>(c), *pipeline, vk_set, elements, value);
	});
	state.backend->EndPass();
	vk::MemoryBarrier barrier {};
	barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	barrier.dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eHostRead;
	command.Handle().pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
	                                 vk::PipelineStageFlagBits::eHost | vk::PipelineStageFlagBits::eAllCommands,
	                                 vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
	return true;
}

} // namespace

bool RenderExecutor::TryConsumeComputeFill(const ShaderComputeInputInfo& input,
                                          CommandBuffer& command, uint32_t group_x,
                                          uint32_t group_y, uint32_t group_z, uint32_t mode) {
	const auto& program   = input.stage.module->info;
	const auto& resources = *input.stage.resources;
	const auto& fill      = resources.uniform_fill;
	auto&       cache     = command.GetContext().GetTextureCache();
	if (fill.kind == ShaderRecompiler::IR::UniformFillKind::Replicate) {
		if (!(mode == 0x41u && !input.dispatch_thread_dimensions &&
		      input.threads_num[0] == 64 && input.threads_num[1] == 1 && input.threads_num[2] == 1 &&
		      group_y == 1 && group_z == 1))
			return false;
		const auto destination =
		    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[fill.resource]);
		const auto source =
		    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[fill.source]);
		return ConsumeReplicate(destination, source, fill.bounded_elements, fill.pattern_elements, group_x);
	}
	if (fill.kind == ShaderRecompiler::IR::UniformFillKind::Image) {
		if (mode != 0x41u || input.dispatch_thread_dimensions || fill.value > 255 ||
		    input.threads_num[2] != 1)
			return false;
		const auto  descriptor = DecodeNativeDescriptor<ShaderTextureResource>(resources.images[0]);
		const auto& resource   = program.info.images[0];
		if (descriptor.IsNull() || descriptor.Format() != Prospero::BufferFormat::k8UInt ||
		    descriptor.Type() != Prospero::ImageType::kColor2DArray || descriptor.MetaCompress() ||
		    descriptor.WriteCompress() || descriptor.BaseLevel() > descriptor.LastLevel() ||
		    descriptor.BaseLevel() > descriptor.MaxMip() ||
		    descriptor.BaseArray5() > descriptor.Depth() || descriptor.DstSelX() != 4)
			return false;
		const std::array extents {
		    std::max(1u, (descriptor.Width5() + 1u) >> descriptor.BaseLevel()),
		    std::max(1u, (descriptor.Height5() + 1u) >> descriptor.BaseLevel()),
		    descriptor.Depth() - descriptor.BaseArray5() + 1u};
		const std::array groups {group_x, group_y, group_z};
		for (uint32_t axis = 0; axis < 3; ++axis) {
			const uint64_t threads = input.threads_num[axis];
			if (threads == 0 || threads != fill.group_stride[axis] ||
			    groups[axis] != (extents[axis] + threads - 1) / threads ||
			    groups[axis] * threads > UINT32_MAX) return false;
		}
		const auto  binding     = ResolveTexture(resource, resources.images[0]);
		const auto& destination = binding.desc.info.data;
		if (!FillSourcesDisjoint(resources.buffers, destination)) return false;
		Common::ScopedLock lock {cache.m_lock};
		const auto&      image = cache.GetImage(binding.image_id);
		const auto&      view  = binding.desc.view_info;
		if (image.backing.format != vk::Format::eD32SfloatS8Uint || image.info.samples != 1 ||
		    image.info.stencil != destination || view.base_level >= image.backing.mip_levels ||
		    view.base_layer >= image.backing.layers || view.layer_count != extents[2] ||
		    view.layer_count > image.backing.layers - view.base_layer ||
		    std::max(1u, image.info.extent.width >> view.base_level) != extents[0] ||
		    std::max(1u, image.info.extent.height >> view.base_level) != extents[1]) return false;
		const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eStencil, view.base_level,
		                                       1, view.base_layer, view.layer_count};
		vk::ClearValue clear {};
		clear.depthStencil = vk::ClearDepthStencilValue {0.0f, fill.value};
		cache.ClearImage(command, binding.image_id, image.backing.format, range, clear);
		return true;
	}
	ShaderBufferResource descriptor;
	uint32_t             packed_clear = 0;
	uint64_t             size         = 0;
	if (!ResolveComputeBufferFill(input, group_x, group_y, group_z, mode, descriptor, packed_clear,
	                              size)) {
		return false;
	}
	const bool image_clear =
	    cache.ClearImageFromBuffer(command, descriptor.Base48(), size, packed_clear);
	if (!image_clear) {
		if ((descriptor.Base48() & 3u) != 0 || !m_context.IsMapped(descriptor.Base48(), size)) {
			return false;
		}
		if (cache.IsRegionRegistered(descriptor.Base48(), size)) {
			m_refused_fill = {descriptor.Base48(), size, packed_clear};
			return false;
		}
		bool native_done = false;
		const auto fill_groups = NativeBackend::ComputeFillGroupCount(static_cast<std::uint32_t>(size / 4));
		if (NativeBackend::ComputeEnabledFromEnv()) {
			static std::atomic<uint32_t> native_diag_logged {0};
			if (native_diag_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
				LOGF("native-backend compute eligibility: size=%llu groups=%u mode=0x%x thread_dims=%d "
				     "gpu_modified=%d shader=0x%016" PRIx64 "\n",
				     static_cast<unsigned long long>(size), fill_groups, mode,
				     input.dispatch_thread_dimensions ? 1 : 0,
				     m_context.GetBufferCache().IsRegionGpuModified(descriptor.Base48(), size) ? 1 : 0,
				     input.stage.module->info.shader_hash);
			}
		}
		if (size != 0 && (size % 4) == 0 && fill_groups <= m_context.GetGraphics().physical_device_properties.limits.maxComputeWorkGroupCount[0] &&
		    (mode == 0x41u || mode == 0x61u) &&
		    NativeBackend::ComputeEnabledFromEnv() && NativeComputeEnsure(m_context)) {
			auto& buffer_cache = m_context.GetBufferCache();
			{
				const bool gpu_modified = buffer_cache.IsRegionGpuModified(descriptor.Base48(), size);
				if (gpu_modified) {
					buffer_cache.NoteNativeFillWrite(descriptor.Base48(), size, packed_clear);
					cache.InvalidateMemoryFromGPU(descriptor.Base48(), size);
				} else {
					buffer_cache.NoteNativeFillWrite(descriptor.Base48(), size, packed_clear);
					buffer_cache.BeginNativeFillCpuPath(descriptor.Base48(), size);
				}
				auto [dst, dst_offset] = buffer_cache.ObtainRange(descriptor.Base48(), size, true, true);
				if (dst != nullptr && dst->HoldsOffsets(dst_offset, size)) {
					if (gpu_modified) cache.ProtectPendingImageWriteBacks(descriptor.Base48(), size);
					if (NativeComputeRecordFill(command, *dst, dst_offset, descriptor.Base48(), size, packed_clear)) {
						cache.ApplyPartialBufferCopy(descriptor.Base48(), size, *dst, dst_offset);
						cache.NoteMetaFill(descriptor.Base48(), size, packed_clear, false);
						native_done = true;
						m_context.GetCommandScheduler().NoteNativeDispatch();
						static std::atomic<uint32_t> native_fill_logged {0};
						if (native_fill_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
							LOGF("native-backend compute fill: native dispatch addr=0x%016" PRIx64 " size=%llu value=0x%08x gpu_modified=%d\n",
							     descriptor.Base48(), static_cast<unsigned long long>(size), packed_clear,
							     gpu_modified ? 1 : 0);
						}
					}
				}
			}
		}
		if (!native_done) {
			m_context.GetBufferCache().FillBuffer(descriptor.Base48(), size, packed_clear, false);
		}
	}
	static std::atomic<uint32_t> logged_clears {0};
	if (logged_clears.fetch_add(1, std::memory_order_relaxed) < 32) {
		LOGF("GraphicsRenderDispatchDirect: compute %s shader=0x%016" PRIx64
		     " addr=0x%016" PRIx64 " size=0x%016" PRIx64 " value=0x%08" PRIx32 "\n",
		     image_clear ? "image clear" : "buffer fill", input.stage.module->info.shader_hash,
		     descriptor.Base48(), size, packed_clear);
	}
	return true;
}

void RenderExecutor::CacheComputeDmaBases(const ShaderStageRuntime& stage) {
	const auto& info = stage.module->info.info;
	if (info.address_bases.empty() && info.user_address_bases.empty()) return;
	const auto back = [this](uint32_t low, uint32_t high) {
		const auto base = low | uint64_t {high} << 32u;
		if (base == 0) return;
		for (uint64_t index = 0; index <= 2; ++index) {
			const auto offset = index * BufferCache::CACHING_PAGESIZE;
			if (base > UINT64_MAX - offset) break;
			const auto page = base + offset;
			if (m_context.IsMapped(page, 1)) m_context.GetBufferCache().RequestDeviceRange(page, 1);
		}
	};
	const auto& flat = stage.resources->flattened_srt;
	const auto& user = stage.resources->user_data;
	for (const auto [low, high]: info.address_bases) {
		if (low < flat.size() && high < flat.size()) back(flat[low], flat[high]);
	}
	for (const auto [low, high]: info.user_address_bases) {
		if (low < user.size() && high < user.size()) back(user[low], user[high]);
	}
}

static void PrepareRayQuery(RenderContext& context, const ShaderStageRuntime& stage,
                            PreparedBindings& bindings) {
	const auto& program = stage.module->info;
	const auto  dword   = program.bindings.ray_query_dword;
	if (dword == ShaderRecompiler::IR::PushData::NoStart) return;
	const auto& flat       = stage.resources->flattened_srt;
	const auto [low, high] = program.info.ray_query_tlas;
	const auto address =
	    context.GetRayTracing()->Prepare(flat[low] | uint64_t {flat[high]} << 32u, context.GetGpu().GetFrameNum(), program.shader_hash);
	bindings.shader_data[dword]     = static_cast<uint32_t>(address);
	bindings.shader_data[dword + 1] = static_cast<uint32_t>(address >> 32u);
}

static std::array<uint32_t, 3> DeviceWorkGroups(const GraphicContext& graphics) {
	const auto& limits = graphics.GetPhysicalDeviceProperties().limits;
	return {std::max(limits.maxComputeWorkGroupCount[0], 1u), std::max(limits.maxComputeWorkGroupCount[1], 1u),
	        std::max(limits.maxComputeWorkGroupCount[2], 1u)};
}

// Guest-provided (and GPU-derived) indirect counts are not trusted. Clamp them
// to a policy bound well below the AMD X limit of INT32_MAX so a corrupt count
// cannot turn into a multi-minute dispatch that times out the graphics ring.
static DispatchGuard::Limits SafeWorkGroups(const GraphicContext& graphics) {
	const auto device = DeviceWorkGroups(graphics);
	const uint32_t raw[3] {device[0], device[1], device[2]};
	return DispatchGuard::MakeLimits(raw);
}

// Buffer-watch registration for one shader hash (KYTY_BUFFER_WATCH_SHADER,
// hex). Registers the prepared bindings' guest ranges once per run.
static uint64_t BufferWatchShaderHash() {
	static const uint64_t hash = [] -> uint64_t {
		const char* value = std::getenv("KYTY_BUFFER_WATCH_SHADER");
		if (value == nullptr || value[0] == '\0') return uint64_t {0};
		char*      end    = nullptr;
		const auto parsed = std::strtoull(value, &end, 16);
		return end != value ? parsed : uint64_t {0};
	}();
	return hash;
}

// Change-detected peek of the first dwords of a watched range from guest
// backing: names garbage-count corruption at bind time (Class R F-phase2).
static void PeekWatchRange(BufferCache& cache, uint64_t address, uint64_t size, uint64_t tick) {
	uint32_t pre[8] {};
	uint32_t words[8] {};
	const auto bytes = std::min<uint64_t>(size, sizeof(words));
	if (bytes < 4 || !LibKernel::Memory::TryReadBacking(address, pre, bytes)) return;
	// Device-truth compare: download first, then re-peek. Divergence between
	// pre (backing) and post (device) names slot/coherence corruption;
	// identical sane values point at a legitimately long data-dependent loop.
	(void)cache.DownloadMemorySync(address, std::min<uint64_t>(size, 4096));
	if (!LibKernel::Memory::TryReadBacking(address, words, bytes)) return;
	static std::mutex                                       peek_mutex;
	static std::unordered_map<uint64_t, std::array<uint32_t, 8>> last_values;
	std::scoped_lock lock(peek_mutex);
	auto&            last = last_values[address];
	bool             changed = false;
	bool             diverged = false;
	for (uint32_t i = 0; i < 8; ++i) {
		changed = changed || words[i] != last[i];
		diverged = diverged || words[i] != pre[i];
	}
	if (!changed && !diverged) return;
	last = *reinterpret_cast<const std::array<uint32_t, 8>*>(words);
	LOGF("[kyty-watch] peek addr=0x%016" PRIx64 " tick=%llu diverged=%d vals=%08x %08x %08x %08x "
	     "%08x %08x %08x %08x pre=%08x %08x %08x %08x\n",
	     address, static_cast<unsigned long long>(tick), diverged ? 1 : 0, words[0], words[1],
	     words[2], words[3], words[4], words[5], words[6], words[7], pre[0], pre[1], pre[2], pre[3]);
}

// Pointer-target watches (F4): fb3c-class kernels reach their real inputs
// (ticket C, staging S, nodes D, chain E) through guest pointers stored in
// the SRT struct buffer, not through the direct SSBO binds, so direct-range
// watches alone never see a corrupting transition. Scan the head of each
// bound buffer for aligned guest-heap qwords and watch a 64 KiB window (one
// mirror block, GuestMirror::MinBlockBits == 16) at each target.
//
// Candidate qwords are decoded like a buffer descriptor base (Base48 in
// shaderBindings.h): descriptor flag bits (stride/swizzle) sit above bit
// 48, so the raw qword is tried first, then its 48-bit masked form.
// Guest-heap VAs observed for this title are 0x10xxxxxxxx (37-bit, e.g.
// direct binds at 0x1073c56400); the previous [2^32, 2^33) window excluded
// every such pointer and matched only {small, 1} dword pairs instead.
static void ExtractPointerTargetWatches(BufferCache& cache, const PreparedBindings& bindings, uint64_t tick) {
	constexpr uint64_t kScanBytes   = 4096;
	constexpr uint64_t kWindowBytes = uint64_t {1} << 16;
	constexpr size_t   kMaxTargets  = 16;
	constexpr uint64_t kPtrMask48   = UINT64_C(0x0000ffffffffffff);
	// Relaxed lower bound: descriptor-masked bases (Base48) of the real D/E
	// buffers can land below the 0x1000000000 heap floor (6781 SRT dump:
	// candidates 0x150c9880/0xd21d9070 at +128/+136 masked). False positives
	// are bounded by the 16-target cap and FIFO watch eviction.
	constexpr uint64_t kHeapMin     = UINT64_C(0x10000000);
	// Guest mirror span reaches ~0x1617000001 (6781 dump): D/E descriptor
	// VAs near 0xb4150c9880 / 0xfbd21d9070 exceed the old 128GB ceiling.
	constexpr uint64_t kHeapMax     = UINT64_C(0x20000000000);
	constexpr auto     in_heap      = [](uint64_t value) { return value >= kHeapMin && value < kHeapMax; };
	struct ScannedSource {
		uint64_t                          address = 0;
		uint64_t                          bytes   = 0;
		std::array<uint8_t, kScanBytes>   data {};
	};
	std::vector<ScannedSource> scanned;
	for (const auto& src: bindings.buffer_sources) {
		if (src.size < sizeof(uint64_t) || src.address == 0) continue;
		bool duplicate = false;
		for (const auto& seen: scanned) duplicate = duplicate || seen.address == src.address;
		if (duplicate) continue;
		const uint64_t bytes = std::min(src.size, kScanBytes);
		// Download-first (as PeekWatchRange): device bytes, not stale backing.
		(void)cache.DownloadMemorySync(src.address, bytes);
		ScannedSource scan {.address = src.address, .bytes = bytes};
		if (!LibKernel::Memory::TryReadBacking(src.address, scan.data.data(), bytes)) continue;
		{
			// SRT qword dump (once per source address): names the D/E pointer
			// fields even when extraction range checks reject them.
			static std::mutex                          dump_mutex;
			static std::unordered_set<uint64_t>        dumped;
			bool                                       fresh = false;
			{
				std::scoped_lock lock(dump_mutex);
				fresh = dumped.insert(scan.address).second;
			}
			if (fresh && scan.bytes >= 256) {
				// Full first-256B SRT dump (once per source): locate the real
				// D/E pointer fields by value pattern.
				for (uint32_t row = 0; row < 4; ++row) {
				uint64_t q[8] {};
				std::memcpy(q, scan.data.data() + row * 64, sizeof(q));
				LOGF("[kyty-watch] srt512 src=0x%016" PRIx64 " row=%u q=%016" PRIx64 " %016" PRIx64 " %016" PRIx64
				     " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %016" PRIx64 " tick=%llu\n",
				     scan.address, row, q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7],
				     static_cast<unsigned long long>(tick));
				}
			}
			{
				// q88/q96 change tracking (D/E pointer fields per VISIBILITY.md).
				if (scan.bytes >= 104) {
					uint64_t q88 = 0, q96 = 0;
					std::memcpy(&q88, scan.data.data() + 88, sizeof(q88));
					std::memcpy(&q96, scan.data.data() + 96, sizeof(q96));
					static std::mutex                    change_mutex;
					static std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> last_q;
					std::scoped_lock                     lock(change_mutex);
					auto&                                last = last_q[scan.address];
					if (last.first != q88 || last.second != q96) {
						LOGF("[kyty-watch] srt-q88q96 src=0x%016" PRIx64 " q88=0x%016" PRIx64 " q96=0x%016" PRIx64
						     " tick=%llu\n",
						     scan.address, q88, q96, static_cast<unsigned long long>(tick));
						last = {q88, q96};
					}
				}
			}
		}
		scanned.push_back(std::move(scan));
	}
	if (scanned.empty()) return;
	struct Target {
		uint64_t address = 0;
		uint64_t raw     = 0;
		uint64_t source  = 0;
		uint64_t offset  = 0;
	};
	std::array<Target, kMaxTargets> targets {};
	size_t                          target_count = 0;
	const auto consider = [&](const ScannedSource& scan, uint64_t offset) {
		if (target_count >= kMaxTargets || offset + sizeof(uint64_t) > scan.bytes) return;
		uint64_t raw = 0;
		std::memcpy(&raw, scan.data.data() + offset, sizeof(raw));
		const uint64_t masked = raw & kPtrMask48;
		const uint64_t value  = in_heap(raw) ? raw : masked;
		if (!in_heap(value)) return;
		// Skip self-references into the scanned source itself (SRT struct
		// stores pointers to its own interior; they waste target slots).
		if (value >= scan.address && value < scan.address + scan.bytes) return;
		for (size_t i = 0; i < target_count; ++i) {
			if (targets[i].address == value) return;
		}
		targets[target_count++] = {.address = value, .raw = raw, .source = scan.address, .offset = offset};
	};
	// SRT pointer offsets first (VISIBILITY.md §2: +56 C, +72 S, +88 D,
	// +96 E); a generic aligned-qword scan then fills any remaining slots.
	// +104..+184 added from the 6781 SRT dump (descriptor-encoded D/E
	// pointer candidates live there, not at +88/+96 raw qword pointers).
	// +8/+16 carry the descriptor-encoded D/E buffer VAs (6781 SRT dump);
	// +88/+96 proven non-pointers (0 / 1.0f) on the main SRT - kept last.
	constexpr uint64_t kKnownOffsets[] = {56, 72, 8, 16, 128, 136, 176, 184, 104, 112, 120, 144, 168, 88, 96};
	for (const auto& scan: scanned) {
		for (const uint64_t offset: kKnownOffsets) consider(scan, offset);
	}
	for (const auto& scan: scanned) {
		for (uint64_t offset = 0; offset + sizeof(uint64_t) <= scan.bytes && target_count < kMaxTargets;
		     offset += sizeof(uint64_t)) {
			consider(scan, offset);
		}
	}
	for (size_t i = 0; i < target_count; ++i) {
		const auto& target = targets[i];
		if (cache.AddBufferWatch(target.address, kWindowBytes, "watch-ptr-target")) {
			const uint64_t high_bits = target.raw >> 48u;
			if (high_bits != 0) {
				LOGF("[kyty-watch] ptr-target addr=0x%016" PRIx64 " size=0x%016" PRIx64 " from srt_off=+%llu "
				     "src=0x%016" PRIx64 " tick=%llu raw=0x%016" PRIx64 " hi=0x%04" PRIx64 "\n",
				     target.address, kWindowBytes,
				     static_cast<unsigned long long>(target.offset), target.source,
				     static_cast<unsigned long long>(tick), target.raw, high_bits);
			} else {
				LOGF("[kyty-watch] ptr-target addr=0x%016" PRIx64 " size=0x%016" PRIx64 " from srt_off=+%llu "
				     "src=0x%016" PRIx64 " tick=%llu\n",
				     target.address, kWindowBytes,
				     static_cast<unsigned long long>(target.offset), target.source,
				     static_cast<unsigned long long>(tick));
			}
		}
	}
}

// Writer attribution: log dispatches whose bound buffers intersect watched
// ranges (candidate producers of watched data). Throttled per shader.
static void NoteWatchWriterCandidate(BufferCache& cache, const PreparedBindings& bindings, uint64_t shader_hash,
                                     uint64_t tick) {
	if (!cache.HasBufferWatch()) return;
	for (const auto& src: bindings.buffer_sources) {
		if (src.size != 0 && cache.WatchIntersects(src.address, src.size)) {
			static std::atomic<uint64_t>                writer_logged {0};
			static std::unordered_map<uint64_t, uint64_t> last_tick_by_shader;
			static std::mutex                             writer_mutex;
			{
				std::scoped_lock lock(writer_mutex);
				if (writer_logged.load(std::memory_order_relaxed) >= 512) return;
				auto& last = last_tick_by_shader[shader_hash];
				if (tick - last < 1) return;
				last = tick;
				writer_logged.fetch_add(1, std::memory_order_relaxed);
			}
			LOGF("[kyty-watch] writer-candidate shader=0x%016" PRIx64 " tick=%llu addr=0x%016" PRIx64
			     " size=0x%016" PRIx64 "\n",
			     shader_hash, static_cast<unsigned long long>(tick), src.address,
			     static_cast<uint64_t>(src.size));
			return;
		}
	}
}

static void MaybeRegisterBufferWatch(BufferCache& cache, const PreparedBindings& bindings, uint64_t shader_hash,
                                     uint64_t tick, uint64_t args_addr = 0) {
	const uint64_t want = BufferWatchShaderHash();
	if (want == 0 || shader_hash != want) return;
	static std::atomic_bool registered {false};
	const bool              first_registration = !registered.exchange(true, std::memory_order_relaxed);
	// Re-added every bind (exact dedupe is a no-op while registered) so a
	// direct range FIFO-evicted by the ptr-target cap is restored next bind.
	for (const auto& src: bindings.buffer_sources) {
		cache.AddBufferWatch(src.address, src.size, "watch-shader");
	}
	if (first_registration) {
		LOGF("[kyty-watch] registered for shader 0x%016" PRIx64 "\n",
		     static_cast<unsigned long long>(shader_hash));
	}
	ExtractPointerTargetWatches(cache, bindings, tick);
	for (const auto& src: bindings.buffer_sources) {
		PeekWatchRange(cache, src.address, src.size, tick);
	}
	if (args_addr != 0) {
		PeekWatchRange(cache, args_addr, sizeof(vk::DispatchIndirectCommand), tick);
	}
}

// Guest ranges of a prepared binding set (+ optional extra range), for the
// dependency registry (Workstream B). Thread-local scratch span.
static std::span<const std::pair<uint64_t, uint64_t>> ProducerRangesOf(const PreparedBindings& bindings,
                                                                      uint64_t            extra_addr = 0,
                                                                      uint64_t            extra_size = 0) {
	static thread_local std::vector<std::pair<uint64_t, uint64_t>> ranges;
	ranges.clear();
	for (const auto& src: bindings.buffer_sources) {
		if (src.size != 0) ranges.emplace_back(src.address, src.size);
	}
	if (extra_addr != 0 && extra_size != 0) {
		ranges.emplace_back(extra_addr, extra_size);
	}
	return ranges;
}

static std::span<const std::pair<uint64_t, uint64_t>> ProducerRangesOf(
    const std::vector<ShaderRecompiler::IR::DescriptorValue>& buffers) {
	static thread_local std::vector<std::pair<uint64_t, uint64_t>> ranges;
	ranges.clear();
	for (const auto& value: buffers) {
		const auto descriptor = DecodeNativeDescriptor<ShaderBufferResource>(value);
		if (descriptor.Base48() != 0 && descriptor.GetSize() != 0) {
			ranges.emplace_back(descriptor.Base48(), descriptor.GetSize());
		}
	}
	return ranges;
}

// Consumer-side dependency ranges (Workstream B v2): bound buffer sources
// plus the shader's BDA/DMA windows, computed exactly like the track_writes
// lambda in RenderContext::PrepareShaderBda (base-before .. base+last per
// program.info.dma_windows, plus the 48-bit masked-base alias). A consumer
// that reaches producer data through device addresses must be gated just
// like one binding it as an SSBO. Windows whose base register cannot be
// resolved or would overflow are skipped (conservative miss, logged nowhere:
// the SSBO ranges still gate the common case).
// Producer-side ranges for a skipped dispatch: decoded bound buffers plus
// DMA-window reaches (BDA-written outputs are not in buffer_sources; fb3c
// producers write through BDA pointers - B4b).
static std::span<const std::pair<uint64_t, uint64_t>> ProducerRangesOfStage(const ShaderStageRuntime& stage) {
	static thread_local std::vector<std::pair<uint64_t, uint64_t>> ranges;
	ranges.clear();
	if (stage.module == nullptr || stage.resources == nullptr) return ranges;
	const auto& program = stage.module->info;
	for (const auto& value: stage.resources->buffers) {
		const auto descriptor = DecodeNativeDescriptor<ShaderBufferResource>(value);
		if (descriptor.Base48() != 0 && descriptor.GetSize() != 0) {
			ranges.emplace_back(descriptor.Base48(), descriptor.GetSize());
		}
	}
	const auto& user = stage.resources->user_data;
	for (const auto& window: program.info.dma_windows) {
		const auto index = uint64_t {window.base_register} - program.user_data_base;
		if (window.base_register < program.user_data_base || index + 1u >= user.size()) {
			continue;
		}
		const auto base   = user[index] | (uint64_t {user[index + 1u]} << 32u);
		const auto before = static_cast<uint64_t>(-window.first) + 8u;
		if (base < before || base > UINT64_MAX - window.last) {
			continue;
		}
		ranges.emplace_back(base - before, before + window.last);
		const auto buffer_base = base & UINT64_C(0x0000ffffffffffff);
		if (base != buffer_base) {
			const auto first = buffer_base > before ? buffer_base - before : 0;
			ranges.emplace_back(first, buffer_base + window.last - first);
		}
	}
	return ranges;
}

static std::span<const std::pair<uint64_t, uint64_t>> ConsumerRangesOf(const ShaderStageRuntime& stage,
                                                                       const PreparedBindings&   bindings,
                                                                       uint64_t extra_addr = 0,
                                                                       uint64_t extra_size = 0) {
	static thread_local std::vector<std::pair<uint64_t, uint64_t>> ranges;
	ranges.clear();
	const auto bound = ProducerRangesOf(bindings);
	ranges.insert(ranges.end(), bound.begin(), bound.end());
	if (extra_addr != 0 && extra_size != 0) {
		ranges.emplace_back(extra_addr, extra_size);
	}
	if (stage.module != nullptr && stage.resources != nullptr) {
		const auto& program = stage.module->info;
		const auto& user    = stage.resources->user_data;
		for (const auto& window: program.info.dma_windows) {
			const auto index = uint64_t {window.base_register} - program.user_data_base;
			if (window.base_register < program.user_data_base || index + 1u >= user.size()) {
				continue;
			}
			const auto base   = user[index] | (uint64_t {user[index + 1u]} << 32u);
			const auto before = static_cast<uint64_t>(-window.first) + 8u;
			if (base < before || base > UINT64_MAX - window.last) {
				continue;
			}
			ranges.emplace_back(base - before, before + window.last);
			const auto buffer_base = base & UINT64_C(0x0000ffffffffffff);
			if (base != buffer_base) {
				const auto first = buffer_base > before ? buffer_base - before : 0;
				ranges.emplace_back(first, buffer_base + window.last - first);
			}
		}
	}
	return ranges;
}

static std::array<uint32_t, 3> SafeWorkGroupArray(const GraphicContext& graphics) {
	const auto limits = SafeWorkGroups(graphics);
	return {limits.axis[0], limits.axis[1], limits.axis[2]};
}

static void BindSharedMemory(RenderContext& context, ShaderComputeInputInfo& input,
                             PreparedBindings& bindings) {
	if (input.stage.module->info.bindings.descriptor_counts[
	        static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::SharedMemory)] == 0) {
		return;
	}
	auto& cache = context.GetBufferCache();
	const auto groups = DeviceWorkGroups(context.GetGraphics());
	for (uint32_t axis = 0; axis < 3u; ++axis) {
		input.workgroup_counts[axis] = std::min(input.workgroup_counts[axis], groups[axis]);
	}
	auto& storage = cache.GetUtilityBuffer(MemoryUsage::DeviceLocal);
	const auto limit = std::min<uint64_t>(storage.Size(),
	    context.GetGraphics().GetPhysicalDeviceProperties().limits.maxStorageBufferRange);
	uint64_t size = sizeof(uint32_t);
	if (std::ranges::find(input.workgroup_counts, 0u) == std::end(input.workgroup_counts)) {
		size = uint64_t {input.lds_size_dwords} * sizeof(uint32_t);
		EXIT_IF(size == 0 || size > limit);
		for (const auto count: input.workgroup_counts) {
			EXIT_IF(size > limit / count);
			size *= count;
		}
	}
	bindings.shared_memory = {storage.Handle(), 0, size};
}

static uint32_t BindIndirectSharedMemory(RenderContext& context, const ShaderComputeInputInfo& input,
                                         PreparedBindings& bindings) {
	if (input.stage.module->info.bindings.descriptor_counts[
	        static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::SharedMemory)] == 0) return 0;
	auto& storage = context.GetBufferCache().GetUtilityBuffer(MemoryUsage::DeviceLocal);
	const auto limit = std::min<uint64_t>(storage.Size(), context.GetGraphics().GetPhysicalDeviceProperties().limits.maxStorageBufferRange);
	const uint64_t bytes = uint64_t {input.lds_size_dwords} * sizeof(uint32_t);
	EXIT_IF(bytes == 0 || bytes > limit);
	bindings.shared_memory = {storage.Handle(), 0, limit};
	return static_cast<uint32_t>(limit / bytes);
}

static bool HasStorageWrites(const ShaderComputeInputInfo& input_info,
                             const PreparedBindings&       bindings, bool indirect_writes) {
	const auto& images = input_info.stage.module->info.info.images;
	return bindings.shared_memory.buffer != nullptr || HasShaderBufferWrites(input_info.stage) ||
	       indirect_writes ||
	       std::ranges::any_of(images, [](const auto& image) {
		       return image.written &&
			          image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Storage;
	       });
}

RayTracingCheck& RenderExecutor::RtCheck() {
	if (m_rt_check == nullptr) {
		m_rt_check = std::make_shared<RayTracingCheck>(m_context);
	}
	return *m_rt_check;
}

WaveSplitCheck& RenderExecutor::SplitCheck() {
	if (m_split_check == nullptr) {
		m_split_check = std::make_shared<WaveSplitCheck>(m_context);
	}
	return *m_split_check;
}

bool RenderExecutor::BeginGenericCheck(const ShaderComputeInputInfo& exact, const CommandBuffer& buffer,
                                       ShaderComputeInputInfo& generic, ShaderRecompiler::IR::ResourceSnapshot& aligned) {
	static const bool enabled = [] {
		const char* setting = std::getenv("KYTY_GENERIC_COMPUTE_CHECK");
		return setting != nullptr && std::string_view(setting) == "1";
	}();
	if (!enabled) return false;
	if (!m_generic_check) m_generic_check = std::make_shared<WaveSplitCheck>(m_context, true);
	generic = exact;
	return m_context.GetPipelineCache().GetGenericCheckStage(exact.stage, generic.stage, aligned) &&
	       m_generic_check->Sample(*exact.stage.module, exact, buffer) &&
	       m_generic_check->Begin(*generic.stage.module, *exact.stage.module);
}

// L3-SCAN4 shared dispatch-site implementation (record lambda + thin sites).
// Extracted verbatim from the DispatchDirect record lambda (L3-SCAN3) with
// only mechanical substitutions (guest segments / scheduler / RA inputs)
// plus the ENC2 §6.1 builder-RA conjunction on the replacement arm.
NativeBackend::PrefixScanSiteOutcome NativeBackend::TryPrefixScanAtDispatchSite(
    const PrefixScanSiteInput& input) {
	if (!PrefixScanIntegrationEnabled() || input.command_buffer == nullptr || input.graphics == nullptr ||
	    input.buffer_cache == nullptr || input.scheduler == nullptr || input.suspect) {
		return PrefixScanSiteOutcome::Guest;
	}
	auto&       graphics  = *input.graphics;
	auto&       cache     = *input.buffer_cache;
	auto&       scheduler = *input.scheduler;
	const auto  vk_buffer = input.command_buffer->Handle();
	const auto& segments  = input.segments;
	const uint32_t subgroup_size = input.subgroup_size;
	const uint32_t (&groups)[3]  = input.groups;
	static std::atomic<uint64_t> scan_seen {0};
	const uint64_t dispatch_index    = scan_seen.fetch_add(1, std::memory_order_relaxed);
	const bool     sampled_shadow    = PrefixScanShadowEnabled() && (dispatch_index % 64 == 0);
	const bool     replace_candidate = PrefixScanReplaceEnabled() && !sampled_shadow;
	if (!sampled_shadow && !replace_candidate) {
		return PrefixScanSiteOutcome::Guest;
	}
	static std::atomic<uint64_t> ra_match {0};
	static std::atomic<uint64_t> ra_mismatch {0};
	static std::atomic<uint64_t> ra_unknown {0};
	static std::atomic<uint64_t> hist[6] {};
	static std::atomic<uint64_t> scan_ops {0};
	static std::atomic<uint64_t> branch_init {0};
	static std::atomic<uint64_t> branch_merge {0};
	static std::atomic<uint64_t> replaced_ops {0};
	static std::atomic<uint64_t> replace_fallback[32] {};
	static std::atomic<uint64_t> last_a_b {UINT64_MAX};
	static NativeBackend::PrefixScanPipeline scan_pipeline {};
	static NativeBackend::PrefixScanPipeline preamble_pipeline {};
	static NativeBackend::VulkanDispatch scan_dispatch {};
	static vk::DescriptorPool scan_pool = nullptr;
	static bool scan_tried               = false;
	static bool scan_failed              = false;
	static bool preamble_tried           = false;
	static bool preamble_failed          = false;
	static bool common_tried             = false;
	const auto note_op = [&] {
		if (scan_ops.fetch_add(1, std::memory_order_relaxed) % 1000 == 999) {
			LOGF("[prefixscan] hist ops=%llu b0=%llu b1_8=%llu b9_64=%llu "
			     "b65_1024=%llu bgt1024=%llu unproven=%llu branch_init=%llu "
			     "branch_merge=%llu replaced=%llu ra_match=%llu ra_miss=%llu ra_unknown=%llu\n",
			     static_cast<unsigned long long>(scan_ops.load()),
			     static_cast<unsigned long long>(hist[0].load()),
			     static_cast<unsigned long long>(hist[1].load()),
			     static_cast<unsigned long long>(hist[2].load()),
			     static_cast<unsigned long long>(hist[3].load()),
			     static_cast<unsigned long long>(hist[4].load()),
			     static_cast<unsigned long long>(hist[5].load()),
			     static_cast<unsigned long long>(branch_init.load()),
			     static_cast<unsigned long long>(branch_merge.load()),
			     static_cast<unsigned long long>(replaced_ops.load()),
			     static_cast<unsigned long long>(ra_match.load()),
			     static_cast<unsigned long long>(ra_mismatch.load()),
			     static_cast<unsigned long long>(ra_unknown.load()));
		}
	};
	const auto note_fallback = [&](NativeBackend::PrefixScanReject reason, const char* what) {
		const uint32_t index = static_cast<uint32_t>(reason) < 32
		                           ? static_cast<uint32_t>(reason)
		                           : 31u;
		const uint64_t n = replace_fallback[index].fetch_add(1, std::memory_order_relaxed) + 1;
		if (replace_candidate && n <= 8) {
			LOGF("[prefixscan-replace] fallback reason=%s (%s) tick=%llu n=%llu\n",
			     NativeBackend::PrefixScanRejectName(reason), what,
			     static_cast<unsigned long long>(
			         scheduler.CurrentTick()),
			     static_cast<unsigned long long>(n));
		}
	};
	// L3-SCAN6: shared dispatch-table/pool init, then the scan
	// pipeline (subgroup-64 gated, only needed when the scan runs)
	// and the preamble pipeline (no subgroup gate, always needed:
	// the guest preamble+tail run on every 817d dispatch).
	const auto ensure_common = [&]() -> bool {
		if (!common_tried) {
			common_tried = true;
			const VkDevice device = static_cast<VkDevice>(graphics.device);
			scan_dispatch        = NativeBackend::LoadVulkanDispatch(
			    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr, device);
			vk::DescriptorPoolSize pool_size {vk::DescriptorType::eStorageBuffer, 8192};
			vk::DescriptorPoolCreateInfo pool_info {};
			pool_info.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet;
			pool_info.maxSets = 4096;
			pool_info.poolSizeCount = 1;
			pool_info.pPoolSizes = &pool_size;
			if (graphics.device.createDescriptorPool(&pool_info, nullptr, &scan_pool) !=
			    vk::Result::eSuccess) {
				scan_failed     = true;
				preamble_failed = true;
				LOGF("[prefixscan] descriptor pool creation failed\n");
			}
		}
		return scan_pool != nullptr && scan_dispatch.cmd_bind_pipeline != nullptr &&
		       scan_dispatch.cmd_bind_descriptor_sets != nullptr &&
		       scan_dispatch.cmd_push_constants != nullptr && scan_dispatch.cmd_dispatch != nullptr &&
		       scan_dispatch.cmd_pipeline_barrier != nullptr;
	};
	const auto ensure_scan_pipeline = [&]() -> bool {
		if (!ensure_common()) return false;
		if (!scan_tried) {
			scan_tried = true;
			const VkDevice device = static_cast<VkDevice>(graphics.device);
			const auto created = NativeBackend::CreatePrefixScanPipeline(
			    device, scan_dispatch, subgroup_size);
			if (!created) {
				scan_failed = true;
				LOGF("[prefixscan] scan pipeline creation failed: %s\n", created.message.c_str());
			} else {
				scan_pipeline = created.value;
			}
		}
		return !scan_failed && scan_pipeline.valid();
	};
	const auto ensure_preamble_pipeline = [&]() -> bool {
		if (!ensure_common()) return false;
		if (!preamble_tried) {
			preamble_tried = true;
			const VkDevice device = static_cast<VkDevice>(graphics.device);
			const auto created = NativeBackend::CreatePrefixScanPreamblePipeline(
			    device, scan_dispatch);
			if (!created) {
				preamble_failed = true;
				LOGF("[prefixscan] preamble pipeline creation failed: %s\n", created.message.c_str());
			} else {
				preamble_pipeline = created.value;
			}
		}
		return !preamble_failed && preamble_pipeline.pipeline != nullptr &&
		       preamble_pipeline.layout != nullptr && preamble_pipeline.set_layout != nullptr;
	};
	// ENC2 §6.1 replacement gate: hash (caller) AND dominant builder RA.
	// Shadow (sampled) does not require RA; replacement does. RA==0 means
	// the origin ring had no exact match (or origins env off): fail safe.
	if (replace_candidate) {
		if (input.builder_ra == kPrefixScanDominantBuilderRa) {
			ra_match.fetch_add(1, std::memory_order_relaxed);
		} else {
			const uint64_t n_ra = (input.builder_ra == 0 ? ra_unknown : ra_mismatch).fetch_add(1, std::memory_order_relaxed) + 1;
			note_fallback(NativeBackend::PrefixScanReject::InvalidArgument, "ra-gate");
			if (n_ra <= 8) {
				LOGF("[prefixscan-replace] ra-gate miss builder_ra=0x%016" PRIx64 " tick=%llu n=%llu\n",
				     input.builder_ra,
				     static_cast<unsigned long long>(scheduler.CurrentTick()),
				     static_cast<unsigned long long>(n_ra));
			}
			note_op();
			return PrefixScanSiteOutcome::Guest;
		}
	}
	const auto run = [&]() -> NativeBackend::PrefixScanSiteOutcome {
		if (groups[0] != 1 || groups[1] != 1 || groups[2] != 1) {
			hist[5].fetch_add(1, std::memory_order_relaxed);
			note_fallback(NativeBackend::PrefixScanReject::InvalidArgument, "dispatch-geometry");
			return NativeBackend::PrefixScanSiteOutcome::Guest;
		}
		// A identification: 256B source if present, else largest
		// (L3-SCAN2 heuristic); all other bindings are derived
		// rigorously from downloaded A qwords below.
		int32_t  a_index = -1;
		int32_t  b_index = -1;
		uint64_t b_size  = 0;
		for (uint32_t i = 0; i < segments.size(); ++i) {
			const auto& src = segments[i];
			if (src.size == 256 && a_index < 0) a_index = static_cast<int32_t>(i);
			if (src.size > b_size) {
				b_size  = src.size;
				b_index = static_cast<int32_t>(i);
			}
		}
		if (a_index < 0) a_index = b_index;
		if (a_index < 0 || b_index < 0 ||
		    segments[static_cast<size_t>(a_index)].size < 256) {
			hist[5].fetch_add(1, std::memory_order_relaxed);
			note_fallback(NativeBackend::PrefixScanReject::NullBuffer, "a-identification");
			return NativeBackend::PrefixScanSiteOutcome::Guest;
		}
		const auto& a_src = segments[static_cast<size_t>(a_index)];
		const uint64_t selection =
		    (static_cast<uint64_t>(static_cast<uint32_t>(a_index)) << 32u) |
		    static_cast<uint32_t>(b_index);
		if (selection != last_a_b.exchange(selection, std::memory_order_relaxed)) {
			LOGF("[prefixscan] A=buf[%d] B=buf[%d] (sources=%zu)\n", a_index, b_index,
			     segments.size());
		}
		const uint64_t a_base = a_src.address;
		(void)cache.DownloadMemorySync(a_base, 256);
		std::array<uint32_t, 64> a_words {};
		if (!LibKernel::Memory::TryReadBacking(a_base, a_words.data(), sizeof(a_words))) {
			hist[5].fetch_add(1, std::memory_order_relaxed);
			note_fallback(NativeBackend::PrefixScanReject::InvalidArgument, "a-readback");
			return NativeBackend::PrefixScanSiteOutcome::Guest;
		}
		// Guest pointers (u64 wrap, as in the shader): B_pre
		// nominal = A+qword(A+32), effective rows at +64 (L3-SCAN5);
		// B_scan = A+qword(A+80) (only used when s2).
		const uint64_t q32 = uint64_t {a_words[32 / 4]} | uint64_t {a_words[36 / 4]} << 32u;
		const uint64_t q80 = uint64_t {a_words[80 / 4]} | uint64_t {a_words[84 / 4]} << 32u;
		const uint64_t bpre_nominal = a_base + q32;
		const uint64_t bpre_eff     = bpre_nominal + NativeBackend::kPrefixScanPreambleRowBaseOffsetBytes;
		const uint64_t bscan_guest  = a_base + q80;
		const uint32_t a24_w0       = a_words[24 / 4];
		const bool     s2           = (a24_w0 & 16u) != 0;
		const bool     merge_branch = static_cast<int32_t>(a24_w0 << 20u) <= 0;
		if ((a_base & 3u) != 0 || (bpre_eff & 3u) != 0 || (s2 && (bscan_guest & 3u) != 0)) {
			hist[5].fetch_add(1, std::memory_order_relaxed);
			note_fallback(NativeBackend::PrefixScanReject::MisalignedOffset, "guest-pointer-align");
			return NativeBackend::PrefixScanSiteOutcome::Guest;
		}
		struct Seg {
			bool       ok         = false;
			vk::Buffer buffer     = nullptr;
			uint64_t   host_offset = 0;
			uint64_t   remaining   = 0;
		};
		const auto find_segment = [&](uint64_t guest, uint64_t need) {
			Seg seg;
			for (const auto& src: segments) {
				if (src.buffer == nullptr) {
					continue;
				}
				if (guest >= src.address && guest - src.address <= src.size &&
				    need <= src.size - (guest - src.address)) {
					seg.ok          = true;
					seg.buffer      = static_cast<vk::Buffer>(src.buffer);
					seg.host_offset = src.host_offset + (guest - src.address);
					seg.remaining   = src.size - (guest - src.address);
					return seg;
				}
			}
			return seg;
		};
		// L3-SCAN6 host gates from the single downloaded A snapshot:
		// magic pair equal and the downloaded count used for the
		// capacity/scan-length gates. Branch/s2 are only PREDICTED
		// here (counters + scan recording); the preamble itself
		// re-derives them from live device A on GPU. Merge rows are
		// no longer downloaded: the GPU preamble reads them live.
		if (a_words[236 / 4] != a_words[240 / 4]) {
			hist[5].fetch_add(1, std::memory_order_relaxed);
			note_fallback(NativeBackend::PrefixScanReject::MagicPairMismatch, "host-magic-gate");
			return NativeBackend::PrefixScanSiteOutcome::Guest;
		}
		if (merge_branch) {
			branch_merge.fetch_add(1, std::memory_order_relaxed);
		} else {
			branch_init.fetch_add(1, std::memory_order_relaxed);
		}
		const uint32_t count = a_words[NativeBackend::kPrefixScanCountWordOffsetBytes / 4];
		if (s2) {
			hist[count == 0 ? 0 : count <= 8 ? 1 : count <= 64 ? 2 : count <= 1024 ? 3 : 4]
			    .fetch_add(1, std::memory_order_relaxed);
		} else {
			hist[5].fetch_add(1, std::memory_order_relaxed);
		}
		const Seg a_seg     = find_segment(a_base, NativeBackend::kPrefixScanAStructBytes);
		const Seg bpre_seg  = find_segment(bpre_eff, NativeBackend::kPrefixScanPreambleInitBytes);
		if (!a_seg.ok || !bpre_seg.ok) {
			note_fallback(NativeBackend::PrefixScanReject::NullBuffer, "a/bpre-identification");
			return NativeBackend::PrefixScanSiteOutcome::Guest;
		}
		const bool run_scan = s2 && count != 0;
		Seg bscan_seg;
		uint32_t bscan_cap_elems = 0;
		if (s2 && count != 0) {
			bscan_seg       = find_segment(bscan_guest, 4);
			bscan_cap_elems = bscan_seg.ok ? static_cast<uint32_t>(std::min<uint64_t>(bscan_seg.remaining / 4, UINT32_MAX)) : 0;
			const auto validation = NativeBackend::ValidatePrefixScanCount(
			    count, NativeBackend::PrefixScanCountSource::BufferWord108HostVerified,
			    bscan_cap_elems, bscan_cap_elems);
			if (!bscan_seg.ok || !validation) {
				hist[5].fetch_add(1, std::memory_order_relaxed);
				note_fallback(bscan_seg.ok ? validation.reject
				                           : NativeBackend::PrefixScanReject::NullBuffer,
				            "bscan-identification-or-count");
				return NativeBackend::PrefixScanSiteOutcome::Guest;
			}
		}
		if (!ensure_preamble_pipeline()) {
			note_fallback(NativeBackend::PrefixScanReject::InvalidArgument, "preamble-pipeline");
			return NativeBackend::PrefixScanSiteOutcome::Guest;
		}
		if (run_scan && !ensure_scan_pipeline()) {
			note_fallback(subgroup_size != NativeBackend::kPrefixScanRequiredSubgroupSize
			                  ? NativeBackend::PrefixScanReject::InvalidSubgroupSize
			                  : NativeBackend::PrefixScanReject::InvalidArgument,
			            "scan-pipeline");
			return NativeBackend::PrefixScanSiteOutcome::Guest;
		}
		// Status word buffer for the preamble dispatch (one shared
		// word; diagnostic/oracle only -- later dispatches may
		// overwrite it before a deferred read, see the shadow
		// compare note in prefixScan.h).
		static Buffer* scan_status = nullptr;
		if (scan_status == nullptr) {
			scan_status = new Buffer(graphics, scheduler, MemoryUsage::Download, 0,
			                         AllFlags | vk::BufferUsageFlagBits::eStorageBuffer, uint64_t {4096});
			if (scan_status->Handle() == nullptr) {
				note_fallback(NativeBackend::PrefixScanReject::NullBuffer, "status-buffer");
				return NativeBackend::PrefixScanSiteOutcome::Guest;
			}
		}
		const auto alloc_preamble_set = [&](vk::Buffer dst_a, uint64_t dst_a_off, uint64_t dst_a_range,
		                                    vk::Buffer dst_bpre, uint64_t dst_bpre_off,
		                                    uint64_t dst_bpre_range) -> vk::DescriptorSet {
			if (scan_pool == nullptr) return nullptr;
			vk::DescriptorSetLayout layout {preamble_pipeline.set_layout};
			vk::DescriptorSetAllocateInfo alloc_info {};
			alloc_info.descriptorPool = scan_pool;
			alloc_info.descriptorSetCount = 1;
			alloc_info.pSetLayouts = &layout;
			vk::DescriptorSet set = nullptr;
			if (graphics.device.allocateDescriptorSets(&alloc_info, &set) != vk::Result::eSuccess) {
				return nullptr;
			}
			const vk::DescriptorBufferInfo infos[3] {
			    {dst_a, dst_a_off, dst_a_range},
			    {dst_bpre, dst_bpre_off, dst_bpre_range},
			    {scan_status->Handle(), 0, NativeBackend::kPrefixScanPreambleStatusBytes}};
			std::array<vk::WriteDescriptorSet, 3> writes {};
			for (uint32_t i = 0; i < 3; ++i) {
				writes[i].dstSet          = set;
				writes[i].dstBinding      = i;
				writes[i].descriptorCount = 1;
				writes[i].descriptorType  = vk::DescriptorType::eStorageBuffer;
				writes[i].pBufferInfo     = &infos[i];
			}
			graphics.device.updateDescriptorSets(3, writes.data(), 0, nullptr);
			return set;
		};
		const auto make_preamble_desc = [&](vk::Buffer dst_a, uint64_t dst_a_off, uint64_t dst_a_remaining,
		                                    vk::Buffer dst_bpre, uint64_t dst_bpre_off,
		                                    uint64_t dst_bpre_remaining, uint32_t scan_cap_elems) {
			NativeBackend::PrefixScanPreambleDesc pre {};
			pre.a_buffer               = static_cast<VkBuffer>(dst_a);
			pre.a_offset_bytes         = dst_a_off;
			pre.a_remaining_bytes      = dst_a_remaining;
			pre.b_pre_buffer           = static_cast<VkBuffer>(dst_bpre);
			pre.b_pre_offset_bytes     = dst_bpre_off;
			pre.b_pre_remaining_bytes  = dst_bpre_remaining;
			pre.status_buffer          = static_cast<VkBuffer>(scan_status->Handle());
			pre.status_offset_bytes    = 0;
			pre.status_remaining_bytes = NativeBackend::kPrefixScanPreambleStatusBytes;
			pre.host_count             = count;
			pre.scan_capacity_elems    = run_scan ? scan_cap_elems : 0;
			pre.host_q32               = q32;
			pre.host_q80               = q80;
			pre.predicted_scan_enabled = s2;
			pre.barrier_before         = true;
			return pre;
		};
		const auto alloc_scan_set = [&](vk::Buffer buffer, uint64_t offset, uint64_t range) -> vk::DescriptorSet {
			if (scan_pool == nullptr) return nullptr;
			vk::DescriptorSetLayout layout {scan_pipeline.set_layout};
			vk::DescriptorSetAllocateInfo alloc_info {};
			alloc_info.descriptorPool = scan_pool;
			alloc_info.descriptorSetCount = 1;
			alloc_info.pSetLayouts = &layout;
			vk::DescriptorSet set = nullptr;
			if (graphics.device.allocateDescriptorSets(&alloc_info, &set) != vk::Result::eSuccess) {
				return nullptr;
			}
			const vk::DescriptorBufferInfo info {buffer, offset, range};
			std::array<vk::WriteDescriptorSet, 2> writes {};
			for (uint32_t i = 0; i < 2; ++i) {
				writes[i].dstSet          = set;
				writes[i].dstBinding      = i;
				writes[i].descriptorCount = 1;
				writes[i].descriptorType  = vk::DescriptorType::eStorageBuffer;
				writes[i].pBufferInfo     = &info;
			}
			graphics.device.updateDescriptorSets(2, writes.data(), 0, nullptr);
			return set;
		};
		const auto record_combined = [&](vk::DescriptorSet pre_set,
		                                 const NativeBackend::PrefixScanPreambleDesc& pre_desc,
		                                 vk::DescriptorSet set,
		                                 const NativeBackend::PrefixScanDesc& scan_desc) {
			const auto dispatch_copy   = scan_dispatch;
			const auto preamble_copy   = preamble_pipeline;
			const auto pipeline_copy   = scan_pipeline;
			const auto pre_desc_copy   = pre_desc;
			const auto scan_desc_copy  = scan_desc;
			const bool run_scan_copy   = run_scan;
			vk_buffer.RecordRaw([dispatch_copy, preamble_copy, pipeline_copy, pre_set, set, pre_desc_copy,
			                     scan_desc_copy, run_scan_copy](vk::CommandBuffer cmd) {
				NativeBackend::PrefixScanGpuCombinedDesc combined {};
				combined.preamble = pre_desc_copy;
				combined.scan     = scan_desc_copy;
				combined.run_scan = run_scan_copy;
				(void)NativeBackend::RecordPrefixScanGpuCombined(
				    static_cast<VkCommandBuffer>(cmd), dispatch_copy, preamble_copy,
				    static_cast<VkDescriptorSet>(pre_set), pipeline_copy,
				    static_cast<VkDescriptorSet>(set), combined, nullptr);
			});
		};
		if (sampled_shadow) {
			// Scratch arena replicating the guest span; the
			// guest binding buffers are copied in first, then
			// the native combined op runs on the arena.
			static Buffer* scan_arena = nullptr;
			if (scan_arena == nullptr) {
				scan_arena = new Buffer(graphics, scheduler, MemoryUsage::Download, 0,
				                        AllFlags | vk::BufferUsageFlagBits::eStorageBuffer, uint64_t {4} << 20u);
				if (scan_arena->Handle() == nullptr) return NativeBackend::PrefixScanSiteOutcome::Guest;
			}
			// L3-SCAN5: span starts at the EFFECTIVE B_pre base, not the
			// nominal base; the [nominal, eff) gap is never written by
			// the guest and is not pre-copied below, so including it
			// would compare stale arena bytes there.
			const uint64_t arena_base = std::min({bpre_eff, a_base,
			                                      s2 ? bscan_guest : a_base});
			const uint64_t arena_end = std::max({a_base + 256, bpre_eff + 128,
			                                     s2 && count != 0
			                                         ? bscan_guest + uint64_t {count} * 4
			                                         : a_base});
			const uint64_t span = arena_end - arena_base;
			if (span == 0 || span > (uint64_t {4} << 20u) || (span & 3u) != 0) {
				hist[5].fetch_add(1, std::memory_order_relaxed);
				LOGF("[prefixscan-shadow] arena span too large span=%llu\n",
				     static_cast<unsigned long long>(span));
				return NativeBackend::PrefixScanSiteOutcome::Guest;
			}
			const uint64_t a_rel     = a_base - arena_base;
			const uint64_t bpre_rel  = bpre_eff - arena_base;
			const uint64_t bscan_rel = s2 ? bscan_guest - arena_base : 0;
			ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
			const auto arena_copy = [&](vk::Buffer src, uint64_t src_off, uint64_t dst_off, uint64_t size) {
				vk::BufferCopy region {src_off, dst_off, size};
				vk_buffer.copyBuffer(src, scan_arena->Handle(), 1, &region);
			};
			arena_copy(a_seg.buffer, a_seg.host_offset, a_rel, 256);
			arena_copy(bpre_seg.buffer, bpre_seg.host_offset, bpre_rel, 128);
			if (s2 && count != 0) {
				arena_copy(bscan_seg.buffer, bscan_seg.host_offset, bscan_rel, uint64_t {count} * 4);
			}
			// L3-SCAN6 shadow: the GPU preamble+scan run on the
			// arena copies (recorded copies execute in-stream
			// before this op, so the arena A is the live device
			// value at execution; the host-downloaded gates are
			// the only stale-by-one-tick inputs -- see the
			// artifact-class note in prefixScan.h).
			vk::DescriptorSet pre_set = alloc_preamble_set(scan_arena->Handle(), a_rel, 256,
			                                               scan_arena->Handle(), bpre_rel, 128);
			if (pre_set == nullptr) return NativeBackend::PrefixScanSiteOutcome::Guest;
			vk::DescriptorSet set = nullptr;
			if (run_scan) {
				set = alloc_scan_set(scan_arena->Handle(), bscan_rel, uint64_t {count} * 4);
				if (set == nullptr) {
					(void)graphics.device.freeDescriptorSets(scan_pool, 1, &pre_set);
					return NativeBackend::PrefixScanSiteOutcome::Guest;
				}
			}
			NativeBackend::PrefixScanDesc scan_desc {};
			scan_desc.input_buffer         = static_cast<VkBuffer>(scan_arena->Handle());
			scan_desc.output_buffer        = static_cast<VkBuffer>(scan_arena->Handle());
			scan_desc.count                = count;
			scan_desc.count_source         = NativeBackend::PrefixScanCountSource::BufferWord108HostVerified;
			scan_desc.subgroup_size        = subgroup_size;
			scan_desc.input_capacity_elems = static_cast<uint32_t>(std::min<uint64_t>((span - bscan_rel) / 4, UINT32_MAX));
			scan_desc.output_capacity_elems = scan_desc.input_capacity_elems;
			scan_desc.barrier_before       = false;
			if (run_scan && scan_desc.input_capacity_elems < count) return NativeBackend::PrefixScanSiteOutcome::Guest;
			record_combined(pre_set,
			                make_preamble_desc(scan_arena->Handle(), a_rel, span - a_rel,
			                                   scan_arena->Handle(), bpre_rel, span - bpre_rel,
			                                   scan_desc.input_capacity_elems),
			                set, scan_desc);
			// Deferred FULL-span compare (branch logged per compare).
			auto* const cache_ptr = &cache;
			Buffer* const arena_ptr = scan_arena;
			const uint64_t tick = scheduler.CurrentTick();
			const vk::Device device = graphics.device;
			const vk::DescriptorPool pool = scan_pool;
			const bool merge    = merge_branch;
			Buffer* const status_ptr = scan_status;
			scheduler.DeferHostOperation(
			    [cache_ptr, arena_ptr, status_ptr, arena_base, span, a_rel, bpre_rel, bscan_rel, count, tick,
			     device, pool, pre_set, set, merge]() mutable {
				    static std::atomic<uint64_t> compared {0};
				    static std::atomic<uint64_t> mismatched {0};
				    std::vector<uint32_t> guest(span / 4), native(span / 4);
				    bool ok = cache_ptr->DownloadMemorySync(arena_base, span);
				    ok = LibKernel::Memory::TryReadBacking(arena_base, guest.data(), span) && ok;
				    arena_ptr->Invalidate(0, span);
				    std::memcpy(native.data(), arena_ptr->Mapped().data(), span);
				    uint32_t first = static_cast<uint32_t>(span / 4);
				    uint32_t region_a = 0, region_bpre = 0, region_bscan = 0;
				    for (uint32_t i = 0; i < span / 4; ++i) {
					    if (guest[i] == native[i]) continue;
					    if (first == static_cast<uint32_t>(span / 4)) first = i;
					    const uint64_t off = uint64_t {i} * 4;
					    if (off >= a_rel && off < a_rel + 256) {
						    ++region_a;
					    } else if (off >= bpre_rel && off < bpre_rel + 128) {
						    ++region_bpre;
					    } else {
						    ++region_bscan;
					    }
				    }
				    uint32_t pre_status = 0;
				    status_ptr->Invalidate(0, NativeBackend::kPrefixScanPreambleStatusBytes);
				    std::memcpy(&pre_status, status_ptr->Mapped().data(),
				                NativeBackend::kPrefixScanPreambleStatusBytes);
				    const char* branch = merge ? "merge" : "init";
				    const uint64_t n_compared = compared.fetch_add(1, std::memory_order_relaxed) + 1;
				    if (first == span / 4) {
					    if (n_compared <= 8) {
						    LOGF("[prefixscan-shadow] match branch=%s count=%u span=%llu "
							         "tick=%llu compared=%llu mismatched=%llu prestatus=%s(0x%x)\n",
							     branch, count, static_cast<unsigned long long>(span),
							     static_cast<unsigned long long>(tick),
							     static_cast<unsigned long long>(n_compared),
							     static_cast<unsigned long long>(mismatched.load()),
							     NativeBackend::PrefixScanPreambleStatusName(pre_status), pre_status);
					    }
				    } else {
					    const uint64_t byte_off = uint64_t {first} * 4;
					    const char* region =
					        byte_off >= a_rel && byte_off < a_rel + 256 ? "A" :
					        byte_off >= bpre_rel && byte_off < bpre_rel + 128 ? "Bpre" : "Bscan";
					    const uint64_t region_off =
					        byte_off >= a_rel && byte_off < a_rel + 256 ? byte_off - a_rel :
					        byte_off >= bpre_rel && byte_off < bpre_rel + 128 ? byte_off - bpre_rel :
					        byte_off - bscan_rel;
					    const uint64_t n_mismatch =
					        mismatched.fetch_add(1, std::memory_order_relaxed) + 1;
					    if (n_mismatch <= 64 || n_mismatch % 64 == 0) {
						    LOGF("[prefixscan-shadow] MISMATCH branch=%s region=%s off=%llu "
							         "count=%u span=%llu first_dword=%u guest=0x%08x native=0x%08x "
							         "tick=%llu compared=%llu mismatched=%llu ok=%d "
							         "dwordsA=%u dwordsBpre=%u dwordsBscan=%u prestatus=%s(0x%x)\n",
							     branch, region, static_cast<unsigned long long>(region_off), count,
							     static_cast<unsigned long long>(span), first, guest[first],
							     native[first], static_cast<unsigned long long>(tick),
							     static_cast<unsigned long long>(n_compared),
							     static_cast<unsigned long long>(n_mismatch), ok ? 1 : 0, region_a,
							     region_bpre, region_bscan,
							     NativeBackend::PrefixScanPreambleStatusName(pre_status), pre_status);
					    }
				    }
				    if (set != nullptr) {
					    const auto freed = device.freeDescriptorSets(pool, 1, &set);
					    (void)freed;
				    }
				    if (pre_set != nullptr) {
					    const auto freed = device.freeDescriptorSets(pool, 1, &pre_set);
					    (void)freed;
				    }
			    });
			return NativeBackend::PrefixScanSiteOutcome::ShadowRecorded;
		}
		// Replacement: native combined into the REAL buffers.
		vk::DescriptorSet pre_set = alloc_preamble_set(a_seg.buffer, a_seg.host_offset, 256,
		                                               bpre_seg.buffer, bpre_seg.host_offset, 128);
		if (pre_set == nullptr) {
			note_fallback(NativeBackend::PrefixScanReject::InvalidArgument, "preamble-descriptor-set");
			return NativeBackend::PrefixScanSiteOutcome::Guest;
		}
		vk::DescriptorSet set = nullptr;
		if (run_scan) {
			set = alloc_scan_set(bscan_seg.buffer, bscan_seg.host_offset, uint64_t {count} * 4);
			if (set == nullptr) {
				(void)graphics.device.freeDescriptorSets(scan_pool, 1, &pre_set);
				note_fallback(NativeBackend::PrefixScanReject::InvalidArgument, "descriptor-set");
				return NativeBackend::PrefixScanSiteOutcome::Guest;
			}
		}
		NativeBackend::PrefixScanDesc scan_desc {};
		// Binding-relative offsets: the set binds the B_scan
		// segment at its host offset, push offsets are 0.
		scan_desc.input_buffer          = static_cast<VkBuffer>(bscan_seg.buffer);
		scan_desc.output_buffer         = static_cast<VkBuffer>(bscan_seg.buffer);
		scan_desc.count                 = count;
		scan_desc.count_source          = NativeBackend::PrefixScanCountSource::BufferWord108HostVerified;
		scan_desc.subgroup_size         = subgroup_size;
		scan_desc.input_capacity_elems  = bscan_cap_elems;
		scan_desc.output_capacity_elems = bscan_cap_elems;
		scan_desc.barrier_before        = false;
		record_combined(pre_set,
		                make_preamble_desc(a_seg.buffer, a_seg.host_offset, a_seg.remaining,
		                                   bpre_seg.buffer, bpre_seg.host_offset, bpre_seg.remaining,
		                                   bscan_cap_elems),
		                set, scan_desc);
		{
			const vk::Device device = graphics.device;
			const vk::DescriptorPool pool = scan_pool;
			scheduler.DeferHostOperation(
			    [device, pool, pre_set, set]() mutable {
				    if (set != nullptr) {
					    const auto freed = device.freeDescriptorSets(pool, 1, &set);
					    (void)freed;
				    }
				    const auto freed_pre = device.freeDescriptorSets(pool, 1, &pre_set);
				    (void)freed_pre;
			    });
		}
		const uint64_t n_replaced = replaced_ops.fetch_add(1, std::memory_order_relaxed) + 1;
		if (n_replaced <= 8 || n_replaced % 1000 == 0) {
			LOGF("[prefixscan-replace] replaced branch=%s scan=%d count=%u tick=%llu total=%llu\n",
			     merge_branch ? "merge" : "init", s2 ? 1 : 0, count,
			     static_cast<unsigned long long>(
			         scheduler.CurrentTick()),
			     static_cast<unsigned long long>(n_replaced));
		}
		return NativeBackend::PrefixScanSiteOutcome::Replaced;
	};
	const auto outcome = run();
	note_op();
	return outcome;
}

void RenderExecutor::DispatchDirect(CommandBuffer& buffer, uint32_t thread_group_x,
                                    uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode,
                                    bool async_compute) {
	m_context.GetCommandScheduler().PopPendingOperations();
	auto& sh_ctx = buffer.GetShaders();

	if (thread_group_x == 0 || thread_group_y == 0 || thread_group_z == 0) {
		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 32) {
			LOGF("GraphicsRenderDispatchDirect: skipping zero-sized dispatch groups=%ux%ux%u "
			     "mode=0x%08" PRIx32 " shader=0x%016" PRIx64 "\n",
			     thread_group_x, thread_group_y, thread_group_z, mode,
			     sh_ctx.GetCs().cs_regs.data_addr);
		}
		return;
	}

	Common::LockGuard lock(m_context.GetMutex());
	if (sh_ctx.GetCs().cs_regs.data_addr == 0) {
		Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch, Common::SkipLog::Cause::MissingComputeProgram, 0);
		LOGF("GraphicsRenderDispatchDirect: temporary: ignoring dispatch with null CS shader, "
		     "groups=%ux%ux%u mode=%u\n",
		     thread_group_x, thread_group_y, thread_group_z, mode);
		return;
	}

	constexpr uint32_t DISPATCH_INITIATOR_BASE_BITS     = 0x41u;
	constexpr uint32_t DISPATCH_INITIATOR_MODIFIER_BITS = 0xa038u;
	constexpr uint32_t DISPATCH_INITIATOR_KNOWN_MASK =
	    DISPATCH_INITIATOR_BASE_BITS | DISPATCH_INITIATOR_MODIFIER_BITS;

	const uint32_t unknown_mode_bits = mode & ~DISPATCH_INITIATOR_KNOWN_MASK;
	if (unknown_mode_bits != 0) {
		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 32) {
			LOGF("GraphicsRenderDispatchDirect: unknown dispatch initiator bits "
			     "mode=0x%08" PRIx32 " unknown=0x%08" PRIx32 " shader=0x%016" PRIx64
			     " groups=%ux%ux%u\n",
			     mode, unknown_mode_bits, sh_ctx.GetCs().cs_regs.data_addr, thread_group_x,
			     thread_group_y, thread_group_z);
		}
	}

	const auto& cs_regs = sh_ctx.GetCs();

	const auto shader_generation = ShaderMapGeneration();
	if (m_linear_copy_shader != 0 && cs_regs.cs_regs.data_addr == m_linear_copy_shader &&
	    shader_generation == m_linear_copy_generation && (++m_linear_copy_uses & 63u) != 0 &&
	    TryLinearCopy(cs_regs, thread_group_x, thread_group_y, thread_group_z, mode)) {
		ResetBindings();
		return;
	}

	const ThinOperation thin_operation(*this, Thin::OperationKind::Direct);
	const uint32_t      thin_groups[] {thread_group_x, thread_group_y, thread_group_z};
	if (TryThinDispatch(buffer, cs_regs, thin_groups, mode, async_compute)) {
		return;
	}

	ShaderComputeInputInfo input_info {};
	input_info.async_compute = async_compute;
	const bool use_thread_dimensions =
	    (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0;
	input_info.dispatch_thread_dimensions = use_thread_dimensions;
	input_info.workgroup_counts[0]        = thread_group_x;
	input_info.workgroup_counts[1]        = thread_group_y;
	input_info.workgroup_counts[2]        = thread_group_z;
	if (use_thread_dimensions) {
		const uint32_t group_sizes[] = {cs_regs.cs_regs.num_thread_x, cs_regs.cs_regs.num_thread_y,
		                                cs_regs.cs_regs.num_thread_z};
		for (uint32_t axis = 0; axis < 3u; ++axis) {
			const auto size = std::max(group_sizes[axis], 1u);
			const auto threads = input_info.workgroup_counts[axis];
			input_info.workgroup_counts[axis] = threads / size + (threads % size != 0u);
		}
	}
	m_context.GetImageHeap().BeginDraw();
	const ShaderComputeInputInfo pristine = input_info;
	const ShaderModule* compute_module = nullptr;
	Common::SkipLog::Request(0);
	if (!TakeResolvedDispatch(input_info, compute_module)) {
		compute_module = ResolveComputeHere(cs_regs, input_info);
	}
	const bool fell_back = compute_module != nullptr && RtCheck().FallsBack(compute_module->info.shader_hash);
	if (fell_back) {
		m_resolved_reads        = nullptr;
		m_dispatch_resource_key = 0;
		input_info              = pristine;
		compute_module          = m_context.GetPipelineCache().GetComputeProgram(cs_regs, input_info, true);
	}
	if (compute_module == nullptr) {
		Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch);
		return;
	}
	const auto thread_dimensions = [&](ShaderComputeInputInfo& info) {
		if (use_thread_dimensions) {
			info.dispatch_threads_num[0] = thread_group_x;
			info.dispatch_threads_num[1] = thread_group_y;
			info.dispatch_threads_num[2] = thread_group_z;
		}
	};
	thread_dimensions(input_info);

	const auto& resources = *input_info.stage.resources;
	m_replicated[2] = 0;
	m_refused_fill  = {};
	if (resources.specialization_reads.empty() &&
	    (TryConsumeComputeMetaClear(input_info, buffer) ||
	     TryConsumeComputeFill(input_info, buffer, thread_group_x, thread_group_y,
	                           thread_group_z, mode))) {
		if (m_replicated[2] != 0 && ::Loader::Game6Title::IsSupportedGame() &&
		    (cs_regs.cs_regs.data_addr != m_linear_copy_shader || shader_generation != m_linear_copy_generation) &&
		    cs_regs.cs_regs.user_sgpr == 12) {
			ShaderBufferResource source, destination, parameters;
			std::memcpy(source.fields, cs_regs.cs_user_sgpr.value, sizeof(source.fields));
			std::memcpy(destination.fields, cs_regs.cs_user_sgpr.value + 4, sizeof(destination.fields));
			std::memcpy(parameters.fields, cs_regs.cs_user_sgpr.value + 8, sizeof(parameters.fields));
			std::array<uint32_t, 2> controls {};
			if (destination.Base48() == m_replicated[0] && source.Base48() == m_replicated[1] &&
			    parameters.Base48() != 0 && (parameters.Base48() & 3u) == 0 &&
			    LibKernel::Memory::TryReadGpuCleanBacking(parameters.Base48(), controls.data(), sizeof(controls)) &&
			    controls[0] == m_replicated[2] && controls[1] == m_replicated[3]) {
				m_linear_copy_shader     = cs_regs.cs_regs.data_addr;
				m_linear_copy_generation = shader_generation;
				m_linear_copy_uses       = 0;
			}
		}
		NoteThinRefused(Thin::Refusal::CpuConsumed, true);
		ResetBindings();
		return;
	}

	if (use_thread_dimensions) {
		thread_group_x = input_info.workgroup_counts[0];
		thread_group_y = input_info.workgroup_counts[1];
		thread_group_z = input_info.workgroup_counts[2];
	}

	const auto record = [&](ShaderComputeInputInfo& input_info, uint32_t rt_pass) {
		const auto& program   = input_info.stage.module->info;
		const auto& resources = *input_info.stage.resources;
		buffer.EndRendering();
		Common::SkipLog::Request(0);
		auto* compiled = m_context.GetPipelineCache().GetComputePipeline(input_info);
		if (!compiled) {
			// Workstream B v2: record this dispatch's bound ranges as skipped-
			// producer outputs (keyed by shader hash + module id, retained
			// cross-frame while the pipeline stays missing) so consumers do
			// not execute against stale data (Class R). Conservative: all
			// bound buffers.
			m_context.GetPipelineCache().NoteProducerSkipped(
			    ProducerRangesOfStage(input_info.stage),
			    input_info.stage.module->info.shader_hash, input_info.stage.module->id);
			Common::SkipLog::LostAfterLookup(Common::SkipLog::Kind::Dispatch, input_info.stage.module->info.shader_hash);
			return;
		}
		auto& pipeline = *compiled;
		if (!RuntimeTablesFit(input_info.stage)) {
			Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch);
			return;
		}
		auto& bindings = ComputeBindings(input_info.stage);
		PrepareBindings(input_info.stage, bindings);
		if (program.bindings.dispatch_thread_dword != ShaderRecompiler::IR::PushData::NoStart) {
			ShaderRecompiler::IR::WriteDispatchExtent(&bindings.shader_data[program.bindings.dispatch_thread_dword],
			                                          input_info.dispatch_threads_num,
			                                          m_context.GetBufferCache().GetNullBuffer().BufferDeviceAddress());
		}
		PreparedBindings* descriptor_stage = &bindings;
		CacheComputeDmaBases(input_info.stage);
		FindBuffers(std::span {&descriptor_stage, 1u});
		// Workstream B taint propagation: execution on skipped-producer
		// inputs taints this dispatch's outputs for dependent consumers.
		if (m_context.GetPipelineCache().SkippedProducerIntersects(ConsumerRangesOf(input_info.stage, *descriptor_stage))) {
			m_context.GetPipelineCache().NoteProducerSkipped(
			    ConsumerRangesOf(input_info.stage, *descriptor_stage), program.shader_hash, input_info.stage.module->id);
		}
		NoteWatchWriterCandidate(m_context.GetBufferCache(), *descriptor_stage, program.shader_hash, m_context.GetCommandScheduler().CurrentTick());
		MaybeRegisterBufferWatch(m_context.GetBufferCache(), *descriptor_stage, program.shader_hash,
		                                          m_context.GetCommandScheduler().CurrentTick());
		const bool indirect_writes = PrepareIndirectWriteTargets(m_context, bindings) |
		                             PrepareSelfSizedBuffers(m_context, input_info.stage);
		if (!program.info.uses_dma &&
		    program.bindings.descriptor_counts[static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::FaultBuffer)] != 0) {
			m_context.PrepareHackMarks();
		}
		if (program.info.uses_dma) {
			m_context.CacheDmaBases(input_info.stage);
			const ShaderStageRuntime* const dma_stage = &input_info.stage;
			m_context.PrepareShaderBda(std::span {&dma_stage, 1}, MayWriteThroughDeviceAddresses(program));
		}
		PrepareRayQuery(m_context, input_info.stage, bindings);
		if (program.info.uses_image_heap) {
			m_context.GetImageHeap().Rebind(*this);
		}
		RebindImages(bindings);
		BindSharedMemory(m_context, input_info, bindings);
		const uint64_t invocations_x = use_thread_dimensions ? 0u
		    : uint64_t {input_info.threads_num[0]} * thread_group_x;
		const ShaderRecompiler::IR::BufferReachDispatch reach_dispatch {
		    .groups  = {thread_group_x, thread_group_y, thread_group_z},
		    .threads = {input_info.threads_num[0], input_info.threads_num[1], input_info.threads_num[2]}};
		RebindBuffers(bindings, invocations_x, rt_pass == 0 || rt_pass >= 5 ? &reach_dispatch : nullptr);
		m_context.GetOcclusionQueries().WriteForReaders();

		if (AgcDriver::FrameCaptureHook::Active()) {
			using namespace AgcDriver::FrameCaptureHook;
			std::vector<Descriptor> descriptors;
			descriptors.reserve(resources.buffers.size() + resources.images.size() + resources.samplers.size());
			for (uint32_t index = 0; index < resources.buffers.size(); ++index) {
				Descriptor descriptor;
				descriptor.kind  = DescriptorKind::Buffer;
				descriptor.index = index;
				descriptor.count = std::min(resources.buffers[index].dword_count, 8u);
				std::copy_n(resources.buffers[index].dwords.begin(), descriptor.count, descriptor.words);
				descriptors.push_back(descriptor);
			}
			for (uint32_t index = 0; index < resources.images.size(); ++index) {
				Descriptor descriptor;
				descriptor.kind  = DescriptorKind::Image;
				descriptor.index = index;
				descriptor.count = std::min(resources.images[index].dword_count, 8u);
				std::copy_n(resources.images[index].dwords.begin(), descriptor.count, descriptor.words);
				descriptors.push_back(descriptor);
			}
			for (uint32_t index = 0; index < resources.samplers.size(); ++index) {
				Descriptor descriptor;
				descriptor.kind  = DescriptorKind::Sampler;
				descriptor.index = index;
				descriptor.count = std::min(resources.samplers[index].dword_count, 8u);
				std::copy_n(resources.samplers[index].dwords.begin(), descriptor.count, descriptor.words);
				descriptors.push_back(descriptor);
			}
			std::vector<Range> ranges;
			ranges.reserve(bindings.buffer_sources.size());
			for (const auto& source: bindings.buffer_sources) {
				ranges.push_back({source.address, source.size});
			}
			OperationState capture;
			capture.operation         = input_info.dispatch_indirect_threads
			    ? Operation::ComputeIndirectThreads
			    : (input_info.indirect_args_address != 0 ? Operation::ComputeIndirect : Operation::ComputeDirect);
			capture.stage             = 0;
			capture.shaderHash        = program.shader_hash;
			capture.moduleId          = input_info.stage.module->id;
			capture.waveSize          = input_info.wave_size;
			capture.hostSubgroupSize  = input_info.host_subgroup_size;
			capture.groups            = {thread_group_x, thread_group_y, thread_group_z};
			capture.threads           = {input_info.threads_num[0], input_info.threads_num[1], input_info.threads_num[2]};
			capture.dispatchThreads   = {input_info.dispatch_threads_num[0], input_info.dispatch_threads_num[1],
			                             input_info.dispatch_threads_num[2]};
			capture.argsAddress       = input_info.indirect_args_address;
			capture.flags             = mode;
			capture.descriptors       = descriptors;
			capture.ranges            = ranges;
			capture.userData          = resources.user_data;
			capture.flattenedSrt      = resources.flattened_srt;
			capture.shaderDataDwords  = static_cast<uint32_t>(bindings.shader_data.size());
			Emit(capture);
		}

		const auto vk_buffer = buffer.Handle();
		const bool counted =
		    PrepareNativeRayTracing(m_context, vk_buffer, cs_regs, bindings, rt_pass == 1, rt_pass != 2 && !fell_back);
		if (rt_pass == 1) {
			RtCheck().Before(bindings);
		} else if (rt_pass == 5) {
			m_generic_check->Before(bindings);
			if (!m_generic_check->Active()) {
				ResetBindings();
				return;
			}
		} else if (rt_pass == 3) {
			SplitCheck().Before(bindings);
		}
		CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
		               std::span {&descriptor_stage, 1u});
#if defined(ANYPS5_KYTY)
		m_context.GetCommandScheduler().GetMasterSemaphore().NoteWork(m_context.GetCommandScheduler().CurrentTick(),
		                                                              program.shader_hash);
#endif
		bool has_storage_writes = HasStorageWrites(input_info, bindings, indirect_writes);
		if (rt_pass == 0) {
			LearnThinDispatch(input_info, pipeline, bindings, cs_regs, mode, has_storage_writes, indirect_writes);
		} else {
			NoteThinRefused(Thin::Refusal::Checks, false);
		}
		const bool chained = std::exchange(m_dispatch_chained, false) && m_deferred_barrier;
		if (has_storage_writes && !chained) {
			ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
		}
		if (Config::GraphicsDebugDumpEnabled()) {
			const auto sampled_images = std::count_if(
			    program.info.images.begin(), program.info.images.end(), [](const auto& image) {
				    return image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled;
			    });
			const uint32_t frame_num = static_cast<uint32_t>(m_context.GetGpu().GetFrameNum());
			LOGF("GraphicsRenderDispatchDirect: frame=%u shader=0x%016" PRIx64
			     " hash=0x%016" PRIx64 " tick=%" PRIu64 " completed_tick=%" PRIu64
			     " groups=%ux%ux%u mode=0x%08" PRIx32 " local=%ux%ux%u "
			     "buffers=%zu textures=%zu sampled=%zu storage=%zu samplers=%zu push=%u\n",
			     frame_num, sh_ctx.GetCs().cs_regs.data_addr, program.shader_hash,
			     m_context.GetCommandScheduler().CurrentTick(),
			     m_context.GetCommandScheduler().GetMasterSemaphore().KnownGpuTick(),
			     thread_group_x, thread_group_y, thread_group_z, mode,
			     input_info.threads_num[0], input_info.threads_num[1],
			     input_info.threads_num[2], program.info.buffers.size(), program.info.images.size(),
			     sampled_images, program.info.images.size() - sampled_images,
			     program.info.samplers.size(),
			     program.bindings.UsesPushData()
			         ? static_cast<uint32_t>(sizeof(ShaderRecompiler::IR::PushData))
			         : 0u);
			for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
				const auto& buffer = program.info.buffers[i];
				const auto  r      = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
				LOGF("  CS buffer[%u]: source=%u usage=%s addr=0x%012" PRIx64
				     " stride=%u records=%u format=%u\n",
				     i, buffer.source, buffer.written ? "read-write" : "read-only", r.Base48(),
				     r.Stride(), r.NumRecords(), r.RawFormat());
			}
			for (uint32_t i = 0; i < program.info.images.size(); i++) {
				const auto& image = program.info.images[i];
				const auto  r     = DecodeNativeDescriptor<ShaderTextureResource>(resources.images[i]);
				const auto  max_mip = image.r128 ? r.LastLevel() : r.MaxMip();
				LOGF("  CS texture[%u]: source=%u usage=%s sampled=%s addr=0x%010" PRIx64
				     " type=%u fmt=%u extent=%ux%u depth=%u levels=%u tile=%u\n",
				     i, image.source, image.written ? "read-write" : "read-only",
				     image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled
				         ? "true"
				         : "false",
				     r.Base40(), static_cast<uint32_t>(r.Type()), static_cast<uint32_t>(r.Format()),
				     static_cast<uint32_t>(r.Width5()) + 1u, static_cast<uint32_t>(r.Height5()) + 1u,
				     static_cast<uint32_t>(r.Depth()) + 1u,
				     r.Type() == Prospero::ImageType::kColor2DMsaa ||
				             r.Type() == Prospero::ImageType::kColor2DMsaaArray
				         ? 1u
				         : static_cast<uint32_t>(max_mip) + 1u,
				     static_cast<uint32_t>(r.TileMode()));
			}
			for (uint32_t i = 0; i < program.info.samplers.size(); i++) {
				const auto r = DecodeNativeDescriptor<ShaderSamplerResource>(
				    resources.samplers[program.info.samplers[i].snapshot_index]);
				LOGF("  CS sampler[%u]: source=%u clamp=%u/%u/%u filter=%u/%u/%u mip=%u "
				     "lod=%u-%u bias=%d\n",
				     i, program.info.samplers[i].source, static_cast<uint32_t>(r.ClampX()),
				     static_cast<uint32_t>(r.ClampY()), static_cast<uint32_t>(r.ClampZ()),
				     static_cast<uint32_t>(r.XyMagFilter()), static_cast<uint32_t>(r.XyMinFilter()),
				     static_cast<uint32_t>(r.ZFilter()), static_cast<uint32_t>(r.MipFilter()),
				     static_cast<uint32_t>(r.MinLod()), static_cast<uint32_t>(r.MaxLod()),
				     static_cast<int32_t>(r.LodBias()));
			}
		}

		if (rt_pass == 5 || rt_pass == 6) m_generic_check->Timestamp(vk_buffer, rt_pass == 5 ? 0 : 2);
		if (GpuBreadcrumbs::PerOperation()) GpuBreadcrumbs::NoteProgram(*input_info.stage.module);
		pipeline.last_use = PipelineCache::UseClock();
		vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
		m_context.NoteFirstGuestCommand(true);
		constexpr uint32_t DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE = 1u << 3u;
		const uint64_t     group_threads = uint64_t {std::max(input_info.threads_num[0], 1u)} *
		                                   std::max(input_info.threads_num[1], 1u) *
		                                   std::max(input_info.threads_num[2], 1u);
		const auto op_ts_pair = OpTimestamps::Alloc(m_context.GetGraphics(), "dispatch", program.shader_hash,
		                                          m_context.GetCommandScheduler().CurrentTick(), thread_group_x,
		                                          thread_group_y, thread_group_z);
		OpTimestamps::Stamp(vk_buffer, op_ts_pair, false);
		// Class R gate (direct dispatches): compute shaders commonly loop over
		// buffer-resident counts/indices written by an earlier producer this
		// frame (op-ts capture: 817d9d2f prefix-sum over a garbage count
		// wedged the ring). If the producer dispatch was budget-skipped its
		// outputs were never produced; skip rather than wedge. Logged
		// throttled; counted via SkipLog. Deferral = the guest re-issues this
		// packet next tick; the fall-through below is guest-visible-state
		// safe: already-recorded barriers become no-ops for skipped work,
		// m_deferred_barrier stays set for the next op, and ResetBindings()
		// at the end still clears bindings (no host retry queue: bindings
		// are reset here and later ops may write the same buffers, so a
		// replay could reorder writes).
		// v2: the same-frame AnySyncBudgetSkipThisFrame window is removed --
		// the registry now subsumes it for compute producers (same-frame +
		// cross-frame retention keyed by producer hash/module, BDA ranges
		// via ConsumerRangesOf). Residual gap, accepted: producers skipped
		// outside the three compute registration sites (graphics draws,
		// module/RuntimeTablesFit misses) do not register.
		// B3: direct dispatches are NOT dependency-blocked (A/B proof:
		// dep-blocking direct dispatches fake-completes submissions whose
		// outputs the guest CPU job system reads, crashing it - run 6759
		// null-vtable triage; DEP_BLOCK=0 run 6762 had no guest crash).
		// Producer prioritization (below) is the direct-path remedy.
		const bool op_ts_suspect     = m_context.GetPipelineCache().AnySyncBudgetSkipThisFrame();
		// L3-SCAN integration probe (env KYTY_PREFIXSCAN_PROBE=1): sample the
		// +108 count word candidates of the 817d prefix-sum shader's buffers
		// to identify the A struct and the runtime count distribution before
		// engaging the native scan (Amendment 3: verified bounds only).
		if (program.shader_hash == 0x817d9d2f8e73938dull) {
			static const bool probe_enabled =
			    std::getenv("KYTY_PREFIXSCAN_PROBE") != nullptr &&
			    std::getenv("KYTY_PREFIXSCAN_PROBE")[0] != '0';
			if (probe_enabled) {
				static std::atomic<uint64_t> probe_seen {0};
				if (probe_seen.fetch_add(1, std::memory_order_relaxed) % 16 == 0) {
					for (uint32_t i = 0; i < descriptor_stage->buffer_sources.size(); ++i) {
						const auto& src = descriptor_stage->buffer_sources[i];
						if (src.size <= 112) continue;
						(void)m_context.GetBufferCache().DownloadMemorySync(
						    src.address, std::min<uint64_t>(src.size, 4096));
						uint32_t     word108 = 0;
						uint32_t     word80  = 0;
						const bool   ok108   = LibKernel::Memory::TryReadBacking(
						    src.address + 108, &word108, sizeof(word108));
						const bool ok80 =
						    LibKernel::Memory::TryReadBacking(src.address + 80, &word80, sizeof(word80));
						LOGF("[prefixscan-probe] tick=%llu buf=%u addr=0x%016" PRIx64 " size=%llu "
						     "word108=%08x(%d) word80=%08x(%d)\n",
						     static_cast<unsigned long long>(
						         m_context.GetCommandScheduler().CurrentTick()),
						     i, src.address, static_cast<unsigned long long>(src.size), word108,
						     ok108 ? 1 : 0, word80, ok80 ? 1 : 0);
					}
				}
			}
		}
		// L3-SCAN3 (L3-C1): full guest preamble port + gated replacement.
		// Env KYTY_PREFIXSCAN_SHADOW=1: every 64th dispatch records the
		// native COMBINED op (preamble+scan) into a scratch arena that
		// replicates the guest A/B_pre/B_scan span, guest dispatch still
		// runs, and a deferred op byte-compares the WHOLE span (A struct +
		// B_pre rows + B_scan), logging the branch (init/merge) per compare.
		// Env KYTY_PREFIXSCAN_REPLACE=1 (default OFF): every non-sampled
		// dispatch that passes all gates (host-verified count within the
		// B_scan source, magic pair equal, merge rows NaN-free, subgroup
		// 64, 1x1x1 geometry, A/B_pre/B_scan binding identification)
		// records the combined op into the REAL buffers and suppresses
		// the guest dispatch below (bookkeeping still runs). Any unproven
		// element falls back to the guest dispatch and is counted/logged
		// as [prefixscan-replace] fallback reason=<name>. When both envs
		// are on, sampled dispatches stay shadow+guest (live oracle);
		// all others are replaced. DownloadMemorySync flushes the current
		// tick (same pattern as the probe above / L3-SCAN2 shadow).
		// L3-SCAN4: the body now lives in TryPrefixScanAtDispatchSite
		// (above), shared with the thin-replay sites in renderThin.cpp;
		// replacement additionally requires the ENC2 §6.1 builder RA
		// (kPrefixScanDominantBuilderRa) via ComputeDispatchTrace::current
		// (KYTY_COMPUTE_DISPATCH_ORIGINS=1), shadow does not.
		// ENC-IMPL Phase 1 (ENCLOSING_ROUTINES_2.md section 10): additive
		// shadow-token consumption for the 817d dispatch. Pops the oldest
		// builder token (FIFO minted by stub30, stamped at the submit seam)
		// and logs alignment vs this live dispatch (resolved shader_hash is
		// the module-registry lookup result; cs_regs.data_addr is the live
		// guest shader address; ComputeDispatchTrace::current is the CP RA).
		// Log-only: the guest dispatch and the prefix-scan shadow/replace
		// blocks below are untouched, and nothing is suppressed (Phase 2
		// design in the doc). Gated rt_pass==0 so check passes of the same
		// dispatch do not consume twice. Known Phase-1 limitation: an 817d
		// dispatch consumed before this record lambda (thin/meta paths in
		// DispatchDirect) or lost to the pipeline-missing early return above
		// never reaches here and shows up as empty-queue/mismatch counts.
		{
			static const bool l3_shadow_enabled = [] {
				const char* setting = std::getenv("KYTY_L3_BUILDER_SHADOW");
				return setting != nullptr && std::string_view(setting) == "1";
			}();
			if (l3_shadow_enabled &&
			    (&AgcDriverL3BuilderShadowConsumeNext_nid_no_patch != nullptr) &&
			    program.shader_hash == NativeBackend::kPrefixScanGuestShaderHash && rt_pass == 0) {
				static std::atomic<uint64_t> token_matched {0};
				static std::atomic<uint64_t> token_mismatched {0};
				static std::atomic<uint64_t> token_empty {0};
				uint64_t token_seq = 0, token_serial = 0, token_data = 0, token_ra = 0;
				uint32_t token_ordinal = 0, token_stamped = 0;
				const uint64_t cp_ra = ComputeDispatchTrace::current.caller_return;
				const uint64_t cp_data = cs_regs.cs_regs.data_addr;
				if (AgcDriverL3BuilderShadowConsumeNext_nid_no_patch(&token_seq, &token_serial, &token_ordinal,
				                                                     &token_data, &token_ra, &token_stamped)) {
					const bool        data_match = token_stamped != 0 && token_data == cp_data;
					const bool        ra_match   = token_stamped != 0 && token_ra != 0 && token_ra == cp_ra;
					const bool        dims_match = thread_group_x == 1u && thread_group_y == 1u && thread_group_z == 1u;
					const char*       reason     = token_stamped == 0   ? "unstamped"
					                                 : !data_match         ? "data_addr"
					                                 : !ra_match           ? "builder_ra"
					                                 : !dims_match         ? "dims"
					                                                     : "";
					if (reason[0] == '\0') {
						const uint64_t n = token_matched.fetch_add(1, std::memory_order_relaxed) + 1;
						if (n <= 16 || n % 64 == 0) {
							LOGF("[l3-shadow-token] match seq=%llu serial=%llu ordinal=%u token_data=0x%016" PRIx64
							     " cp_data=0x%016" PRIx64 " token_ra=0x%" PRIx64 " cp_ra=0x%" PRIx64
							     " hash=0x%016" PRIx64 " groups=%ux%ux%u tick=%llu matched=%llu mismatched=%llu\n",
							     static_cast<unsigned long long>(token_seq),
							     static_cast<unsigned long long>(token_serial), token_ordinal, token_data, cp_data,
							     token_ra, cp_ra, program.shader_hash, thread_group_x, thread_group_y, thread_group_z,
							     static_cast<unsigned long long>(m_context.GetCommandScheduler().CurrentTick()),
							     static_cast<unsigned long long>(n),
							     static_cast<unsigned long long>(token_mismatched.load(std::memory_order_relaxed)));
						}
					} else {
						const uint64_t n = token_mismatched.fetch_add(1, std::memory_order_relaxed) + 1;
						if (n <= 64 || n % 64 == 0) {
							LOGF("[l3-shadow-token] MISMATCH reason=%s seq=%llu serial=%llu ordinal=%u stamped=%u "
							     "token_data=0x%016" PRIx64 " cp_data=0x%016" PRIx64 " token_ra=0x%" PRIx64
							     " cp_ra=0x%" PRIx64 " hash=0x%016" PRIx64 " groups=%ux%ux%u tick=%llu matched=%llu mismatched=%llu\n",
							     reason, static_cast<unsigned long long>(token_seq),
							     static_cast<unsigned long long>(token_serial), token_ordinal, token_stamped, token_data,
							     cp_data, token_ra, cp_ra, program.shader_hash, thread_group_x, thread_group_y,
							     thread_group_z,
							     static_cast<unsigned long long>(m_context.GetCommandScheduler().CurrentTick()),
							     static_cast<unsigned long long>(token_matched.load(std::memory_order_relaxed)),
							     static_cast<unsigned long long>(n));
						}
					}
					const uint64_t total = token_matched.load(std::memory_order_relaxed) +
					                       token_mismatched.load(std::memory_order_relaxed);
					if (total != 0 && total % 256 == 0) {
						uint64_t minted = 0, dropped = 0, rejected_addr = 0, unresolved = 0, stamped_total = 0;
						if (&AgcDriverL3BuilderShadowCounters_nid_no_patch != nullptr) {
							AgcDriverL3BuilderShadowCounters_nid_no_patch(&minted, &dropped, &rejected_addr,
							                                              &unresolved, &stamped_total);
						}
						LOGF("[l3-shadow-token] summary matched=%llu mismatched=%llu empty=%llu minted=%llu "
						     "dropped=%llu rejected_addr=%llu unresolved=%llu stamped=%llu\n",
						     static_cast<unsigned long long>(token_matched.load(std::memory_order_relaxed)),
						     static_cast<unsigned long long>(token_mismatched.load(std::memory_order_relaxed)),
						     static_cast<unsigned long long>(token_empty.load(std::memory_order_relaxed)),
						     static_cast<unsigned long long>(minted), static_cast<unsigned long long>(dropped),
						     static_cast<unsigned long long>(rejected_addr),
						     static_cast<unsigned long long>(unresolved),
						     static_cast<unsigned long long>(stamped_total));
					}
				} else {
					const uint64_t n = token_empty.fetch_add(1, std::memory_order_relaxed) + 1;
					if (n <= 16 || n % 64 == 0) {
						LOGF("[l3-shadow-token] empty-queue cp_data=0x%016" PRIx64 " cp_ra=0x%" PRIx64
						     " hash=0x%016" PRIx64 " groups=%ux%ux%u tick=%llu empty=%llu matched=%llu mismatched=%llu\n",
						     cp_data, cp_ra, program.shader_hash, thread_group_x, thread_group_y, thread_group_z,
						     static_cast<unsigned long long>(m_context.GetCommandScheduler().CurrentTick()),
						     static_cast<unsigned long long>(n),
						     static_cast<unsigned long long>(token_matched.load(std::memory_order_relaxed)),
						     static_cast<unsigned long long>(token_mismatched.load(std::memory_order_relaxed)));
					}
				}
			}
		}
		bool prefixscan_replaced = false;
		if (program.shader_hash == NativeBackend::kPrefixScanGuestShaderHash && rt_pass == 0 &&
		    !op_ts_suspect && NativeBackend::PrefixScanIntegrationEnabled()) {
			std::vector<NativeBackend::PrefixScanSiteSegment> scan_segments;
			scan_segments.reserve(descriptor_stage->buffer_sources.size());
			for (uint32_t i = 0; i < descriptor_stage->buffer_sources.size(); ++i) {
				const auto& src = descriptor_stage->buffer_sources[i];
				NativeBackend::PrefixScanSiteSegment seg {};
				seg.address = src.address;
				seg.size    = src.size;
				if (i < descriptor_stage->buffers.size() &&
				    descriptor_stage->buffers[i].buffer != nullptr) {
					seg.buffer      = static_cast<VkBuffer>(descriptor_stage->buffers[i].buffer);
					seg.host_offset = descriptor_stage->buffers[i].offset;
				}
				scan_segments.push_back(seg);
			}
			NativeBackend::PrefixScanSiteInput scan_input {};
			scan_input.command_buffer = &buffer;
			scan_input.graphics       = &m_context.GetGraphics();
			scan_input.buffer_cache   = &m_context.GetBufferCache();
			scan_input.scheduler      = &m_context.GetCommandScheduler();
			scan_input.subgroup_size  = input_info.host_subgroup_size;
			scan_input.groups[0]      = thread_group_x;
			scan_input.groups[1]      = thread_group_y;
			scan_input.groups[2]      = thread_group_z;
			// ENC2 §6.1: builder RA threaded via the operation origin scope;
			// 0 when KYTY_COMPUTE_DISPATCH_ORIGINS is off (replacement then
			// never fires; shadow evidence still gathers).
			scan_input.builder_ra = ComputeDispatchTrace::current.caller_return;
			scan_input.suspect    = op_ts_suspect;
			scan_input.segments   = scan_segments;
			prefixscan_replaced = NativeBackend::TryPrefixScanAtDispatchSite(scan_input) ==
			                        NativeBackend::PrefixScanSiteOutcome::Replaced;
		}
		// L3-ARGSGEN integration: native replacement for guest shader
		// d812658a (indirect-args finalizer: OUT_lo = halve(C[4]) gated by
		// flag word *(SRT_s2+4744)+136, OUT_hi = C[5] iff s6 != 0).
		// KYTY_ARGSGEN_SHADOW=1: every 64th dispatch records the native op
		// into a scratch arena (real counters/flag read-only), the guest
		// dispatch still runs, and a deferred op compares the OUT words
		// against the guest outputs. KYTY_ARGSGEN_REPLACE=1 (default OFF):
		// every non-sampled validated dispatch records the native op into
		// the REAL buffers and suppresses the guest dispatch below (op-ts /
		// breadcrumb / counter bookkeeping still runs, via
		// NoteNativeDispatch). Identification (prefix-scan pattern):
		// program buffer resources classify counters (read-only) vs
		// lo/hi (written-only, ordered by first_use_pc); the three
		// ShaderBufferResource descriptors are cross-checked against the
		// SRT descriptors read from guest memory at the s4 user-data base
		// (+0 counters, +32 lo, +16 hi), and the flag pointer qword is read
		// at the s2 base +4744 (word at +136). Host segments come from
		// find_segment over the prepared bindings; the flag word is not a
		// bound buffer, so it falls back to BufferCache::ObtainRange. Any
		// unproven element falls back to the guest dispatch unchanged.
		bool argsgen_replaced = false;
		if (program.shader_hash == NativeBackend::kArgsGenGuestFinalizerHash && rt_pass == 0 &&
		    !op_ts_suspect) {
			static const bool shadow_enabled = [] {
				const char* setting = std::getenv("KYTY_ARGSGEN_SHADOW");
				return setting != nullptr && std::string_view(setting) == "1";
			}();
			static const bool replace_enabled = [] {
				const char* setting = std::getenv("KYTY_ARGSGEN_REPLACE");
				return setting != nullptr && std::string_view(setting) == "1";
			}();
			if (shadow_enabled || replace_enabled) {
				static std::atomic<uint64_t> argsgen_seen {0};
				const uint64_t dispatch_index    = argsgen_seen.fetch_add(1, std::memory_order_relaxed);
				const bool     sampled_shadow    = shadow_enabled && (dispatch_index % 64 == 0);
				const bool     replace_candidate = replace_enabled && !sampled_shadow;
				if (sampled_shadow || replace_candidate) {
					static std::atomic<uint64_t> replaced_ops {0};
					static std::atomic<uint64_t> replace_fallback[16] {};
					static std::atomic<uint64_t> ident_logged {0};
					static NativeBackend::ArgsGenPipeline argsgen_pipeline {};
					static NativeBackend::VulkanDispatch argsgen_dispatch {};
					static vk::DescriptorPool argsgen_pool = nullptr;
					static bool argsgen_tried              = false;
					static bool argsgen_failed             = false;
					const auto note_fallback = [&](NativeBackend::ArgsGenReject reason, const char* what) {
						const uint32_t index = static_cast<uint32_t>(reason) < 16
						                           ? static_cast<uint32_t>(reason)
						                           : 15u;
						const uint64_t n = replace_fallback[index].fetch_add(1, std::memory_order_relaxed) + 1;
						if (replace_candidate && n <= 8) {
							LOGF("[argsgen-replace] fallback reason=%s (%s) tick=%llu n=%llu\n",
							     NativeBackend::ArgsGenRejectName(reason), what,
							     static_cast<unsigned long long>(
							         m_context.GetCommandScheduler().CurrentTick()),
							     static_cast<unsigned long long>(n));
						}
					};
					auto& graphics = m_context.GetGraphics();
					const auto ensure_pipeline = [&]() -> bool {
						if (!argsgen_tried) {
							argsgen_tried = true;
							const VkDevice device = static_cast<VkDevice>(graphics.device);
							argsgen_dispatch      = NativeBackend::LoadVulkanDispatch(
							    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr, device);
							const auto created = NativeBackend::CreateArgsGenPipeline(device, argsgen_dispatch);
							if (!created) {
								argsgen_failed = true;
								LOGF("[argsgen] pipeline creation failed: %s\n", created.message.c_str());
							} else {
								argsgen_pipeline = created.value;
								vk::DescriptorPoolSize pool_size {vk::DescriptorType::eStorageBuffer, 8192};
								vk::DescriptorPoolCreateInfo pool_info {};
								pool_info.flags            = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet;
								pool_info.maxSets          = 4096;
								pool_info.poolSizeCount    = 1;
								pool_info.pPoolSizes       = &pool_size;
								if (graphics.device.createDescriptorPool(&pool_info, nullptr, &argsgen_pool) !=
								    vk::Result::eSuccess) {
									argsgen_failed = true;
									LOGF("[argsgen] descriptor pool creation failed\n");
								}
							}
						}
						return !argsgen_failed && argsgen_pipeline.valid() && argsgen_pool != nullptr &&
						       argsgen_dispatch.cmd_bind_pipeline != nullptr &&
						       argsgen_dispatch.cmd_bind_descriptor_sets != nullptr &&
						       argsgen_dispatch.cmd_push_constants != nullptr &&
						       argsgen_dispatch.cmd_dispatch != nullptr &&
						       argsgen_dispatch.cmd_pipeline_barrier != nullptr;
					};
					const auto argsgen_once = [&] {
						auto& cache = m_context.GetBufferCache();
						if (thread_group_x != 1 || thread_group_y != 1 || thread_group_z != 1) {
							note_fallback(NativeBackend::ArgsGenReject::InvalidArgument, "dispatch-geometry");
							return;
						}
						// Classify program buffer resources: counters is the
						// sole read-only buffer; lo/hi are the written-only
						// buffers ordered by first_use_pc (guest stores at
						// 0x6c = lo, 0x90 = hi; counter loads at 0x2c).
						int32_t  counters_idx = -1;
						uint32_t written_only[2] = {UINT32_MAX, UINT32_MAX};
						uint32_t written_count   = 0;
						bool     classified      = program.info.buffers.size() == 3;
						for (uint32_t i = 0; classified && i < program.info.buffers.size(); ++i) {
							const auto& b = program.info.buffers[i];
							if (b.read && !b.written) {
								if (counters_idx >= 0) classified = false;
								counters_idx = static_cast<int32_t>(i);
							} else if (b.written && !b.read) {
								if (written_count >= 2) {
									classified = false;
								} else {
									written_only[written_count++] = i;
								}
							} else {
								classified = false;
							}
						}
						if (classified && written_count == 2) {
							if (program.info.buffers[written_only[0]].first_use_pc >
							    program.info.buffers[written_only[1]].first_use_pc) {
								std::swap(written_only[0], written_only[1]);
							}
							classified = counters_idx >= 0 &&
							             program.info.buffers[static_cast<size_t>(counters_idx)].first_use_pc <
							                 program.info.buffers[written_only[0]].first_use_pc &&
							             program.info.buffers[written_only[0]].first_use_pc <
							                 program.info.buffers[written_only[1]].first_use_pc;
						} else {
							classified = false;
						}
						if (!classified || resources.buffers.size() < program.info.buffers.size() ||
						    resources.buffers[static_cast<size_t>(counters_idx)].dword_count < 4 ||
						    resources.buffers[written_only[0]].dword_count < 4 ||
						    resources.buffers[written_only[1]].dword_count < 4) {
							note_fallback(NativeBackend::ArgsGenReject::InvalidArgument, "buffer-classification");
							return;
						}
						const uint32_t lo_idx = written_only[0];
						const uint32_t hi_idx = written_only[1];
						const auto counters_desc = DecodeNativeDescriptor<ShaderBufferResource>(
						    resources.buffers[static_cast<size_t>(counters_idx)]);
						const auto lo_desc =
						    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[lo_idx]);
						const auto hi_desc =
						    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[hi_idx]);
						const uint64_t counters_base = counters_desc.Base48();
						const uint64_t lo_base       = lo_desc.Base48();
						const uint64_t hi_base       = hi_desc.Base48();
						if (counters_base == 0 || lo_base == 0 || hi_base == 0) {
							note_fallback(NativeBackend::ArgsGenReject::NullBuffer, "descriptor-base");
							return;
						}
						// User-data words: s2/s3 = flag SRT base, s4/s5 =
						// descriptor SRT base, s6 = hi-write gate (guest IR).
						const auto user_word = [&](uint32_t reg, uint32_t& out) -> bool {
							if (reg < program.user_data_base) return false;
							const uint64_t index = uint64_t {reg} - program.user_data_base;
							if (index >= resources.user_data.size()) return false;
							out = resources.user_data[static_cast<size_t>(index)];
							return true;
						};
						uint32_t s2_lo = 0, s2_hi = 0, s4_lo = 0, s4_hi = 0, s6 = 0;
						if (!user_word(2, s2_lo) || !user_word(3, s2_hi) || !user_word(4, s4_lo) ||
						    !user_word(5, s4_hi) || !user_word(6, s6)) {
							note_fallback(NativeBackend::ArgsGenReject::InvalidArgument, "user-data");
							return;
						}
						const uint64_t srt_s2 = uint64_t {s2_lo} | (uint64_t {s2_hi} & 0xffffu) << 32u;
						const uint64_t srt_s4 = uint64_t {s4_lo} | (uint64_t {s4_hi} & 0xffffu) << 32u;
						const bool     write_hi = s6 != 0;
						const auto readable_range = [&](uint64_t address, uint64_t size) {
							return address != 0 && (address & 3u) == 0 && GuestRange {address, size}.Valid() &&
							       LibKernel::Memory::IsFullyMapped(address, size);
						};
						// SRT descriptors at s4+0/+16/+32 (48B) must match the
						// materialized snapshot descriptors (cross-check).
						std::array<uint32_t, 12> srt_words {};
						if (!readable_range(srt_s4, sizeof(srt_words))) {
							note_fallback(NativeBackend::ArgsGenReject::NullBuffer, "srt-descriptor-range");
							return;
						}
						(void)cache.DownloadMemorySync(srt_s4, sizeof(srt_words));
						if (!LibKernel::Memory::TryReadBacking(srt_s4, srt_words.data(), sizeof(srt_words))) {
							note_fallback(NativeBackend::ArgsGenReject::InvalidArgument, "srt-descriptor-readback");
							return;
						}
						const auto srt_descriptor = [&](uint32_t byte_offset) {
							ShaderBufferResource desc {};
							std::memcpy(desc.fields, &srt_words[byte_offset / sizeof(uint32_t)],
							            sizeof(desc.fields));
							return desc;
						};
						if (srt_descriptor(0).Base48() != counters_base || srt_descriptor(32).Base48() != lo_base ||
						    srt_descriptor(16).Base48() != hi_base) {
							note_fallback(NativeBackend::ArgsGenReject::InvalidArgument, "srt-descriptor-crosscheck");
							return;
						}
						// Flag pointer qword at s2+4744; flag word at +136.
						if (srt_s2 == 0 || srt_s2 > UINT64_MAX - 4744u - 8u ||
						    !readable_range(srt_s2 + 4744u, 8)) {
							note_fallback(NativeBackend::ArgsGenReject::NullBuffer, "flag-pointer-range");
							return;
						}
						(void)cache.DownloadMemorySync(srt_s2 + 4744u, 8);
						uint64_t flag_ptr = 0;
						if (!LibKernel::Memory::TryReadBacking(srt_s2 + 4744u, &flag_ptr, sizeof(flag_ptr))) {
							note_fallback(NativeBackend::ArgsGenReject::InvalidArgument, "flag-pointer-readback");
							return;
						}
						flag_ptr &= 0xffffffffffffull;
						if (flag_ptr == 0 || flag_ptr > UINT64_MAX - 136u - 4u) {
							note_fallback(NativeBackend::ArgsGenReject::NullBuffer, "flag-pointer");
							return;
						}
						const uint64_t flag_guest = flag_ptr + 136u;
						struct Seg {
							bool        ok          = false;
							vk::Buffer  buffer      = nullptr;
							uint64_t    host_offset = 0;
							uint64_t    remaining   = 0;
						};
						const auto find_segment = [&](uint64_t guest, uint64_t need) {
							Seg seg;
							for (uint32_t i = 0; i < descriptor_stage->buffer_sources.size(); ++i) {
								if (i >= descriptor_stage->buffers.size() ||
								    descriptor_stage->buffers[i].buffer == nullptr) {
									continue;
								}
								const auto& src = descriptor_stage->buffer_sources[i];
								if (guest >= src.address && guest - src.address <= src.size &&
								    need <= src.size - (guest - src.address)) {
									seg.ok          = true;
									seg.buffer      = descriptor_stage->buffers[i].buffer;
									seg.host_offset = descriptor_stage->buffers[i].offset + (guest - src.address);
									seg.remaining   = src.size - (guest - src.address);
									return seg;
								}
							}
							return seg;
						};
						const uint64_t counter_access_bytes = write_hi ? 24 : 20; // words 4 (+5)
						const Seg      counters_seg = find_segment(counters_base, counter_access_bytes);
						const Seg      lo_seg       = find_segment(lo_base, 4);
						const Seg      hi_seg       = write_hi ? find_segment(hi_base, 4) : Seg {};
						Seg            flag_seg     = find_segment(flag_guest, 4);
						if (!flag_seg.ok) {
							// The flag word is not a bound buffer; resolve
							// its guest range through the buffer cache.
							const auto [flag_buffer, flag_offset] = cache.ObtainRange(flag_guest, 4, false);
							if (flag_buffer != nullptr && flag_buffer->Handle() != nullptr &&
							    flag_buffer->Capacity(flag_offset) >= 4) {
								flag_seg.ok          = true;
								flag_seg.buffer      = flag_buffer->Handle();
								flag_seg.host_offset = flag_offset;
								flag_seg.remaining   = flag_buffer->Capacity(flag_offset);
							}
						}
						if (!counters_seg.ok || !lo_seg.ok || (write_hi && !hi_seg.ok) || !flag_seg.ok) {
							note_fallback(NativeBackend::ArgsGenReject::NullBuffer, "segment-identification");
							return;
						}
						if (ident_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
							LOGF("[argsgen] ident counters=0x%016" PRIx64 " lo=0x%016" PRIx64
							     " hi=0x%016" PRIx64 " flag=0x%016" PRIx64 " s6=0x%08" PRIx32
							     " write_hi=%d tick=%llu\n",
							     counters_base, lo_base, hi_base, flag_guest, s6, write_hi ? 1 : 0,
							     static_cast<unsigned long long>(
							         m_context.GetCommandScheduler().CurrentTick()));
						}
						if (!ensure_pipeline()) {
							note_fallback(NativeBackend::ArgsGenReject::InvalidArgument, "pipeline");
							return;
						}
						const auto alloc_argsgen_set =
						    [&](const std::array<vk::DescriptorBufferInfo, 5>& infos) -> vk::DescriptorSet {
							if (argsgen_pool == nullptr) return nullptr;
							vk::DescriptorSetLayout layout {argsgen_pipeline.set_layout};
							vk::DescriptorSetAllocateInfo alloc_info {};
							alloc_info.descriptorPool      = argsgen_pool;
							alloc_info.descriptorSetCount  = 1;
							alloc_info.pSetLayouts         = &layout;
							vk::DescriptorSet set = nullptr;
							if (graphics.device.allocateDescriptorSets(&alloc_info, &set) != vk::Result::eSuccess) {
								return nullptr;
							}
							std::array<vk::WriteDescriptorSet, 5> writes {};
							for (uint32_t i = 0; i < 5; ++i) {
								writes[i].dstSet          = set;
								writes[i].dstBinding      = i;
								writes[i].descriptorCount = 1;
								writes[i].descriptorType  = vk::DescriptorType::eStorageBuffer;
								writes[i].pBufferInfo     = &infos[i];
							}
							graphics.device.updateDescriptorSets(5, writes.data(), 0, nullptr);
							return set;
						};
						const auto record_native = [&](const NativeBackend::ArgsGenDesc& desc,
						                               vk::DescriptorSet set) {
							const auto dispatch_copy  = argsgen_dispatch;
							const auto pipeline_copy  = argsgen_pipeline;
							vk_buffer.RecordRaw([dispatch_copy, pipeline_copy, set, desc](vk::CommandBuffer cmd) {
								(void)NativeBackend::RecordArgsGen(static_cast<VkCommandBuffer>(cmd), dispatch_copy,
								                                     pipeline_copy, static_cast<VkDescriptorSet>(set),
								                                     desc, nullptr);
							});
						};
						const auto free_set_deferred = [&](vk::DescriptorSet set) {
							if (set == nullptr) return;
							const vk::Device device = graphics.device;
							const vk::DescriptorPool pool = argsgen_pool;
							m_context.GetCommandScheduler().DeferHostOperation(
							    [device, pool, set]() mutable {
								    const auto freed = device.freeDescriptorSets(pool, 1, &set);
								    (void)freed;
							    });
						};
						// Desc bindings are segment-relative (offsets are
						// carried by the descriptor ranges, push offsets
						// are 0); capacities are the accessed word counts.
						NativeBackend::ArgsGenDesc desc {};
						desc.counter_buffer           = static_cast<VkBuffer>(counters_seg.buffer);
						desc.counter_offset_bytes     = 0;
						desc.counter_capacity_words   = static_cast<uint32_t>(counter_access_bytes / 4);
						desc.flag_buffer              = static_cast<VkBuffer>(flag_seg.buffer);
						desc.flag_offset_bytes        = 0;
						desc.flag_capacity_words      = 1;
						desc.write_lo                 = true;
						desc.write_hi                 = write_hi;
						desc.write_draw               = false;
						desc.barrier_before           = true;
						std::array<vk::DescriptorBufferInfo, 5> infos {};
						infos[0] = {counters_seg.buffer, counters_seg.host_offset, counter_access_bytes};
						infos[1] = {flag_seg.buffer, flag_seg.host_offset, 4};
						infos[4] = {counters_seg.buffer, counters_seg.host_offset, 4}; // draw dummy
						if (sampled_shadow) {
							static Buffer* argsgen_arena = nullptr;
							if (argsgen_arena == nullptr) {
								argsgen_arena = new Buffer(graphics, m_context.GetCommandScheduler(),
								                           MemoryUsage::Download, 0,
								                           AllFlags | vk::BufferUsageFlagBits::eStorageBuffer,
								                           uint64_t {4096});
								if (argsgen_arena->Handle() == nullptr) {
									note_fallback(NativeBackend::ArgsGenReject::NullBuffer, "arena");
									return;
								}
							}
							desc.dispatch_lo_buffer          = static_cast<VkBuffer>(argsgen_arena->Handle());
							desc.dispatch_lo_offset_bytes    = 0;
							desc.dispatch_lo_capacity_words  = 1;
							infos[2] = {argsgen_arena->Handle(), 0, 4};
							if (write_hi) {
								desc.dispatch_hi_buffer         = static_cast<VkBuffer>(argsgen_arena->Handle());
								desc.dispatch_hi_offset_bytes   = 0;
								desc.dispatch_hi_capacity_words = 1;
								infos[3] = {argsgen_arena->Handle(), 16, 4};
							} else {
								infos[3] = infos[4];
							}
							const auto validation = NativeBackend::ValidateArgsGenDesc(desc);
							if (validation != NativeBackend::ArgsGenReject::None) {
								note_fallback(validation, "shadow-desc");
								return;
							}
							vk::DescriptorSet set = alloc_argsgen_set(infos);
							if (set == nullptr) {
								note_fallback(NativeBackend::ArgsGenReject::InvalidArgument, "descriptor-set");
								return;
							}
							vk_buffer.fillBuffer(argsgen_arena->Handle(), 0, 32, 0xdeadbeefu);
							record_native(desc, set);
							auto* const cache_ptr       = &cache;
							Buffer* const arena_ptr     = argsgen_arena;
							const uint64_t tick         = m_context.GetCommandScheduler().CurrentTick();
							const vk::Device device     = graphics.device;
							const vk::DescriptorPool pool = argsgen_pool;
							m_context.GetCommandScheduler().DeferHostOperation(
							    [cache_ptr, arena_ptr, lo_base, hi_base, write_hi, tick, device, pool,
							     set]() mutable {
								    static std::atomic<uint64_t> compared {0};
								    static std::atomic<uint64_t> mismatched {0};
								    uint32_t guest_lo = 0, guest_hi = 0;
								    bool ok = cache_ptr->DownloadMemorySync(lo_base, 4);
								    ok = LibKernel::Memory::TryReadBacking(lo_base, &guest_lo, 4) && ok;
								    if (write_hi) {
									    ok = cache_ptr->DownloadMemorySync(hi_base, 4) && ok;
									    ok = LibKernel::Memory::TryReadBacking(hi_base, &guest_hi, 4) && ok;
								    }
								    arena_ptr->Invalidate(0, 32);
								    std::array<uint32_t, 8> native {};
								    std::memcpy(native.data(), arena_ptr->Mapped().data(), 32);
								    const uint64_t n_compared = compared.fetch_add(1, std::memory_order_relaxed) + 1;
								    const bool lo_match = native[0] == guest_lo;
								    const bool hi_match = !write_hi || native[4] == guest_hi;
								    if (lo_match && hi_match) {
									    if (n_compared <= 8) {
										    LOGF("[argsgen-shadow] match lo=0x%08x hi=0x%08x write_hi=%d "
										         "tick=%llu compared=%llu mismatched=%llu ok=%d\n",
										         guest_lo, guest_hi, write_hi ? 1 : 0,
										         static_cast<unsigned long long>(tick),
										         static_cast<unsigned long long>(n_compared),
										         static_cast<unsigned long long>(mismatched.load()), ok ? 1 : 0);
									    }
								    } else {
									    const uint64_t n_mismatch =
									        mismatched.fetch_add(1, std::memory_order_relaxed) + 1;
									    if (n_mismatch <= 64 || n_mismatch % 64 == 0) {
										    LOGF("[argsgen-shadow] MISMATCH lo guest=0x%08x native=0x%08x "
										         "hi guest=0x%08x native=0x%08x write_hi=%d tick=%llu "
										         "compared=%llu mismatched=%llu ok=%d\n",
										         guest_lo, native[0], guest_hi, native[4], write_hi ? 1 : 0,
										         static_cast<unsigned long long>(tick),
										         static_cast<unsigned long long>(n_compared),
										         static_cast<unsigned long long>(n_mismatch), ok ? 1 : 0);
									    }
								    }
								    if (set != nullptr) {
									    const auto freed = device.freeDescriptorSets(pool, 1, &set);
									    (void)freed;
								    }
							    });
							return;
						}
						// Replacement: native op into the REAL buffers.
						desc.dispatch_lo_buffer         = static_cast<VkBuffer>(lo_seg.buffer);
						desc.dispatch_lo_offset_bytes   = 0;
						desc.dispatch_lo_capacity_words = 1;
						infos[2] = {lo_seg.buffer, lo_seg.host_offset, 4};
						if (write_hi) {
							desc.dispatch_hi_buffer         = static_cast<VkBuffer>(hi_seg.buffer);
							desc.dispatch_hi_offset_bytes   = 0;
							desc.dispatch_hi_capacity_words = 1;
							infos[3] = {hi_seg.buffer, hi_seg.host_offset, 4};
						} else {
							infos[3] = infos[4];
						}
						const auto validation = NativeBackend::ValidateArgsGenDesc(desc);
						if (validation != NativeBackend::ArgsGenReject::None) {
							note_fallback(validation, "replace-desc");
							return;
						}
						vk::DescriptorSet set = alloc_argsgen_set(infos);
						if (set == nullptr) {
							note_fallback(NativeBackend::ArgsGenReject::InvalidArgument, "descriptor-set");
							return;
						}
						record_native(desc, set);
						free_set_deferred(set);
						argsgen_replaced = true;
						const uint64_t n_replaced = replaced_ops.fetch_add(1, std::memory_order_relaxed) + 1;
						if (n_replaced <= 8 || n_replaced % 1000 == 0) {
							LOGF("[argsgen-replace] replaced write_hi=%d tick=%llu total=%llu\n",
							     write_hi ? 1 : 0,
							     static_cast<unsigned long long>(
							         m_context.GetCommandScheduler().CurrentTick()),
							     static_cast<unsigned long long>(n_replaced));
						}
					};
					argsgen_once();
				}
			}
		}
		if (op_ts_suspect) {
			static std::atomic<uint32_t> direct_suspect_logged {0};
			if (direct_suspect_logged.fetch_add(1, std::memory_order_relaxed) < 16) {
				LOGF("GPU: skipped direct dispatch shader 0x%016llx groups %ux%ux%u (suspect window; "
				     "stale/unwritten producer data?)\n",
				     static_cast<unsigned long long>(program.shader_hash), thread_group_x, thread_group_y,
				     thread_group_z);
			}
			Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch, Common::SkipLog::Cause::NoPipeline,
			                      program.shader_hash);
		} else if (prefixscan_replaced || argsgen_replaced) {
			// L3-SCAN3/L3-ARGSGEN: guest suppressed; op-ts/breadcrumb/linked/counter
			// bookkeeping below still runs, via the native counter.
			m_context.GetCommandScheduler().NoteNativeDispatch();
		} else if ((mode & DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE) != 0 && program.info.uses_gds &&
		    group_threads <= input_info.wave_size && !input_info.lds_storage) {
			for (uint32_t z = 0; z < thread_group_z; ++z) {
				for (uint32_t y = 0; y < thread_group_y; ++y) {
					for (uint32_t x = 0; x < thread_group_x; ++x) {
						if ((x | y | z) != 0u) {
							ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
						}
						vk_buffer.dispatchBase(x, y, z, 1, 1, 1);
					}
				}
			}
		} else {
			vk_buffer.dispatch(thread_group_x, thread_group_y, thread_group_z);
		}
		OpTimestamps::Stamp(vk_buffer, op_ts_pair, true);
		if (!op_ts_suspect && !prefixscan_replaced && !argsgen_replaced) {
			m_context.GetCommandScheduler().NotePm4Dispatch();
		}
		if (GpuBreadcrumbs::Enabled()) {
			GpuBreadcrumbs::Entry entry {};
			entry.kind       = GpuBreadcrumbs::Kind::Dispatch;
			entry.tag        = "Compute";
			entry.tick       = m_context.GetCommandScheduler().CurrentTick();
			entry.submission = GpuBreadcrumbs::LastSubmissionId();
			entry.flags      = GpuBreadcrumbs::Flag::ComputePipeline;
			entry.flags |= input_info.dispatch_indirect_threads ? GpuBreadcrumbs::Flag::Indirect : 0u;
			entry.flags |= input_info.async_compute ? GpuBreadcrumbs::Flag::AsyncCompute : 0u;
			entry.flags |= use_thread_dimensions ? GpuBreadcrumbs::Flag::ThreadDimensions : 0u;
			entry.flags |= pipeline.uses_push_descriptors ? GpuBreadcrumbs::Flag::PushDescriptors : 0u;
			entry.flags |= program.info.uses_image_heap ? GpuBreadcrumbs::Flag::ImageHeap : 0u;
			entry.shader[0] = program.shader_hash;
			entry.dim[0]    = input_info.workgroup_counts[0];
			entry.dim[1]    = input_info.workgroup_counts[1];
			entry.dim[2]    = input_info.workgroup_counts[2];
			entry.instances = 1u;
			GpuBreadcrumbs::Record(entry);
		}
		if (rt_pass == 5 || rt_pass == 6) m_generic_check->Timestamp(vk_buffer, rt_pass == 5 ? 1 : 3);
		NoteLinkedDispatch(*input_info.stage.module, pipeline);
		Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
		if (rt_pass == 1) {
			RtCheck().AfterOracle(bindings, counted);
		} else if (rt_pass == 2) {
			RtCheck().AfterGuest(bindings);
		} else if (rt_pass == 3) {
			SplitCheck().AfterSplit(bindings);
		} else if (rt_pass == 4) {
			SplitCheck().AfterPairs(bindings);
		} else if (rt_pass == 5) {
			m_generic_check->AfterSplit(bindings);
		} else if (rt_pass == 6) {
			m_generic_check->AfterPairs(bindings);
		}

		m_deferred_barrier       = true;
		m_deferred_barrier_queue = m_guest_queue;
		ResetBindings();
		if (m_refused_fill.address != 0) {
			m_context.GetTextureCache().NoteMetaFill(m_refused_fill.address, m_refused_fill.size,
			                                         m_refused_fill.value, false);
		}
	};
	ShaderComputeInputInfo generic;
	ShaderRecompiler::IR::ResourceSnapshot aligned;
	if (BeginGenericCheck(input_info, buffer, generic, aligned)) {
		record(generic, 5);
		record(input_info, m_generic_check->Active() ? 6 : 0);
		return;
	}
	if (RtCheck().Sample(*compute_module, buffer)) {
		const auto             hash   = compute_module->info.shader_hash;
		ShaderComputeInputInfo guest  = pristine;
		bool                   queued = false;
		const auto* guest_module = m_context.GetPipelineCache().GetGuestComputeProgramQueued(cs_regs, guest, queued);
		if (guest_module != nullptr) {
			thread_dimensions(guest);
		}
		if (guest_module == nullptr || m_context.GetPipelineCache().TryGetComputePipeline(guest) == nullptr) {
			RtCheck().Defer(hash, queued);
		} else if (RtCheck().Begin(hash)) {
			record(input_info, 1);
			if (RtCheck().Active()) {
				record(guest, 2);
			}
			return;
		}
	} else if (SplitCheck().Sample(*compute_module, input_info, buffer)) {
		ShaderComputeInputInfo pairs  = pristine;
		bool                   queued = false;
		const auto* pairs_module = m_context.GetPipelineCache().GetLanePairsComputeProgramQueued(cs_regs, pairs, queued);
		if (pairs_module != nullptr) {
			thread_dimensions(pairs);
		}
		if (pairs_module == nullptr || m_context.GetPipelineCache().TryGetComputePipeline(pairs) == nullptr) {
			SplitCheck().Defer(compute_module->info.shader_hash, queued);
		} else if (SplitCheck().Begin(*compute_module, *pairs_module)) {
			record(SplitCheck().Witness() ? pairs : input_info, 3);
			if (SplitCheck().Active()) {
				record(pairs, 4);
			}
			return;
		}
	}
	const uint32_t dispatch_groups[] {thread_group_x, thread_group_y, thread_group_z};
	if (!Config::GraphicsDebugDumpEnabled() &&
	    TryThinResolvedDispatch(buffer, cs_regs, input_info, dispatch_groups, mode, async_compute)) {
		return;
	}
	record(input_info, 0);
}

struct IndirectThreadClamps {
	static constexpr uint32_t Slots = 1024;

	IndirectThreadClamps(GraphicContext& graphics, CommandScheduler& scheduler)
	    : stride(std::max<uint64_t>(sizeof(uint32_t), graphics.GetPhysicalDeviceProperties().limits.nonCoherentAtomSize)),
	      buffer(graphics, scheduler, MemoryUsage::Download, 0, AllFlags, Slots * stride, MemoryTelemetry::Kind::Indirect) {}

	uint32_t Acquire() {
		Common::LockGuard lock(mutex);
		for (uint32_t tries = 0; tries < Slots; ++tries) {
			const auto slot = next++ % Slots;
			if (!pending[slot]) {
				pending[slot] = true;
				return slot;
			}
		}
		return Slots;
	}

	void Finish(uint32_t slot, uint64_t shader_hash) {
		const auto offset = slot * stride;
		buffer.Invalidate(offset, sizeof(uint32_t));
		uint32_t status = 0;
		std::memcpy(&status, buffer.Mapped().data() + offset, sizeof(status));
		if (status == 2u) {
			// The GPU-side pass found that the group counts would exceed the
			// shared-memory allocation and wrote zero groups. Refusing the dispatch
			// is the safe outcome; aborting the process here would turn a driver
			// guard into an emulator crash.
			Common::HackNotice::Report(
			    "indirect dispatch refused: group counts exceed the shared-memory request",
			    "IndirectThreadPass", shader_hash, 0);
		} else if (status == 3u) {
			Common::HackNotice::Report(
			    "indirect dispatch refused: implausible group count from guest memory",
			    "IndirectThreadPass", shader_hash, 0);
		} else if (status == 1u) {
			Common::HackNotice::Report("indirect dispatch group count clamped to maxComputeWorkGroupCount on the GPU",
			                           "IndirectThreadPass", shader_hash, 0);
		}
		Common::LockGuard lock(mutex);
		pending[slot] = false;
	}

	uint64_t                  stride;
	Buffer                    buffer;
	Common::Mutex             mutex;
	std::array<bool, Slots>   pending {};
	uint32_t                  next = 0;
};

struct IndirectThreadPass {
	IndirectThreadPass(GraphicContext& graphics, CommandScheduler& scheduler)
	    : graphics(graphics), scheduler(scheduler), max_groups(SafeWorkGroupArray(graphics)),
	      clamps(std::make_shared<IndirectThreadClamps>(graphics, scheduler)) {
		const vk::DescriptorSetLayoutBinding bindings[] {
		    {0, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
		    {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
		    {2, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
		    {3, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute, nullptr},
		};
		vk::DescriptorSetLayoutCreateInfo layout_info {};
		layout_info.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
		layout_info.bindingCount = static_cast<uint32_t>(std::size(bindings));
		layout_info.pBindings    = bindings;
		RequireVulkanSuccess(graphics.device.createDescriptorSetLayout(&layout_info, nullptr,
		                                                               &descriptor_layout),
		                     "create indirect-thread descriptor layout");
		vk::PushConstantRange push {vk::ShaderStageFlagBits::eCompute, 0, sizeof(Push)};
		vk::PipelineLayoutCreateInfo pipeline_layout_info {};
		pipeline_layout_info.setLayoutCount         = 1;
		pipeline_layout_info.pSetLayouts            = &descriptor_layout;
		pipeline_layout_info.pushConstantRangeCount = 1;
		pipeline_layout_info.pPushConstantRanges    = &push;
		RequireVulkanSuccess(graphics.device.createPipelineLayout(&pipeline_layout_info, nullptr,
		                                                          &pipeline_layout),
		                     "create indirect-thread pipeline layout");
		const auto module = CompileSPV(INDIRECT_THREAD_DISPATCH_SPV, graphics.device);
		vk::PipelineShaderStageCreateInfo stage {};
		stage.stage  = vk::ShaderStageFlagBits::eCompute;
		stage.module = module;
		stage.pName  = "main";
		vk::ComputePipelineCreateInfo pipeline_info {};
		pipeline_info.stage  = stage;
		pipeline_info.layout = pipeline_layout;
		const auto result =
		    MemoryTelemetry::Create(graphics.device, nullptr, pipeline_info, pipeline);
		graphics.device.destroyShaderModule(module, nullptr);
		RequireVulkanSuccess(result, "create indirect-thread pipeline");
	}
	~IndirectThreadPass() {
		MemoryTelemetry::Destroy(graphics.device, pipeline);
		graphics.device.destroyPipelineLayout(pipeline_layout, nullptr);
		graphics.device.destroyDescriptorSetLayout(descriptor_layout, nullptr);
	}
	KYTY_CLASS_NO_COPY(IndirectThreadPass);

	struct Push {
		uint32_t local_size[3];
		uint32_t args_index;
		uint32_t groups_index;
		uint32_t limit_index;
		uint32_t shared_groups;
		uint32_t padding;
		uint32_t max_groups[3];
		uint32_t clamp_slot;
		uint32_t max_total_groups;
	};

	template <typename Recorder>
	void Record(const Recorder& vk_buffer, const vk::DescriptorBufferInfo (&infos)[3], Push push,
	            uint64_t shader_hash) {
		auto slot = clamps->Acquire();
		if (slot == IndirectThreadClamps::Slots) {
			clamps = std::make_shared<IndirectThreadClamps>(graphics, scheduler);
			slot = clamps->Acquire();
		}
		push.clamp_slot = static_cast<uint32_t>(slot * clamps->stride / sizeof(uint32_t));
		const vk::DescriptorBufferInfo all[] {infos[0], infos[1], infos[2],
		                                      {clamps->buffer.Handle(), 0, clamps->buffer.Size()}};
		std::array<vk::WriteDescriptorSet, 4> writes {};
		for (uint32_t index = 0; index < writes.size(); ++index) {
			writes[index].dstBinding      = index;
			writes[index].descriptorCount = 1;
			writes[index].descriptorType  = vk::DescriptorType::eStorageBuffer;
			writes[index].pBufferInfo     = &all[index];
		}
		std::copy(max_groups.begin(), max_groups.end(), std::begin(push.max_groups));
		vk::MemoryBarrier before {};
		before.srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite |
		                       vk::AccessFlagBits::eHostWrite;
		before.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
		vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands | vk::PipelineStageFlagBits::eHost,
		                          vk::PipelineStageFlagBits::eComputeShader, {}, 1, &before, 0, nullptr,
		                          0, nullptr);
		vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
		vk_buffer.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, pipeline_layout, 0, writes);
		vk_buffer.pushConstants(pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
		vk_buffer.dispatch(1, 1, 1);
		vk::MemoryBarrier after {};
		after.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
		after.dstAccessMask = vk::AccessFlagBits::eIndirectCommandRead | vk::AccessFlagBits::eShaderRead |
		                      vk::AccessFlagBits::eUniformRead | vk::AccessFlagBits::eHostRead;
		vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
		                          vk::PipelineStageFlagBits::eDrawIndirect |
		                              vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eHost,
		                          {}, 1, &after, 0, nullptr, 0, nullptr);
		scheduler.DeferHostOperation([clamps = clamps, slot, shader_hash] { clamps->Finish(slot, shader_hash); });
	}

	GraphicContext&                       graphics;
	CommandScheduler&                     scheduler;
	vk::DescriptorSetLayout               descriptor_layout = nullptr;
	vk::PipelineLayout                    pipeline_layout   = nullptr;
	vk::Pipeline                          pipeline          = nullptr;
	std::array<uint32_t, 3>               max_groups {};
	std::shared_ptr<IndirectThreadClamps> clamps;
};

static IndirectThreadPass& ThreadPass(
    std::unique_ptr<IndirectThreadPass, void (*)(IndirectThreadPass*)>& pass, RenderContext& context) {
	if (!pass) {
		pass = {new IndirectThreadPass(context.GetGraphics(), context.GetCommandScheduler()),
		        [](IndirectThreadPass* pass) { delete pass; }};
	}
	return *pass;
}

void RenderExecutor::DispatchIndirectThreads(CommandBuffer& buffer, uint64_t args_addr,
                                             uint32_t mode, bool async_compute) {
	EXIT_IF(args_addr == 0 || (args_addr & 3u) != 0 ||
	        (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) == 0);
	m_context.GetCommandScheduler().PopPendingOperations();
	Common::LockGuard lock(m_context.GetMutex());
	const auto& cs_regs = buffer.GetShaders().GetCs();
	if (cs_regs.cs_regs.data_addr == 0) {
		Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch, Common::SkipLog::Cause::MissingComputeProgram, 0);
		return;
	}
	ShaderComputeInputInfo input_info {};
	m_context.GetImageHeap().BeginDraw();
	const ShaderModule*    compute_module = nullptr;
	Common::SkipLog::Request(0);
	if (!TakeResolvedDispatch(input_info, compute_module)) {
		input_info.async_compute              = async_compute;
		input_info.dispatch_thread_dimensions = true;
		input_info.dispatch_indirect_threads  = true;
		compute_module = ResolveComputeHere(cs_regs, input_info);
	}
	if (compute_module == nullptr) {
		Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch);
		return;
	}
	const auto& program = input_info.stage.module->info;
	if (input_info.stage.resources->specialization_reads.empty()) {
		(void)TryConsumeComputeMetaClear(input_info, buffer);
	}
	buffer.EndRendering();
	Common::SkipLog::Request(0);
	auto* compiled = m_context.GetPipelineCache().GetComputePipeline(input_info);
	if (!compiled) {
		// Workstream B v2: see DispatchDirect site (producer registration).
		m_context.GetPipelineCache().NoteProducerSkipped(
		    ProducerRangesOfStage(input_info.stage), program.shader_hash,
		    input_info.stage.module->id);
		Common::SkipLog::LostAfterLookup(Common::SkipLog::Kind::Dispatch, input_info.stage.module->info.shader_hash);
		return;
	}
	auto& pipeline = *compiled;
	if (!RuntimeTablesFit(input_info.stage)) {
		Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch);
		return;
	}
	auto& bindings = ComputeBindings(input_info.stage);
	PrepareBindings(input_info.stage, bindings);
	PreparedBindings* descriptor_stage = &bindings;
	FindBuffers(std::span {&descriptor_stage, 1u});
	// Workstream B taint propagation: execution on skipped-producer
	// inputs taints this dispatch's outputs for dependent consumers.
	if (m_context.GetPipelineCache().SkippedProducerIntersects(ConsumerRangesOf(input_info.stage, *descriptor_stage))) {
		m_context.GetPipelineCache().NoteProducerSkipped(
		    ConsumerRangesOf(input_info.stage, *descriptor_stage), program.shader_hash, input_info.stage.module->id);
	}
	NoteWatchWriterCandidate(m_context.GetBufferCache(), *descriptor_stage, program.shader_hash, m_context.GetCommandScheduler().CurrentTick());
		MaybeRegisterBufferWatch(m_context.GetBufferCache(), *descriptor_stage, program.shader_hash,
		                                          m_context.GetCommandScheduler().CurrentTick());
	const bool self_sized_writes = PrepareSelfSizedBuffers(m_context, input_info.stage);
	if (!program.info.uses_dma &&
	    program.bindings.descriptor_counts[static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::FaultBuffer)] != 0) {
		m_context.PrepareHackMarks();
	}
	if (program.info.uses_dma) {
		m_context.CacheDmaBases(input_info.stage);
		const ShaderStageRuntime* const dma_stage = &input_info.stage;
		m_context.PrepareShaderBda(std::span {&dma_stage, 1}, MayWriteThroughDeviceAddresses(program));
	}
	PrepareRayQuery(m_context, input_info.stage, bindings);
	if (program.info.uses_image_heap) {
		m_context.GetImageHeap().Rebind(*this);
	}
	RebindImages(bindings);
	(void)PrepareIndirectWriteTargets(m_context, bindings);
	constexpr uint64_t ArgsSize = 3 * sizeof(uint32_t);
	const auto shared_groups = BindIndirectSharedMemory(m_context, input_info, bindings);
	const auto [args_buffer, args_offset] =
	    m_context.GetBufferCache().ObtainRange(args_addr, ArgsSize, false);
	EXIT_IF(args_buffer == nullptr || (args_offset & 3u) != 0);
	const std::array<uint32_t, 8> scratch_init {};
	constexpr uint32_t            LimitIndex = 4;
	const auto [scratch_buffer, scratch_offset] =
	    m_context.GetBufferCache().StreamUpload(scratch_init.data(), sizeof(scratch_init), 256);
	EXIT_IF(scratch_buffer == nullptr);
	if (const auto dword = program.bindings.dispatch_thread_dword; dword != ShaderRecompiler::IR::PushData::NoStart) {
		ShaderRecompiler::IR::WriteDispatchExtentAddress(
		    &bindings.shader_data[dword],
		    scratch_buffer->BufferDeviceAddress() + scratch_offset + LimitIndex * sizeof(uint32_t));
	}
	RebindBuffers(bindings);
	m_context.GetOcclusionQueries().WriteForReaders();
	PrepareNativeRayTracing(m_context, buffer.Handle(), cs_regs, bindings);

	auto&      pass      = ThreadPass(m_indirect_thread_pass, m_context);
	const auto vk_buffer = buffer.Handle();
	const auto alignment = m_context.GetGraphics().StorageMinAlignment();
	const auto args_base = Common::AlignDown(args_offset, alignment);
	const vk::DescriptorBufferInfo infos[] {
	    {args_buffer->Handle(), args_base, args_offset - args_base + ArgsSize},
	    {scratch_buffer->Handle(), scratch_offset, sizeof(scratch_init)},
	    {scratch_buffer->Handle(), scratch_offset, sizeof(scratch_init)},
	};
	IndirectThreadPass::Push push {};
	push.local_size[0]  = std::max(cs_regs.cs_regs.num_thread_x, 1u);
	push.local_size[1]  = std::max(cs_regs.cs_regs.num_thread_y, 1u);
	push.local_size[2]  = std::max(cs_regs.cs_regs.num_thread_z, 1u);
	push.args_index       = static_cast<uint32_t>((args_offset - args_base) / sizeof(uint32_t));
	push.groups_index     = 0;
	push.limit_index      = LimitIndex;
	push.shared_groups    = shared_groups;
	push.max_total_groups = static_cast<uint32_t>(
	    std::min<uint64_t>(SafeWorkGroups(m_context.GetGraphics()).total, UINT32_MAX));
	pass.Record(vk_buffer, infos, push, program.shader_hash);

	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
	               std::span {&descriptor_stage, 1u});
#if defined(ANYPS5_KYTY)
	m_context.GetCommandScheduler().GetMasterSemaphore().NoteWork(m_context.GetCommandScheduler().CurrentTick(),
	                                                              program.shader_hash);
#endif
	const bool has_storage_writes = bindings.shared_memory.buffer != nullptr ||
	    HasShaderBufferWrites(input_info.stage) || self_sized_writes ||
	    std::any_of(program.info.images.begin(), program.info.images.end(), [](const auto& image) {
		    return image.written && image.resource_class ==
		                                ShaderRecompiler::IR::ImageResourceClass::Storage;
	    });
	if (has_storage_writes) {
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	}
	if (GpuBreadcrumbs::PerOperation()) GpuBreadcrumbs::NoteProgram(*input_info.stage.module);
	pipeline.last_use = PipelineCache::UseClock();
	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	m_context.NoteFirstGuestCommand(true);
	{
		const auto op_ts_pair = OpTimestamps::Alloc(m_context.GetGraphics(), "dispatch-indirect-threads",
		                                          program.shader_hash,
		                                          m_context.GetCommandScheduler().CurrentTick(),
		                                          input_info.workgroup_counts[0], input_info.workgroup_counts[1],
		                                          input_info.workgroup_counts[2]);
		OpTimestamps::Stamp(CommandRecorder {vk_buffer}, op_ts_pair, false);
		// Class R gate (same policy as DispatchIndirect): the pass clamps the
		// grid, but the shader loops over buffer data the producer may not
		// have written (op-ts capture: fb3ca6c727da6121 wedged here). Skip
		// when a registered producer is still missing; deferral = guest
		// re-issues next tick. The already-recorded clamp pass above only
		// writes scratch, and the ShaderAccessBarrier/ResetBindings below
		// still run, so guest-visible state stays consistent.
		// v2: the 64-flip suspect window is removed -- the registry's
		// cross-frame retention (producer-hash/module keyed, 64-flip safety
		// cap) now subsumes its horizon for registered compute producers,
		// BDA ranges included via ConsumerRangesOf. Residual gap: producers
		// skipped outside the three compute registration sites.
		const bool dep_blocked_threads = m_context.GetPipelineCache().SkippedProducerIntersects(
		    ConsumerRangesOf(input_info.stage, *descriptor_stage));
		if (dep_blocked_threads) {
			LOGF("GPU: skipped indirect-threads dispatch shader 0x%016llx (dependency-blocked: "
			     "producer skipped, stale/unwritten producer data?)\n",
			     static_cast<unsigned long long>(program.shader_hash));
			Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch, Common::SkipLog::Cause::NoPipeline,
			                      program.shader_hash);
		} else {
			// L3-C2 VIS-HOOK: native visibility compaction (visibility.{h,cpp})
			// for guest fb3ca6c727da6121, integrated in DispatchIndirectThreads
			// behind envs (both default OFF, shadow never suppresses guest):
			//   KYTY_VISIBILITY_SHADOW=1: every 64th fb3c dispatch additionally
			//     records the native op into a scratch arena (host-repacked
			//     candidates + mask uploaded via StreamUpload; output/header
			//     in a dedicated Download arena) AFTER the guest
			//     dispatchIndirect, and a deferred op byte-compares the native
			//     output records + merged AABB against the guest S output span
			//     (S+16, live records) and A+152 merged span.
			//   KYTY_VISIBILITY_REPLACE=1: non-sampled dispatches record the
			//     native op into the REAL buffers (output records at S+16,
			//     merged at A+152) and suppress the guest dispatch
			//     (NoteNativeDispatch, no NotePm4Dispatch; op-ts/breadcrumb
			//     bookkeeping below still runs) ONLY when all module proof
			//     gates pass (host-downloaded slot scan: count terminator,
			//     sentinel live mask, live-NaN screen, capacities/alignment/
			//     disjointness via ValidateVisibilityDesc, subgroup 64), the
			//     ENC2 builder RA matches (kVisBuilderRa below, via
			//     ComputeDispatchTrace when KYTY_COMPUTE_DISPATCH_ORIGINS=1;
			//     RA 0/unknown falls back), AND shadow evidence has
			//     accumulated >=64 deferred compares with zero mismatches.
			// Ordering (load-bearing): the host snapshot (SRT + S downloads)
			// must precede the guest dispatchIndirect record, because
			// DownloadMemorySync appends its copy at the current record point
			// and waits the tick -- a post-guest download would read the
			// post-compaction S, not the staged candidates (same pattern as
			// the prefix-scan probe). The shadow native record itself is
			// still recorded after the guest dispatch in stream order.
			// Offset hypothesis (VISIBILITY.md, to verify from ident logs):
			// SRT+56=C ticket, +72=S staging, +88=D, +96=E (later SRT dumps
			// showed +88=0/+96=float on one variant -- D/E are logged as
			// actuals only, unused here); S slots are 48B with the sentinel
			// word at +0 (live iff word0 != 30 && != -1), the 24B record at
			// +16, and an empty (sentinel + +/-inf identity) terminator slot
			// proving the candidate count. Any failed proof buckets below
			// and falls back to the guest dispatch unchanged.
			bool vis_replaced = false;
			struct VisShadowPlan {
				bool                        active = false;
				uint32_t                    count    = 0;
				uint32_t                    live     = 0;
				uint64_t                    s_guest  = 0;
				uint64_t                    srt_guest = 0;
				uint64_t                    arena_span = 0;
				uint64_t                    header_off = 0;
				NativeBackend::VisibilityDesc desc {};
				vk::DescriptorSet           set = nullptr;
			};
			VisShadowPlan vis_plan {};
			enum VisBucket : uint32_t {
				VisRaUnknown = 0,
				VisRaMismatch,
				VisShadowEvidence,
				VisSubgroup,
				VisGeometry,
				VisPipeline,
				VisSrtIdent,
				VisSrtQ72,
				VisSSegment,
				VisSReadback,
				VisCount,
				VisLiveNaN,
				VisDescReject,
				VisArena,
				VisBucketCount,
			};
			static const char* const vis_bucket_names[VisBucketCount] {
			    "ra-unknown", "ra-mismatch", "shadow-evidence", "invalid-subgroup", "dispatch-geometry",
			    "pipeline",   "srt-unidentified", "srt-q72-implausible", "s-segment", "s-readback",
			    "unproven-count", "live-nan", "desc-reject", "arena-span",
			};
			static std::atomic<uint64_t>        vis_buckets[VisBucketCount] {};
			static std::atomic<uint64_t>        vis_reject_buckets[17] {};
			static std::atomic<uint64_t>        vis_seen {0};
			static std::atomic<uint64_t>        vis_shadow_compared {0};
			static std::atomic<uint64_t>        vis_shadow_mismatched {0};
			static std::atomic<uint64_t>        vis_replaced_ops {0};
			static std::atomic<uint64_t>        vis_ident_logged {0};
			static NativeBackend::VisibilityPipeline vis_pipeline {};
			static NativeBackend::VulkanDispatch     vis_dispatch {};
			static vk::DescriptorPool                vis_pool = nullptr;
			static bool                                vis_tried = false;
			static bool                                vis_failed = false;
			static Buffer*                             vis_arena = nullptr;
			// ENC2 fb3c builder RA (private; shadow does not require it).
			constexpr uint64_t                                  kVisBuilderRa = 0x9357eb9ull;
			constexpr uint64_t                                  kVisEvidenceMin = 64;
			auto&                                               vis_cache       = m_context.GetBufferCache();
			auto&                                               vis_graphics    = m_context.GetGraphics();
			auto&                                               vis_scheduler   = m_context.GetCommandScheduler();
			const auto vis_note_fallback =
			    [&](uint32_t bucket, const char* what,
			        NativeBackend::VisibilityReject reject = NativeBackend::VisibilityReject::None) -> uint64_t {
				const uint32_t b = bucket < static_cast<uint32_t>(VisBucketCount)
				                       ? bucket
				                       : static_cast<uint32_t>(VisBucketCount) - 1;
				const uint64_t n = vis_buckets[b].fetch_add(1, std::memory_order_relaxed) + 1;
				if (reject != NativeBackend::VisibilityReject::None &&
				    static_cast<uint32_t>(reject) < 17) {
					vis_reject_buckets[static_cast<uint32_t>(reject)].fetch_add(1, std::memory_order_relaxed);
				}
				if (n <= 8) {
					LOGF("[visibility] fallback bucket=%s reject=%s (%s) tick=%llu n=%llu\n",
					     vis_bucket_names[b], NativeBackend::VisibilityRejectName(reject), what,
					     static_cast<unsigned long long>(vis_scheduler.CurrentTick()),
					     static_cast<unsigned long long>(n));
				}
				return n;
			};
			const auto vis_record_native = [&](const NativeBackend::VisibilityDesc& vis_desc,
			                                   vk::DescriptorSet vis_set) {
				const auto dispatch_copy  = vis_dispatch;
				const auto pipeline_copy  = vis_pipeline;
				vk_buffer.RecordRaw([dispatch_copy, pipeline_copy, vis_set, vis_desc](vk::CommandBuffer cmd) {
					(void)NativeBackend::RecordVisibilityCompact(static_cast<VkCommandBuffer>(cmd), dispatch_copy,
					                                             pipeline_copy, static_cast<VkDescriptorSet>(vis_set),
					                                             vis_desc, nullptr);
				});
			};
			static const bool vis_shadow_enabled = [] {
				const char* setting = std::getenv("KYTY_VISIBILITY_SHADOW");
				return setting != nullptr && std::string_view(setting) == "1";
			}();
			static const bool vis_replace_enabled = [] {
				const char* setting = std::getenv("KYTY_VISIBILITY_REPLACE");
				return setting != nullptr && std::string_view(setting) == "1";
			}();
			if (program.shader_hash == NativeBackend::kVisibilityGuestShaderHash &&
			    (vis_shadow_enabled || vis_replace_enabled)) {
				const uint64_t vis_index = vis_seen.fetch_add(1, std::memory_order_relaxed);
				if (vis_index % 1000 == 999) {
					uint64_t fallback_total = 0;
					for (uint32_t b = 0; b < static_cast<uint32_t>(VisBucketCount); ++b) {
						fallback_total += vis_buckets[b].load(std::memory_order_relaxed);
					}
					LOGF("[visibility] summary seen=%llu shadow_compared=%llu shadow_mismatched=%llu "
					     "replaced=%llu fallbacks=%llu tick=%llu\n",
					     static_cast<unsigned long long>(vis_index + 1),
					     static_cast<unsigned long long>(vis_shadow_compared.load(std::memory_order_relaxed)),
					     static_cast<unsigned long long>(vis_shadow_mismatched.load(std::memory_order_relaxed)),
					     static_cast<unsigned long long>(vis_replaced_ops.load(std::memory_order_relaxed)),
					     static_cast<unsigned long long>(fallback_total),
					     static_cast<unsigned long long>(vis_scheduler.CurrentTick()));
				}
				// Sampled dispatches stay shadow+guest even in replace mode
				// (live oracle + evidence accumulation); when only replace
				// is enabled they still sample so evidence can accumulate.
				const bool sampled_shadow    = (vis_index % 64 == 0);
				const bool replace_candidate = vis_replace_enabled && !sampled_shadow;
				if (sampled_shadow || replace_candidate) {
					const auto vis_once = [&] {
						const auto vis_ensure_pipeline = [&]() -> bool {
							if (!vis_tried) {
								vis_tried = true;
								const VkDevice device = static_cast<VkDevice>(vis_graphics.device);
								vis_dispatch            = NativeBackend::LoadVulkanDispatch(
								    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr, device);
								const auto created = NativeBackend::CreateVisibilityPipeline(
								    device, vis_dispatch, NativeBackend::kVisibilityRequiredSubgroupSize);
								if (!created) {
									vis_failed = true;
									LOGF("[visibility] pipeline creation failed: %s\n", created.message.c_str());
								} else {
									vis_pipeline = created.value;
									vk::DescriptorPoolSize pool_size {vk::DescriptorType::eStorageBuffer, 8192};
									vk::DescriptorPoolCreateInfo pool_info {};
									pool_info.flags            = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet;
									pool_info.maxSets          = 4096;
									pool_info.poolSizeCount    = 1;
									pool_info.pPoolSizes       = &pool_size;
									if (vis_graphics.device.createDescriptorPool(&pool_info, nullptr, &vis_pool) !=
									    vk::Result::eSuccess) {
										vis_failed = true;
										LOGF("[visibility] descriptor pool creation failed\n");
									}
								}
							}
							return !vis_failed && vis_pipeline.valid() && vis_pool != nullptr &&
							       vis_dispatch.cmd_bind_pipeline != nullptr &&
							       vis_dispatch.cmd_bind_descriptor_sets != nullptr &&
							       vis_dispatch.cmd_push_constants != nullptr &&
							       vis_dispatch.cmd_dispatch != nullptr &&
							       vis_dispatch.cmd_pipeline_barrier != nullptr;
						};
						struct VisSeg {
							bool        ok          = false;
							vk::Buffer  buffer      = nullptr;
							uint64_t    host_offset = 0;
							uint64_t    remaining   = 0;
						};
						const auto vis_find_segment = [&](uint64_t guest, uint64_t need) {
							VisSeg seg;
							for (uint32_t i = 0; i < descriptor_stage->buffer_sources.size(); ++i) {
								if (i >= descriptor_stage->buffers.size() ||
								    descriptor_stage->buffers[i].buffer == nullptr) {
									continue;
								}
								const auto& src = descriptor_stage->buffer_sources[i];
								if (guest >= src.address && guest - src.address <= src.size &&
								    need <= src.size - (guest - src.address)) {
									seg.ok          = true;
									seg.buffer      = descriptor_stage->buffers[i].buffer;
									seg.host_offset = descriptor_stage->buffers[i].offset + (guest - src.address);
									seg.remaining   = src.size - (guest - src.address);
									return seg;
								}
							}
							return seg;
						};
						const auto vis_get_qword = [](const std::vector<uint8_t>& buf, size_t off) -> uint64_t {
							uint64_t value = 0;
							if (off + sizeof(uint64_t) <= buf.size()) {
								std::memcpy(&value, buf.data() + off, sizeof(value));
							}
							return value;
						};
						const auto vis_plausible_ptr = [](uint64_t value) {
							return value != 0 && (value & 3u) == 0 && value >= UINT64_C(0x10000000) &&
							       value < UINT64_C(0x20000000000) && GuestRange {value, 48}.Valid() &&
							       LibKernel::Memory::IsFullyMapped(value, 48);
						};
						const auto vis_alloc_set =
						    [&](const std::array<vk::DescriptorBufferInfo, 4>& infos) -> vk::DescriptorSet {
							if (vis_pool == nullptr) return nullptr;
							vk::DescriptorSetLayout layout {vis_pipeline.set_layout};
							vk::DescriptorSetAllocateInfo alloc_info {};
							alloc_info.descriptorPool      = vis_pool;
							alloc_info.descriptorSetCount  = 1;
							alloc_info.pSetLayouts         = &layout;
							vk::DescriptorSet set = nullptr;
							if (vis_graphics.device.allocateDescriptorSets(&alloc_info, &set) !=
							    vk::Result::eSuccess) {
								return nullptr;
							}
							std::array<vk::WriteDescriptorSet, 4> writes {};
							for (uint32_t i = 0; i < 4; ++i) {
								writes[i].dstSet          = set;
								writes[i].dstBinding      = i;
								writes[i].descriptorCount = 1;
								writes[i].descriptorType  = vk::DescriptorType::eStorageBuffer;
								writes[i].pBufferInfo     = &infos[i];
							}
							vis_graphics.device.updateDescriptorSets(4, writes.data(), 0, nullptr);
							return set;
						};
						// ENC2 RA conjunction (replacement only; shadow needs none).
						uint64_t vis_ra = 0;
						if (replace_candidate) {
							vis_ra = ComputeDispatchTrace::current.caller_return;
							if (vis_ra == 0) {
								const uint64_t n =
								    vis_note_fallback(VisRaUnknown, "origins-off-or-no-match");
								if (n <= 8) {
									LOGF("[visibility-replace] ra-gate unknown (0) tick=%llu n=%llu "
									     "origins=%d\n",
									     static_cast<unsigned long long>(vis_scheduler.CurrentTick()),
									     static_cast<unsigned long long>(n),
									     ComputeDispatchTrace::Enabled() ? 1 : 0);
								}
								return;
							}
							if (vis_ra != kVisBuilderRa) {
								const uint64_t n = vis_note_fallback(VisRaMismatch, "ra-gate");
								if (n <= 8) {
									LOGF("[visibility-replace] ra-gate miss builder_ra=0x%016" PRIx64
									     " want=0x%" PRIx64 " tick=%llu n=%llu\n",
									     vis_ra, kVisBuilderRa,
									     static_cast<unsigned long long>(vis_scheduler.CurrentTick()),
									     static_cast<unsigned long long>(n));
								}
								return;
							}
							if (vis_shadow_compared.load(std::memory_order_relaxed) < kVisEvidenceMin ||
							    vis_shadow_mismatched.load(std::memory_order_relaxed) != 0) {
								vis_note_fallback(VisShadowEvidence, "shadow-evidence-gate");
								return;
							}
						}
						{
							const uint64_t local_invocations =
							    uint64_t {std::max(cs_regs.cs_regs.num_thread_x, 1u)} *
							    uint64_t {std::max(cs_regs.cs_regs.num_thread_y, 1u)} *
							    uint64_t {std::max(cs_regs.cs_regs.num_thread_z, 1u)};
							if (local_invocations != NativeBackend::kVisibilityWorkgroupSize) {
								vis_note_fallback(VisGeometry, "dispatch-geometry");
								return;
							}
						}
						if (input_info.host_subgroup_size !=
						    NativeBackend::kVisibilityRequiredSubgroupSize) {
							vis_note_fallback(VisSubgroup, "host-subgroup-size");
							return;
						}
						if (!vis_ensure_pipeline()) {
							vis_note_fallback(VisPipeline, "pipeline-or-pool");
							return;
						}
						// SRT A identification: s4/s5 user-data pair (masked-48
						// and raw forms, resources first then cs sgprs), else a
						// scored scan of bound sources by q72 plausibility.
						uint64_t       srt_guest = 0;
						VisSeg         srt_seg {};
						const uint64_t kMask48 = UINT64_C(0x0000ffffffffffff);
						{
							std::array<uint64_t, 4> candidates {};
							uint32_t                candidate_count = 0;
							const auto add_candidate = [&](uint64_t value) {
								if (value != 0 && (value & 3u) == 0 && candidate_count < 4) {
									candidates[candidate_count++] = value;
								}
							};
							const auto& user_data = input_info.stage.resources->user_data;
							const auto  user_word = [&](uint32_t reg, uint32_t& out) -> bool {
								if (reg < program.user_data_base) return false;
								const uint64_t index = uint64_t {reg} - program.user_data_base;
								if (index >= user_data.size()) return false;
								out = user_data[static_cast<size_t>(index)];
								return true;
							};
							uint32_t s4_lo = 0, s4_hi = 0;
							if (user_word(4, s4_lo) && user_word(5, s4_hi)) {
								add_candidate(uint64_t {s4_lo} | (uint64_t {s4_hi & 0xffffu} << 32u));
								add_candidate(uint64_t {s4_lo} | (uint64_t {s4_hi} << 32u));
							}
							add_candidate(uint64_t {cs_regs.cs_user_sgpr.value[4]} |
							              (uint64_t {cs_regs.cs_user_sgpr.value[5] & 0xffffu} << 32u));
							add_candidate(uint64_t {cs_regs.cs_user_sgpr.value[4]} |
							              (uint64_t {cs_regs.cs_user_sgpr.value[5]} << 32u));
							for (uint32_t i = 0; i < candidate_count && srt_guest == 0; ++i) {
								const VisSeg seg = vis_find_segment(candidates[i], 136);
								if (!seg.ok) continue;
								// Accept only if +72 (masked-48) is a plausible
								// pointer: s4/s5 pairs can also name non-visibility
								// structs (PSR_BVLH header buffer seen in 6774).
								(void)vis_cache.DownloadMemorySync(candidates[i], 136);
								uint64_t q72v = 0;
								if (!LibKernel::Memory::TryReadBacking(candidates[i] + 72, &q72v, sizeof(q72v)) ||
								    !vis_plausible_ptr(q72v & kMask48)) {
									continue;
								}
								srt_guest = candidates[i];
								srt_seg   = seg;
							}
							if (srt_guest == 0) {
								int32_t best_index = -1;
								int     best_score = 0;
								for (uint32_t i = 0; i < descriptor_stage->buffer_sources.size(); ++i) {
									const auto& src = descriptor_stage->buffer_sources[i];
									if (src.size < 136 || src.address == 0) continue;
									const uint64_t bytes = std::min<uint64_t>(src.size, 256);
									(void)vis_cache.DownloadMemorySync(src.address, bytes);
									std::vector<uint8_t> head(static_cast<size_t>(bytes));
									if (!LibKernel::Memory::TryReadBacking(src.address, head.data(), bytes)) {
										continue;
									}
									int score = 0;
									if (vis_plausible_ptr(vis_get_qword(head, 72) & kMask48)) score += 2;
									if (vis_plausible_ptr(vis_get_qword(head, 56) & kMask48)) score += 1;
									if (score > best_score) {
										best_score = score;
										best_index = static_cast<int32_t>(i);
									}
								}
								if (best_index >= 0 && best_score >= 2) {
									srt_guest = descriptor_stage->buffer_sources[static_cast<size_t>(best_index)]
									                .address;
									srt_seg = vis_find_segment(srt_guest, 136);
								}
							}
						}
						if (srt_guest == 0 || !srt_seg.ok) {
							vis_note_fallback(VisSrtIdent, "srt-identification");
							return;
						}
						const uint64_t srt_bytes = std::min<uint64_t>(srt_seg.remaining, 256);
						if (srt_bytes < 136) {
							vis_note_fallback(VisSrtIdent, "srt-too-small");
							return;
						}
						(void)vis_cache.DownloadMemorySync(srt_guest, srt_bytes);
						std::vector<uint8_t> srt_head(static_cast<size_t>(srt_bytes));
						if (!LibKernel::Memory::TryReadBacking(srt_guest, srt_head.data(), srt_bytes)) {
							vis_note_fallback(VisSrtIdent, "srt-readback");
							return;
						}
						const uint64_t q56_raw = vis_get_qword(srt_head, 56);
						const uint64_t q72_raw = vis_get_qword(srt_head, 72);
						const uint64_t q88_raw = vis_get_qword(srt_head, 88);
						const uint64_t q96_raw = vis_get_qword(srt_head, 96);
						const uint64_t q72_masked = q72_raw & kMask48;
						{
							uint32_t w128 = 0;
							if (srt_bytes >= 132) std::memcpy(&w128, srt_head.data() + 128, sizeof(w128));
							if (vis_ident_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
								LOGF("[visibility] ident srt=0x%016" PRIx64 " remain=%llu q56=0x%016" PRIx64
								     "/0x%016" PRIx64 " q72=0x%016" PRIx64 "/0x%016" PRIx64
								     " q88=0x%016" PRIx64 "/0x%016" PRIx64 " q96=0x%016" PRIx64
								     "/0x%016" PRIx64 " w128=0x%08" PRIx32 " alt_d88zero=%d tick=%llu\n",
								     srt_guest, static_cast<unsigned long long>(srt_seg.remaining), q56_raw,
								     q56_raw & kMask48, q72_raw, q72_masked, q88_raw, q88_raw & kMask48, q96_raw,
								     q96_raw & kMask48, w128, (q88_raw & kMask48) == 0 ? 1 : 0,
								     static_cast<unsigned long long>(vis_scheduler.CurrentTick()));
							}
						}
						// S via SRT+72 (masked-48 preferred, raw second; both
						// fallbacks segment-checked). q88/q96 logged only.
						uint64_t s_guest = 0;
						VisSeg   s_seg {};
						for (const uint64_t candidate : {q72_masked, q72_raw}) {
							if (candidate == 0 || (candidate & 3u) != 0) continue;
							const VisSeg seg = vis_find_segment(candidate, 48);
							if (seg.ok || vis_plausible_ptr(candidate)) {
								s_guest = candidate;
								s_seg   = seg;
								break;
							}
						}
						if (s_guest == 0) {
							vis_note_fallback(VisSrtQ72, "srt-q72-implausible-or-unmapped");
							return;
						}
						if (!s_seg.ok) {
							const auto [s_buffer, s_offset] = vis_cache.ObtainRange(s_guest, 48, false);
							if (s_buffer != nullptr && s_buffer->Handle() != nullptr &&
							    s_buffer->Capacity(s_offset) >= 48) {
								s_seg.ok          = true;
								s_seg.buffer      = s_buffer->Handle();
								s_seg.host_offset = s_offset;
								s_seg.remaining   = s_buffer->Capacity(s_offset);
							}
						}
						if (!s_seg.ok) {
							vis_note_fallback(VisSSegment, "s-segment");
							return;
						}
						// Staged-candidate snapshot (download-first, pre-guest
						// in stream order) + 48B slot scan derivation.
						const uint64_t probe_bytes = std::min<uint64_t>(s_seg.remaining, uint64_t {64} << 10u);
						if (probe_bytes < 48 || !GuestRange {s_guest, probe_bytes}.Valid() ||
						    !LibKernel::Memory::IsFullyMapped(s_guest, probe_bytes)) {
							vis_note_fallback(VisSReadback, "s-range");
							return;
						}
						(void)vis_cache.DownloadMemorySync(s_guest, probe_bytes);
						std::vector<uint32_t> s_words(static_cast<size_t>(probe_bytes / sizeof(uint32_t)));
						if (!LibKernel::Memory::TryReadBacking(s_guest, s_words.data(),
						                                       s_words.size() * sizeof(uint32_t))) {
							vis_note_fallback(VisSReadback, "s-readback");
							return;
						}
						{
							static std::atomic<uint32_t> s_dump_logged {0};
							if (s_dump_logged.fetch_add(1, std::memory_order_relaxed) < 4 && s_words.size() >= 48) {
								LOGF("[visibility] s-dump s=0x%016" PRIx64 " words=%08x %08x %08x %08x %08x %08x "
								     "%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x "
								     "%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x "
								     "%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
								     s_guest, s_words[0], s_words[1], s_words[2], s_words[3], s_words[4], s_words[5],
								     s_words[6], s_words[7], s_words[8], s_words[9], s_words[10], s_words[11],
								     s_words[12], s_words[13], s_words[14], s_words[15], s_words[16], s_words[17],
								     s_words[18], s_words[19], s_words[20], s_words[21], s_words[22], s_words[23],
								     s_words[24], s_words[25], s_words[26], s_words[27], s_words[28], s_words[29],
								     s_words[30], s_words[31], s_words[32], s_words[33], s_words[34], s_words[35],
								     s_words[36], s_words[37], s_words[38], s_words[39], s_words[40], s_words[41],
								     s_words[42], s_words[43], s_words[44], s_words[45], s_words[46], s_words[47]);
							}
						}
						constexpr uint32_t kSlotWords  = 12; // 48B staging slot
						constexpr uint32_t kRecordWord = 4;  // record at slot+16
						std::vector<uint32_t> cand_words;
						std::vector<uint32_t> mask_words;
						uint32_t              count = 0;
						uint32_t              live  = 0;
						bool                  terminated = false;
						bool                  live_nan   = false;
						for (uint32_t slot = 0;; ++slot) {
							const size_t base = static_cast<size_t>(slot) * kSlotWords;
							if (base + kSlotWords > s_words.size()) break;
							const uint32_t  word0    = s_words[base];
							const uint32_t* rec      = &s_words[base + kRecordWord];
							const bool      sentinel = word0 == 30u || word0 == 0xffffffffu;
							const bool      inf_identity =
							    rec[0] == NativeBackend::kVisibilityPosInfBits &&
							    rec[1] == NativeBackend::kVisibilityPosInfBits &&
							    rec[2] == NativeBackend::kVisibilityPosInfBits &&
							    rec[3] == NativeBackend::kVisibilityNegInfBits &&
							    rec[4] == NativeBackend::kVisibilityNegInfBits &&
							    rec[5] == NativeBackend::kVisibilityNegInfBits;
							if (sentinel && inf_identity) {
								terminated = true;
								break;
							}
							const bool is_live = !sentinel;
							cand_words.insert(cand_words.end(), rec, rec + NativeBackend::kVisibilityRecordWords);
							mask_words.push_back(is_live ? 1u : 0u);
							if (is_live) {
								++live;
								for (uint32_t c = 0; c < NativeBackend::kVisibilityRecordWords; ++c) {
									if (NativeBackend::VisibilityIsNaNBits(rec[c])) live_nan = true;
								}
							}
							++count;
						}
						if (!terminated) {
							vis_note_fallback(VisCount, "no-terminator-in-probe");
							return;
						}
						if (live_nan) {
							vis_note_fallback(VisLiveNaN, "live-record-nan");
							return;
						}
						// Host inputs for the native op: repacked contiguous
						// candidates + mask in a StreamUpload allocation
						// (S slots are 48B-strided; the module reads 24B).
						const uint64_t cand_bytes    = uint64_t {cand_words.size()} * sizeof(uint32_t);
						const uint64_t mask_off      = (cand_bytes + 255u) & ~uint64_t {255};
						const uint64_t stream_total =
						    std::max<uint64_t>(mask_off + uint64_t {mask_words.size()} * sizeof(uint32_t), 4);
						std::vector<uint32_t> packed(static_cast<size_t>(stream_total / sizeof(uint32_t)), 0);
						if (!cand_words.empty()) {
							std::memcpy(packed.data(), cand_words.data(), cand_bytes);
						}
						if (!mask_words.empty()) {
							std::memcpy(packed.data() + mask_off / sizeof(uint32_t), mask_words.data(),
							          uint64_t {mask_words.size()} * sizeof(uint32_t));
						}
						const auto [stream_buffer, stream_off] =
						    vis_cache.StreamUpload(packed.data(), stream_total, 256);
						if (stream_buffer == nullptr || stream_buffer->Handle() == nullptr) {
							vis_note_fallback(VisPipeline, "stream-upload");
							return;
						}
						NativeBackend::VisibilityDesc vis_desc {};
						vis_desc.candidate_buffer           = static_cast<VkBuffer>(stream_buffer->Handle());
						vis_desc.candidate_offset_bytes     = 0;
						vis_desc.candidate_capacity_records = count;
						vis_desc.live_mask_buffer           = static_cast<VkBuffer>(stream_buffer->Handle());
						vis_desc.live_mask_offset_bytes     = mask_off;
						vis_desc.live_mask_capacity_words   = count;
						vis_desc.count                      = count;
						vis_desc.count_source = NativeBackend::VisibilityCountSource::BufferWordHostVerified;
						vis_desc.live_source =
						    NativeBackend::VisibilityLiveSource::GuestLivePredicateProvenEqual;
						vis_desc.live_nan_screened_proven = true;
						vis_desc.subgroup_size            = NativeBackend::kVisibilityRequiredSubgroupSize;
						vis_desc.barrier_before           = true;
						std::array<vk::DescriptorBufferInfo, 4> infos {};
						infos[0] = {stream_buffer->Handle(), stream_off, stream_total};
						infos[1] = {stream_buffer->Handle(), stream_off, stream_total};
						if (sampled_shadow) {
							if (vis_arena == nullptr) {
								vis_arena = new Buffer(vis_graphics, vis_scheduler, MemoryUsage::Download, 0,
								                       AllFlags | vk::BufferUsageFlagBits::eStorageBuffer,
								                       uint64_t {4} << 20u);
								if (vis_arena->Handle() == nullptr) {
									vis_note_fallback(VisArena, "arena-create");
									return;
								}
							}
							const uint64_t out_bytes   = uint64_t {count} * NativeBackend::kVisibilityRecordBytes;
							const uint64_t header_off  = (out_bytes + 255u) & ~uint64_t {255};
							const uint64_t arena_span  = header_off + 64;
							const uint64_t arena_words = vis_arena->Size() / sizeof(uint32_t);
							if (arena_span > vis_arena->Size()) {
								vis_note_fallback(VisArena, "arena-span");
								return;
							}
							vis_desc.output_buffer              = static_cast<VkBuffer>(vis_arena->Handle());
							vis_desc.output_offset_bytes        = 0;
							vis_desc.output_capacity_records    = static_cast<uint32_t>(std::min<uint64_t>(
							    vis_arena->Size() / NativeBackend::kVisibilityRecordBytes, UINT32_MAX));
							vis_desc.header_buffer              = static_cast<VkBuffer>(vis_arena->Handle());
							vis_desc.count_offset_bytes         = header_off;
							vis_desc.merged_offset_bytes        = header_off + 4;
							vis_desc.header_capacity_words      = static_cast<uint32_t>(std::min<uint64_t>(
							    arena_words, UINT32_MAX));
							const NativeBackend::VisibilityReject validation =
							    NativeBackend::ValidateVisibilityDesc(vis_desc);
							if (validation != NativeBackend::VisibilityReject::None) {
								vis_note_fallback(VisDescReject, "shadow-desc", validation);
								return;
							}
							infos[2] = {vis_arena->Handle(), 0, VK_WHOLE_SIZE};
							infos[3] = {vis_arena->Handle(), 0, VK_WHOLE_SIZE};
							vk::DescriptorSet set = vis_alloc_set(infos);
							if (set == nullptr) {
								vis_note_fallback(VisPipeline, "descriptor-set");
								return;
							}
							vis_plan.active     = true;
							vis_plan.count      = count;
							vis_plan.live       = live;
							vis_plan.s_guest    = s_guest;
							vis_plan.srt_guest  = srt_guest;
							vis_plan.arena_span = arena_span;
							vis_plan.header_off = header_off;
							vis_plan.desc       = vis_desc;
							vis_plan.set        = set;
							return;
						}
						// Replacement: native output records at S+16 (guest
						// output location), merged at A+152; count word at
						// A+148 (adjacent word -- unproven guest mapping,
						// flagged risk; see workstream report).
						if (s_seg.remaining < 16 + uint64_t {count} * NativeBackend::kVisibilityRecordBytes ||
						    srt_seg.remaining < 176) {
							vis_note_fallback(VisDescReject, "replace-capacity",
							                  NativeBackend::VisibilityReject::CountExceedsOutputCapacity);
							return;
						}
						vis_desc.output_buffer           = static_cast<VkBuffer>(s_seg.buffer);
						vis_desc.output_offset_bytes     = 16;
						vis_desc.output_capacity_records = static_cast<uint32_t>(std::min<uint64_t>(
						    (s_seg.remaining - 16) / NativeBackend::kVisibilityRecordBytes, UINT32_MAX));
						vis_desc.header_buffer         = static_cast<VkBuffer>(srt_seg.buffer);
						vis_desc.count_offset_bytes    = 148;
						vis_desc.merged_offset_bytes   = 152;
						vis_desc.header_capacity_words = static_cast<uint32_t>(
						    std::min<uint64_t>(srt_seg.remaining / sizeof(uint32_t), UINT32_MAX));
						const NativeBackend::VisibilityReject validation =
						    NativeBackend::ValidateVisibilityDesc(vis_desc);
						if (validation != NativeBackend::VisibilityReject::None) {
							vis_note_fallback(VisDescReject, "replace-desc", validation);
							return;
						}
						infos[2] = {s_seg.buffer, s_seg.host_offset, s_seg.remaining};
						infos[3] = {srt_seg.buffer, srt_seg.host_offset, srt_seg.remaining};
						vk::DescriptorSet set = vis_alloc_set(infos);
						if (set == nullptr) {
							vis_note_fallback(VisPipeline, "descriptor-set");
							return;
						}
						vis_record_native(vis_desc, set);
						{
							const vk::Device        device = vis_graphics.device;
							const vk::DescriptorPool pool  = vis_pool;
							vis_scheduler.DeferHostOperation(
							    [device, pool, set]() mutable {
								    const auto freed = device.freeDescriptorSets(pool, 1, &set);
								    (void)freed;
							    });
						}
						vis_replaced = true;
						const uint64_t n_replaced = vis_replaced_ops.fetch_add(1, std::memory_order_relaxed) + 1;
						if (n_replaced <= 8 || n_replaced % 1000 == 0) {
							LOGF("[visibility-replace] replaced ra=0x%016" PRIx64 " count=%u live=%u tick=%llu "
							     "total=%llu\n",
							     vis_ra, count, live,
							     static_cast<unsigned long long>(vis_scheduler.CurrentTick()),
							     static_cast<unsigned long long>(n_replaced));
						}
					};
					vis_once();
				}
			}
			if (vis_replaced) {
				// Guest suppressed; op-ts/breadcrumb/linked bookkeeping
				// below still runs, via the native counter.
				m_context.GetCommandScheduler().NoteNativeDispatch();
			} else {
				vk_buffer.dispatchIndirect(scratch_buffer->Handle(), scratch_offset);
				m_context.GetCommandScheduler().NotePm4Dispatch();
				if (vis_plan.active) {
					// Shadow: native recorded AFTER the guest dispatch (the
					// arena is disjoint scratch; guest outputs untouched).
					vk_buffer.fillBuffer(vis_arena->Handle(), 0, vis_plan.arena_span, 0xdeadbeefu);
					vis_record_native(vis_plan.desc, vis_plan.set);
					auto* const       cache_ptr   = &vis_cache;
					Buffer* const     arena_ptr   = vis_arena;
					const uint64_t    s_guest     = vis_plan.s_guest;
					const uint64_t    srt_guest   = vis_plan.srt_guest;
					const uint32_t    live        = vis_plan.live;
					const uint32_t    count       = vis_plan.count;
					const uint64_t    header_off  = vis_plan.header_off;
					const uint64_t    arena_span  = vis_plan.arena_span;
					const uint64_t    tick        = vis_scheduler.CurrentTick();
					const vk::Device  device      = vis_graphics.device;
					const vk::DescriptorPool pool = vis_pool;
					vk::DescriptorSet set         = vis_plan.set;
					vis_scheduler.DeferHostOperation(
					    [cache_ptr, arena_ptr, s_guest, srt_guest, live, count, header_off, arena_span, tick,
					     device, pool, set]() mutable {
						    std::vector<uint32_t> guest_combined;
						    std::vector<uint32_t> native_combined;
						    guest_combined.reserve(static_cast<size_t>(live) * 6 + 6);
						    native_combined.reserve(static_cast<size_t>(live) * 6 + 6);
						    bool ok = true;
						    if (live != 0) {
							    const uint64_t bytes = uint64_t {live} * 24;
							    ok = cache_ptr->DownloadMemorySync(s_guest + 16, bytes) && ok;
							    const size_t old = guest_combined.size();
							    guest_combined.resize(old + static_cast<size_t>(live) * 6);
							    ok = LibKernel::Memory::TryReadBacking(s_guest + 16,
							                                           guest_combined.data() + old, bytes) &&
							         ok;
						    }
						    {
							    std::array<uint32_t, 6> merged {};
							    ok = cache_ptr->DownloadMemorySync(srt_guest + 152, 24) && ok;
							    ok = LibKernel::Memory::TryReadBacking(srt_guest + 152, merged.data(), 24) &&
							         ok;
							    guest_combined.insert(guest_combined.end(), merged.begin(), merged.end());
						    }
						    arena_ptr->Invalidate(0, arena_span);
						    const uint8_t* mapped = arena_ptr->Mapped().data();
						    if (live != 0) {
							    native_combined.resize(static_cast<size_t>(live) * 6);
							    std::memcpy(native_combined.data(), mapped,
							              static_cast<size_t>(live) * 6 * sizeof(uint32_t));
						    }
						    {
							    std::array<uint32_t, 6> merged {};
							    std::memcpy(merged.data(), mapped + header_off + 4, sizeof(merged));
							    native_combined.insert(native_combined.end(), merged.begin(), merged.end());
						    }
						    const uint32_t rec_words = live * 6;
						    uint32_t       first     = UINT32_MAX;
						    uint32_t       rec_diff  = 0;
						    uint32_t       merged_diff = 0;
						    for (uint32_t i = 0; i < rec_words + 6; ++i) {
							    if (guest_combined[i] == native_combined[i]) continue;
							    if (first == UINT32_MAX) first = i;
							    if (i < rec_words) {
								    ++rec_diff;
							    } else {
								    ++merged_diff;
							    }
						    }
						    const uint64_t n_compared =
						        vis_shadow_compared.fetch_add(1, std::memory_order_relaxed) + 1;
						    if (first == UINT32_MAX) {
							    if (n_compared <= 8) {
								    LOGF("[visibility-shadow] match count=%u live=%u tick=%llu compared=%llu "
								         "mismatched=%llu ok=%d\n",
								         count, live, static_cast<unsigned long long>(tick),
								         static_cast<unsigned long long>(n_compared),
								         static_cast<unsigned long long>(
								             vis_shadow_mismatched.load(std::memory_order_relaxed)),
								         ok ? 1 : 0);
							    }
						    } else {
							    const uint64_t n_mismatch =
							        vis_shadow_mismatched.fetch_add(1, std::memory_order_relaxed) + 1;
							    const bool   in_records = first < rec_words;
							    const uint32_t region_off = in_records ? first : first - rec_words;
							    if (n_mismatch <= 64 || n_mismatch % 64 == 0) {
								    LOGF("[visibility-shadow] MISMATCH region=%s off=%u rec=%u comp=%u "
								         "count=%u live=%u guest=0x%08x native=0x%08x tick=%llu "
								         "compared=%llu mismatched=%llu ok=%d dwords_records=%u "
								         "dwords_merged=%u\n",
								         in_records ? "records" : "merged", region_off,
								         in_records ? first / 6 : 0, in_records ? first % 6 : region_off, count,
								         live, guest_combined[first], native_combined[first],
								         static_cast<unsigned long long>(tick),
								         static_cast<unsigned long long>(n_compared),
								         static_cast<unsigned long long>(n_mismatch), ok ? 1 : 0, rec_diff,
								         merged_diff);
							    }
						    }
						    if (set != nullptr) {
							    const auto freed = device.freeDescriptorSets(pool, 1, &set);
							    (void)freed;
						    }
					    });
				}
			}
		}
		OpTimestamps::Stamp(CommandRecorder {vk_buffer}, op_ts_pair, true);
	}
	if (GpuBreadcrumbs::Enabled()) {
		GpuBreadcrumbs::Entry entry {};
		entry.kind       = GpuBreadcrumbs::Kind::Dispatch;
		entry.tag        = "ComputeIndirect";
		entry.tick       = m_context.GetCommandScheduler().CurrentTick();
		entry.submission = GpuBreadcrumbs::LastSubmissionId();
		entry.flags      = GpuBreadcrumbs::Flag::ComputePipeline | GpuBreadcrumbs::Flag::Indirect |
		                   GpuBreadcrumbs::Flag::ThreadDimensions;
		entry.flags |= pipeline.uses_push_descriptors ? GpuBreadcrumbs::Flag::PushDescriptors : 0u;
		entry.flags |= program.info.uses_image_heap ? GpuBreadcrumbs::Flag::ImageHeap : 0u;
		entry.shader[0] = program.shader_hash;
		entry.dim[0]    = input_info.workgroup_counts[0];
		entry.dim[1]    = input_info.workgroup_counts[1];
		entry.dim[2]    = input_info.workgroup_counts[2];
		entry.instances = 1u;
		GpuBreadcrumbs::Record(entry);
	}
	NoteLinkedDispatch(*input_info.stage.module, pipeline);
	ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	ResetBindings();
}

void RenderExecutor::RecordIndirectDispatchArgs(CommandBuffer& buffer, uint64_t args_addr, bool cpu_args,
                                                const vk::DispatchIndirectCommand& args, uint32_t shared_groups,
                                                uint64_t shader_hash, vk::Buffer& dispatch_buffer,
                                                uint64_t& dispatch_offset) {
	const auto [args_buffer, args_offset] =
	    m_context.GetBufferCache().ObtainRange(args_addr, sizeof(vk::DispatchIndirectCommand), false);
	EXIT_IF((args_offset & 3u) != 0);
	dispatch_buffer = args_buffer->Handle();
	dispatch_offset = args_offset;
	if (cpu_args) {
		const auto limits = SafeWorkGroups(m_context.GetGraphics());
		if (!DispatchGuard::Fits(args.x, args.y, args.z, limits)) {
			// Refuse the work instead of clamping it. A corrupt count is far more
			// likely than a legitimate dispatch above the policy bound, and running
			// a clamped-but-still-enormous dispatch is what lets one bad word hang
			// the ring for seconds. A zero command is a no-op.
			const vk::DispatchIndirectCommand refused {0, 0, 0};
			const auto [refused_buffer, refused_offset] =
			    m_context.GetBufferCache().StreamUpload(&refused, sizeof(refused), 16);
			dispatch_offset = refused_offset;
			dispatch_buffer = refused_buffer->Handle();
			Common::HackNotice::Report(
			    "refused implausible indirect dispatch group count", "RenderExecutor::DispatchIndirect",
			    shader_hash, 0,
			    fmt::format("requested {}x{}x{}, allowed {}x{}x{} with total {}", args.x, args.y, args.z,
			                limits.axis[0], limits.axis[1], limits.axis[2], limits.total));
		}
		return;
	}
	const std::array<uint32_t, 8> scratch_init {};
	const auto [scratch_buffer, scratch_offset] =
	    m_context.GetBufferCache().StreamUpload(scratch_init.data(), sizeof(scratch_init), 256);
	EXIT_IF(scratch_buffer == nullptr);
	const auto alignment = m_context.GetGraphics().StorageMinAlignment();
	const auto args_base = Common::AlignDown(args_offset, alignment);
	const vk::DescriptorBufferInfo infos[] {
	    {args_buffer->Handle(), args_base, args_offset - args_base + sizeof(vk::DispatchIndirectCommand)},
	    {scratch_buffer->Handle(), scratch_offset, sizeof(scratch_init)},
	    {scratch_buffer->Handle(), scratch_offset, sizeof(scratch_init)},
	};
	IndirectThreadPass::Push push {};
	push.local_size[0] = 1;
	push.local_size[1] = 1;
	push.local_size[2] = 1;
	push.args_index       = static_cast<uint32_t>((args_offset - args_base) / sizeof(uint32_t));
	push.groups_index     = 0;
	push.limit_index      = 4;
	push.shared_groups    = shared_groups;
	push.max_total_groups = static_cast<uint32_t>(
	    std::min<uint64_t>(SafeWorkGroups(m_context.GetGraphics()).total, UINT32_MAX));
	ThreadPass(m_indirect_thread_pass, m_context).Record(buffer.Handle(), infos, push, shader_hash);
	dispatch_buffer = scratch_buffer->Handle();
	dispatch_offset = scratch_offset;
}

void RenderExecutor::DispatchIndirect(CommandBuffer& buffer, uint64_t args_addr, uint32_t mode,
                                      bool async_compute) {
	EXIT_IF(args_addr == 0 || (args_addr & 3u) != 0 ||
	        (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0);
	m_context.GetCommandScheduler().PopPendingOperations();
	Common::LockGuard lock(m_context.GetMutex());
	vk::DispatchIndirectCommand args {};
	const bool cpu_args = !m_context.GetCommandScheduler().HasPendingGuestOperations(args_addr, sizeof(args)) &&
	                      !m_context.GetBufferCache().HasGpuDirtyBytes(args_addr, sizeof(args)) &&
	                      !m_context.GetTextureCache().IsRegionGpuModified(args_addr, sizeof(args)) &&
	                      LibKernel::Memory::TryReadBacking(args_addr, &args, sizeof(args));
	if (cpu_args && (args.x == 0 || args.y == 0 || args.z == 0)) {
		return;
	}
	const auto& cs_regs = buffer.GetShaders().GetCs();
	if (cs_regs.cs_regs.data_addr == 0) {
		Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch, Common::SkipLog::Cause::MissingComputeProgram, 0);
		return;
	}
	const ThinOperation thin_operation(*this, Thin::OperationKind::Indirect);
	const uint32_t      thin_groups[3] {};
	if (TryThinDispatch(buffer, cs_regs, thin_groups, mode, async_compute, args_addr, cpu_args, args)) {
		return;
	}
	ShaderComputeInputInfo input_info {};
	m_context.GetImageHeap().BeginDraw();
	ShaderComputeInputInfo pristine {};
	pristine.async_compute         = async_compute;
	pristine.indirect_args_address = args_addr;
	const ShaderModule* compute_module = nullptr;
	Common::SkipLog::Request(0);
	if (!TakeResolvedDispatch(input_info, compute_module)) {
		input_info     = pristine;
		compute_module = ResolveComputeHere(cs_regs, input_info);
	}
	const bool fell_back = compute_module != nullptr && RtCheck().FallsBack(compute_module->info.shader_hash);
	if (fell_back) {
		m_resolved_reads        = nullptr;
		m_dispatch_resource_key = 0;
		input_info              = pristine;
		compute_module          = m_context.GetPipelineCache().GetComputeProgram(cs_regs, input_info, true);
	}
	if (compute_module == nullptr) {
		Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch);
		return;
	}
	const auto record = [&](ShaderComputeInputInfo& input_info, uint32_t rt_pass) {
		buffer.EndRendering();
		Common::SkipLog::Request(0);
		auto* compiled = m_context.GetPipelineCache().GetComputePipeline(input_info);
		if (!compiled) {
			// Workstream B v2: record this dispatch's bound ranges as skipped-
			// producer outputs (keyed by shader hash + module id, retained
			// cross-frame while the pipeline stays missing) so consumers do
			// not execute against stale data (Class R). Conservative: all
			// bound buffers.
			m_context.GetPipelineCache().NoteProducerSkipped(
			    ProducerRangesOfStage(input_info.stage),
			    input_info.stage.module->info.shader_hash, input_info.stage.module->id);
			Common::SkipLog::LostAfterLookup(Common::SkipLog::Kind::Dispatch, input_info.stage.module->info.shader_hash);
			return;
		}
		auto& pipeline = *compiled;
		if (!RuntimeTablesFit(input_info.stage)) {
			Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch);
			return;
		}
		auto& bindings = ComputeBindings(input_info.stage);
		PrepareBindings(input_info.stage, bindings);
		const auto& program = input_info.stage.module->info;
		if (program.bindings.dispatch_thread_dword != ShaderRecompiler::IR::PushData::NoStart) {
			ShaderRecompiler::IR::WriteDispatchExtent(&bindings.shader_data[program.bindings.dispatch_thread_dword],
			                                          input_info.dispatch_threads_num,
			                                          m_context.GetBufferCache().GetNullBuffer().BufferDeviceAddress());
		}
		PreparedBindings* descriptor_stage = &bindings;
		CacheComputeDmaBases(input_info.stage);
		FindBuffers(std::span {&descriptor_stage, 1u});
		// Workstream B taint propagation: execution on skipped-producer
		// inputs taints this dispatch's outputs for dependent consumers.
		if (m_context.GetPipelineCache().SkippedProducerIntersects(ConsumerRangesOf(input_info.stage, *descriptor_stage))) {
			m_context.GetPipelineCache().NoteProducerSkipped(
			    ConsumerRangesOf(input_info.stage, *descriptor_stage), program.shader_hash, input_info.stage.module->id);
		}
		NoteWatchWriterCandidate(m_context.GetBufferCache(), *descriptor_stage, program.shader_hash, m_context.GetCommandScheduler().CurrentTick());
		MaybeRegisterBufferWatch(m_context.GetBufferCache(), *descriptor_stage, program.shader_hash,
		                                          m_context.GetCommandScheduler().CurrentTick(), args_addr);
		if (BufferWatchShaderHash() == program.shader_hash) {
			m_context.GetBufferCache().AddBufferWatch(args_addr, sizeof(vk::DispatchIndirectCommand), "watch-args");
		}
		const bool indirect_writes = PrepareIndirectWriteTargets(m_context, bindings) |
		                             PrepareSelfSizedBuffers(m_context, input_info.stage);
		if (!program.info.uses_dma &&
		    program.bindings.descriptor_counts[static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::FaultBuffer)] != 0) {
			m_context.PrepareHackMarks();
		}
		if (program.info.uses_dma) {
			m_context.CacheDmaBases(input_info.stage);
			const ShaderStageRuntime* const dma_stage = &input_info.stage;
			m_context.PrepareShaderBda(std::span {&dma_stage, 1}, MayWriteThroughDeviceAddresses(program));
		}
		PrepareRayQuery(m_context, input_info.stage, bindings);
		uint32_t shared_groups = 0;
		if (cpu_args) {
			input_info.workgroup_counts[0] = args.x;
			input_info.workgroup_counts[1] = args.y;
			input_info.workgroup_counts[2] = args.z;
			BindSharedMemory(m_context, input_info, bindings);
		} else {
			shared_groups = BindIndirectSharedMemory(m_context, input_info, bindings);
		}
		if (program.info.uses_image_heap) {
			m_context.GetImageHeap().Rebind(*this);
		}
		RebindImages(bindings);
		RebindBuffers(bindings);
		m_context.GetOcclusionQueries().WriteForReaders();
		const bool counted = PrepareNativeRayTracing(m_context, buffer.Handle(), cs_regs, bindings, rt_pass == 1,
		                                             rt_pass != 2 && !fell_back);
		if (rt_pass == 1) {
			RtCheck().Before(bindings);
		} else if (rt_pass == 5) {
			m_generic_check->Before(bindings);
			if (!m_generic_check->Active()) {
				ResetBindings();
				return;
			}
		}
		vk::Buffer dispatch_buffer = nullptr;
		uint64_t   dispatch_offset = 0;
		RecordIndirectDispatchArgs(buffer, args_addr, cpu_args, args, shared_groups, program.shader_hash,
		                           dispatch_buffer, dispatch_offset);
		CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
		               std::span {&descriptor_stage, 1u});
#if defined(ANYPS5_KYTY)
		m_context.GetCommandScheduler().GetMasterSemaphore().NoteWork(m_context.GetCommandScheduler().CurrentTick(),
		                                                              program.shader_hash);
#endif
		const auto vk_buffer = buffer.Handle();
		const bool has_storage_writes = HasStorageWrites(input_info, bindings, indirect_writes);
		if (rt_pass == 0) {
			LearnThinDispatch(input_info, pipeline, bindings, cs_regs, mode, has_storage_writes, indirect_writes);
		} else {
			NoteThinRefused(Thin::Refusal::Checks, false);
		}
		const bool chained = std::exchange(m_dispatch_chained, false) && m_deferred_barrier;
		if (!chained) {
			if (has_storage_writes) {
				ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
			}
			vk::MemoryBarrier barrier {};
			barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite;
			barrier.dstAccessMask = vk::AccessFlagBits::eIndirectCommandRead;
			vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllGraphics |
			                              vk::PipelineStageFlagBits::eComputeShader |
			                              vk::PipelineStageFlagBits::eTransfer,
			                          vk::PipelineStageFlagBits::eDrawIndirect, {},
			                          1, &barrier, 0, nullptr, 0, nullptr);
		}
		if (GpuBreadcrumbs::PerOperation()) GpuBreadcrumbs::NoteProgram(*input_info.stage.module);
		pipeline.last_use = PipelineCache::UseClock();
		vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
		if (rt_pass == 5 || rt_pass == 6) m_generic_check->Timestamp(vk_buffer, rt_pass == 5 ? 0 : 2);
		m_context.NoteFirstGuestCommand(true);
		// Class R (673b wedge): GPU-side indirect args (cpu_args == false) are
		// never host-validated; when the producer dispatch was budget-skipped
		// the buffer holds stale garbage and the GPU can grind on an
		// enormous grid until the ring watchdog fires. Skip while the
		// producer is registered-missing (args range + bound buffers + BDA
		// windows all checked); deferral = guest re-issues next tick, and
		// the barriers recorded above plus ResetBindings() below still run.
		// v2: the 64-flip suspect window for !cpu_args is removed -- the
		// registry's cross-frame retention (64-flip safety cap) subsumes
		// its horizon for registered compute producers. Residual gap:
		// args written by producers outside the three registration sites
		// (e.g. BDA-only writes not among the producer's bound buffers).
		const bool dep_blocked_indirect = m_context.GetPipelineCache().SkippedProducerIntersects(
		    ConsumerRangesOf(input_info.stage, *descriptor_stage, args_addr,
		                     sizeof(vk::DispatchIndirectCommand)));
		if (dep_blocked_indirect) {
			LOGF("GPU: skipped indirect dispatch shader 0x%016llx (dependency-blocked: producer "
			     "skipped, stale/unwritten args?)\n",
			     static_cast<unsigned long long>(program.shader_hash));
			Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch, Common::SkipLog::Cause::NoPipeline,
			                      program.shader_hash);
		} else {
			const auto op_ts_pair = OpTimestamps::Alloc(m_context.GetGraphics(), "dispatch-indirect",
		                                              program.shader_hash,
		                                              m_context.GetCommandScheduler().CurrentTick(),
		                                              cpu_args ? args.x : 0u, cpu_args ? args.y : 0u,
		                                              cpu_args ? args.z : 0u);
			OpTimestamps::Stamp(CommandRecorder {vk_buffer}, op_ts_pair, false);
			vk_buffer.dispatchIndirect(dispatch_buffer, dispatch_offset);
			m_context.GetCommandScheduler().NotePm4Dispatch();
			OpTimestamps::Stamp(CommandRecorder {vk_buffer}, op_ts_pair, true);
		}
		if (GpuBreadcrumbs::Enabled()) {
			GpuBreadcrumbs::Entry entry {};
			entry.kind       = GpuBreadcrumbs::Kind::Dispatch;
			entry.tag        = "ComputeIndirect";
			entry.tick       = m_context.GetCommandScheduler().CurrentTick();
			entry.submission = GpuBreadcrumbs::LastSubmissionId();
			entry.flags      = GpuBreadcrumbs::Flag::ComputePipeline | GpuBreadcrumbs::Flag::Indirect;
			entry.flags |= input_info.async_compute ? GpuBreadcrumbs::Flag::AsyncCompute : 0u;
			entry.flags |= pipeline.uses_push_descriptors ? GpuBreadcrumbs::Flag::PushDescriptors : 0u;
			entry.flags |= program.info.uses_image_heap ? GpuBreadcrumbs::Flag::ImageHeap : 0u;
			entry.shader[0] = program.shader_hash;
			if (cpu_args) {
				const auto limits = SafeWorkGroupArray(m_context.GetGraphics());
				entry.dim[0] = std::min(args.x, limits[0]);
				entry.dim[1] = std::min(args.y, limits[1]);
				entry.dim[2] = std::min(args.z, limits[2]);
			}
			entry.instances = 1u;
			GpuBreadcrumbs::Record(entry);
		}
		NoteLinkedDispatch(*input_info.stage.module, pipeline);
		if (rt_pass == 5 || rt_pass == 6) m_generic_check->Timestamp(vk_buffer, rt_pass == 5 ? 1 : 3);
		Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
		if (rt_pass == 1) {
			RtCheck().AfterOracle(bindings, counted);
		} else if (rt_pass == 2) {
			RtCheck().AfterGuest(bindings);
		} else if (rt_pass == 5) {
			m_generic_check->AfterSplit(bindings);
		} else if (rt_pass == 6) {
			m_generic_check->AfterPairs(bindings);
		}
		m_deferred_barrier       = true;
		m_deferred_barrier_queue = m_guest_queue;
		ResetBindings();
	};
	ShaderComputeInputInfo generic;
	ShaderRecompiler::IR::ResourceSnapshot aligned;
	if (BeginGenericCheck(input_info, buffer, generic, aligned)) {
		record(generic, 5);
		record(input_info, m_generic_check->Active() ? 6 : 0);
		return;
	}
	if (RtCheck().Sample(*compute_module, buffer)) {
		const auto             hash   = compute_module->info.shader_hash;
		ShaderComputeInputInfo guest  = pristine;
		bool                   queued = false;
		const auto* guest_module = m_context.GetPipelineCache().GetGuestComputeProgramQueued(cs_regs, guest, queued);
		if (guest_module == nullptr || m_context.GetPipelineCache().TryGetComputePipeline(guest) == nullptr) {
			RtCheck().Defer(hash, queued);
		} else if (RtCheck().Begin(hash)) {
			record(input_info, 1);
			if (RtCheck().Active()) {
				record(guest, 2);
			}
			return;
		}
	}
	if (!Config::GraphicsDebugDumpEnabled() &&
	    TryThinResolvedDispatch(buffer, cs_regs, input_info, thin_groups, mode, async_compute, args_addr, cpu_args,
	                            args)) {
		return;
	}
	record(input_info, 0);
}

}
