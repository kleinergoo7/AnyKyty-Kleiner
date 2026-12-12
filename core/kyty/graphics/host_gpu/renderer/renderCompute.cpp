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
#include <filesystem> // TEMPLATE-FIX-B2 (minor7: direct include for the std::filesystem derivation below)
#include <fstream> // PREFIX-ISO: binary capture writer (KYTY_PREFIXSCAN_CAPTURE)
#include <fmt/format.h>
#include <limits>
#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set> // DEFER3-FIX (MINOR-1): confirmed-key set storage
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
// ENC-M1: peek-then-consume-if-seq (replaces the bare ConsumeNext pop at the
// DispatchDirect site below; ConsumeNext decl kept for compatibility).
extern "C" __attribute__((weak)) bool AgcDriverL3BuilderShadowPeekNext_nid_no_patch(
    std::uint64_t* packetAddr, std::uint64_t* callerReturn, std::uint64_t* dataAddr, std::uint64_t* builderSeq,
    std::uint64_t* submitSerial, std::uint32_t* ordinal, std::uint32_t* stamped, std::uint32_t* groups,
    std::uint64_t* stampedDataAddr);  // TOKEN-FIX4
extern "C" __attribute__((weak)) bool AgcDriverL3BuilderShadowConsumeIfSeq_nid_no_patch(std::uint64_t builderSeq);
// TOKEN-FIX-6792: stale-head drop (strong in EntryGpu.cpp; weak here so
// DLL mode / an older shim null-skips the drop instead of failing the link).
extern "C" __attribute__((weak)) bool AgcDriverL3BuilderShadowDropHeadIfSeq_nid_no_patch(std::uint64_t builderSeq);
// TOKEN-SCANPOP: scan-pop consume (strong in EntryGpu.cpp; weak here so DLL
// mode / an older shim null-falls-back to peek/classify/consume-if-seq).
extern "C" __attribute__((weak)) bool AgcDriverL3BuilderShadowConsumeMatching_nid_no_patch(
    std::uint64_t dataAddr, std::uint64_t callerRa, const std::uint32_t* groups, std::uint64_t* packetAddr,
    std::uint64_t* callerReturn, std::uint64_t* tokenDataAddr, std::uint64_t* builderSeq,
    std::uint64_t* submitSerial, std::uint32_t* ordinal, std::uint64_t* stampedDataAddr);
// KIND2-WIRE: explicit kind=2 ack ("matched AND native op recorded"),
// strong in EntryGpu.cpp; weak here so DLL mode (null) skips silently.
extern "C" __attribute__((weak)) void AgcDriverL3BuilderShadowAck_nid_no_patch(
    std::uint64_t submitSerial, std::uint32_t ordinal, std::uint64_t builderSeq, std::uint64_t dataAddr);
extern "C" __attribute__((weak)) void AgcDriverL3BuilderShadowCounters_nid_no_patch(
    std::uint64_t* minted, std::uint64_t* dropped, std::uint64_t* rejectedAddr, std::uint64_t* unresolved,
    std::uint64_t* stamped);
#else
extern "C" bool AgcDriverL3BuilderShadowConsumeNext_nid_no_patch(std::uint64_t* builderSeq,
                                                                std::uint64_t* submitSerial, std::uint32_t* ordinal,
                                                                std::uint64_t* dataAddr, std::uint64_t* callerReturn,
                                                                std::uint32_t* stamped);
// ENC-M1: see the weak branch above.
extern "C" bool AgcDriverL3BuilderShadowPeekNext_nid_no_patch(
    std::uint64_t* packetAddr, std::uint64_t* callerReturn, std::uint64_t* dataAddr, std::uint64_t* builderSeq,
    std::uint64_t* submitSerial, std::uint32_t* ordinal, std::uint32_t* stamped, std::uint32_t* groups,
    std::uint64_t* stampedDataAddr);  // TOKEN-FIX4
extern "C" bool AgcDriverL3BuilderShadowConsumeIfSeq_nid_no_patch(std::uint64_t builderSeq);
// TOKEN-FIX-6792: see the weak branch above.
extern "C" bool AgcDriverL3BuilderShadowDropHeadIfSeq_nid_no_patch(std::uint64_t builderSeq);
// TOKEN-SCANPOP: see the weak branch above.
extern "C" bool AgcDriverL3BuilderShadowConsumeMatching_nid_no_patch(
    std::uint64_t dataAddr, std::uint64_t callerRa, const std::uint32_t* groups, std::uint64_t* packetAddr,
    std::uint64_t* callerReturn, std::uint64_t* tokenDataAddr, std::uint64_t* builderSeq,
    std::uint64_t* submitSerial, std::uint32_t* ordinal, std::uint64_t* stampedDataAddr);
// KIND2-WIRE: see the weak branch above.
extern "C" void AgcDriverL3BuilderShadowAck_nid_no_patch(std::uint64_t submitSerial, std::uint32_t ordinal,
                                                       std::uint64_t builderSeq, std::uint64_t dataAddr);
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
	// BROKER-S1: borrowed_stack is the borrowed ProductionBrokerStack*
	// (nullptr on the owned path), recorded at adoption so the cached
	// broker/backing pointers can be revalidated by pointer identity
	// against the live RenderContext stack before any dereference
	// (SWAP-S2 pattern): this state is process-lifetime, so the borrowed
	// stack can die underneath it when the RenderContext is recreated.
	std::unique_ptr<NativeBackend::ProductionBrokerStack>    owned_stack;
	NativeBackend::ProductionBrokerStack*                    borrowed_stack = nullptr; // BROKER-S1
	// COMPUTE-S3: snapshot of the adopted stack's timeline_valid() at
	// adoption (borrowed: shared->timeline_valid(); owned fallback:
	// owned_stack->timeline_valid()). Recorded only: NativeComputeRecordFill
	// uses broker DeclareUsage/Acquire (BeginPass) and the abstract
	// broker mint in EndPass, but never signals/waits an ITimeline
	// (no BrokerTimelineSync SignalPoint/WaitFor/AcceptHandoff and no
	// LastSyncPoint consumption), so timeline validity never gates
	// adoption or fill today (SWAP-S3 pattern). It is the fail-closed
	// gate point for a future timeline mapping; see
	// NativeComputeTimelineUsable() and the adoption site in
	// NativeComputeEnsure(). Refreshed (value only) by
	// NativeComputeBorrowedStackCurrent() once stack identity is
	// verified; cleared with borrowed_stack on reset/fail paths.
	bool                                                      timeline_usable = false; // COMPUTE-S3
	NativeBackend::MemoryTrackerBackingStore*                backing = nullptr;
	NativeBackend::ResourceBroker*                           broker = nullptr;
	// COMPUTE-TEMPLATE: template store owned by this state (not by the
	// borrowed/owned stack) on both paths. Declared before `backend` so
	// state destruction (reverse declaration order) destroys the backend
	// first and the borrowed store outlives every backend use; on the
	// BROKER-S1 mismatch-reset below the backend is reset explicitly
	// while this member survives untouched (its lifetime is the
	// process-static state's), so a recreated backend is re-pointed at
	// the same store (template_store_loaded guards one LoadFromDisk).
	NativeBackend::TemplateStore                              template_store;
	bool                                                      template_store_loaded = false; // COMPUTE-TEMPLATE
	std::unique_ptr<NativeBackend::VulkanBackend>             backend;
	NativeBackend::ComputePipeline                            pipeline{};
	// BROKER-S1: VkDevice the backend/pool were built for (0 = none), part
	// of the adoption identity: pipeline/pool destruction on a stale
	// adoption is only safe on that same (still-live) device.
	std::uintptr_t                                           device_tag = 0; // BROKER-S1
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

// COMPUTE-S3: the single gate for any future handoff arming on the
// compute-fill path. Callers must fail closed when this is false; today
// no ITimeline signal/wait/handoff exists here, so it is consulted only
// at adoption (to log broker-only mode) and deliberately not an
// adoption or RecordFill condition.
[[nodiscard]] static bool NativeComputeTimelineUsable(const NativeComputeState& state) noexcept { // COMPUTE-S3
	return state.timeline_usable; // COMPUTE-S3
}

// BROKER-S1 (SWAP-S2 borrowed-stack revalidation, pointer-identity
// first): the borrowed stack may have died/been replaced while this
// process-static state survives, so borrowed_stack/backing/broker may
// already dangle. Compare against the CURRENT RenderContext stack first
// and only dereference shared (known-live, context-owned) or owned_stack
// (kept alive by this state) after that compare passes; the broker/
// backing pointer compares also catch a same-address stack replacement.
// The device_tag compare additionally rejects a backend built for a
// previous VkDevice. Caller holds state.mutex.
static bool NativeComputeBorrowedStackCurrent(NativeComputeState& state, RenderContext& context) { // BROKER-S1
	auto* const shared        = context.GetNativeBroker(); // BROKER-S1
	const bool  device_current = // BROKER-S1
	    state.device_tag == reinterpret_cast<std::uintptr_t>(
	                            static_cast<VkDevice>(context.GetGraphics().device));
	if (state.borrowed_stack != nullptr) {
		// shared == borrowed_stack implies shared is the (non-null)
		// borrowed object; neither borrowed_stack nor the cached
		// broker/backing pointers are dereferenced before this holds.
		const bool current = shared == state.borrowed_stack && shared->valid() && device_current && // BROKER-S1
		                     state.broker == shared->broker() && state.backing == shared->backing_store(); // BROKER-S1
		// COMPUTE-S3: stack identity verified -- refresh the timeline
		// flag (value update only). A timeline-validity change alone
		// never makes the stack non-current, so it cannot churn
		// recreate; it only moves the flag the future gate will consult.
		if (current) state.timeline_usable = shared->timeline_valid(); // COMPUTE-S3
		return current; // BROKER-S1
	}
	if (state.owned_stack == nullptr) return false;
	const bool current = state.owned_stack->valid() && device_current && // BROKER-S1
	                     state.broker == state.owned_stack->broker() && // BROKER-S1
	                     state.backing == state.owned_stack->backing_store(); // BROKER-S1
	// COMPUTE-S3: owned-stack identity verified -- refresh value only.
	if (current) state.timeline_usable = state.owned_stack->timeline_valid(); // COMPUTE-S3
	return current; // BROKER-S1
}

bool NativeComputeEnsure(RenderContext& context) {
	auto& graphics = context.GetGraphics();
	auto& state = NativeComputeStateInstance();
	std::lock_guard lock(state.mutex);
	// BROKER-S1: revalidate a previous adoption against the live stack
	// before the tried-fast-path returns success. On mismatch the cached
	// broker/backing pointers must not be dereferenced -- no broker
	// destroy sequence is possible or needed (a dead borrowed stack took
	// its registries with it; on the owned path the stack is ours and
	// dies with the reset below).
	if (state.tried && !state.failed) { // BROKER-S1
		if (NativeComputeBorrowedStackCurrent(state, context)) return true; // BROKER-S1
		// Stale adoption. Backend/pool destruction dispatches on the VkDevice
		// they were created on, so it is only safe when that device is still
		// the live current device (RenderContext/stack replaced underneath
		// a live device): destroy pipeline and pool via the current --
		// identical -- device, then reset the backend (its destructor
		// touches only its owned-pipeline lists, empty after the explicit
		// destroy, and never the broker, so a dead borrowed broker is
		// safe) and the owned stack, and fall through to recreate against
		// the current stack. On a different device the old device is gone
		// and no destroy/reset is safe (the backend destructor would
		// destroy its owned compute pipeline through the dead device):
		// LIFETIME-M2 leaks the backend via release() instead -- it is
		// never destroyed or dereferenced again -- nulls the Vulkan
		// fields without destroying them, clears the adoption identity,
		// and falls through to recreate on the current device
		// (draw-style recovery), instead of latching failed=true as a
		// permanent process wedge. The frozen FillBuffer path covers
		// this call only if the recreate below fails.
		if (state.device_tag != 0 && // BROKER-S1
		    state.device_tag == reinterpret_cast<std::uintptr_t>(static_cast<VkDevice>(graphics.device))) {
			state.handles.clear(); // BROKER-S1
			if (state.backend != nullptr) {
				state.backend->DestroyComputePipeline(state.pipeline); // BROKER-S1
			}
			if (state.pool != nullptr) {
				graphics.device.destroyDescriptorPool(state.pool, nullptr); // BROKER-S1
			}
			state.backend.reset(); // BROKER-S1
			state.owned_stack.reset(); // BROKER-S1
			state.borrowed_stack = nullptr; // BROKER-S1
			state.timeline_usable = false; // COMPUTE-S3: cleared with borrowed_stack on teardown
			state.backing        = nullptr; // BROKER-S1
			state.broker         = nullptr; // BROKER-S1
			state.pipeline       = {}; // BROKER-S1
			state.pool           = nullptr; // BROKER-S1
			state.sets_used      = 0; // BROKER-S1
			state.device_tag     = 0; // BROKER-S1
			state.tried          = false; // BROKER-S1
		} else { // BROKER-S1 / LIFETIME-M2: different (dead) device -- no destroys, no backend reset
			Log::WriteToConsoleAndLog( // LIFETIME-M2
			    "native-backend compute: stale adoption on replaced device; leaking old backend and recreating on current device\n"); // LIFETIME-M2
			state.handles.clear(); // LIFETIME-M2
			(void)state.backend.release(); // LIFETIME-M2: intentional leak -- ~VulkanBackend would destroy its owned pipeline on the dead device; never dereferenced again
			state.owned_stack.reset(); // LIFETIME-M2: form-3 owned stack teardown is CPU-side only (no Vulkan destroys)
			state.borrowed_stack    = nullptr; // LIFETIME-M2
			state.timeline_usable   = false; // LIFETIME-M2 (COMPUTE-S3: cleared with borrowed_stack on teardown)
			state.backing           = nullptr; // LIFETIME-M2
			state.broker            = nullptr; // LIFETIME-M2
			state.pipeline          = {}; // LIFETIME-M2: nulled without DestroyComputePipeline (dead device)
			state.pool              = nullptr; // LIFETIME-M2: nulled without destroyDescriptorPool (dead device)
			state.sets_used         = 0; // LIFETIME-M2
			state.device_tag        = 0; // LIFETIME-M2
			state.tried             = false; // LIFETIME-M2: fall through to recreate; no permanent wedge
		} // BROKER-S1 / LIFETIME-M2
	} // BROKER-S1
	if (state.tried) return !state.failed;
	state.tried = true;
	const auto fail = [&](const char* what) {
		Log::WriteToConsoleAndLog(
		    fmt::format("native-backend compute: disabled ({}); frozen fill path unchanged\n", what));
		state.failed          = true;
		state.timeline_usable = false; // COMPUTE-S3: a failed adoption never reports usable
		return false;
	};
	if (auto* shared = context.GetNativeBroker(); shared != nullptr && shared->valid()) {
		state.borrowed_stack = shared; // BROKER-S1
		state.backing = shared->backing_store();
		state.broker = shared->broker();
		state.timeline_usable = shared->timeline_valid(); // COMPUTE-S3, borrowed arm
	} else {
		state.borrowed_stack = nullptr; // BROKER-S1
		state.owned_stack = NativeBackend::CreateProductionBrokerStack(nullptr, nullptr, nullptr);
		if (!state.owned_stack || !state.owned_stack->valid()) return fail("broker stack");
		state.backing = state.owned_stack->backing_store();
		state.broker = state.owned_stack->broker();
		// COMPUTE-S3, owned-fallback arm: the null-timeline form-3 stack
		// reports timeline_valid()==false here. That is recorded, not
		// fatal -- see the gate note below.
		state.timeline_usable = state.owned_stack->timeline_valid(); // COMPUTE-S3
	}
	// COMPUTE-S3: the ONE place a future handoff would arm from this state.
	// TODO(main)/follow-up: when a SignalPoint/WaitFor/AcceptHandoff
	// mapping is added to the compute-fill path, gate NativeComputeRecordFill
	// entry on NativeComputeTimelineUsable(state) and fail closed (stay on
	// the frozen FillBuffer path) when it is false. Verified 2026-12-10:
	// RecordFill today only does broker DeclareUsage/Acquire via BeginPass
	// plus the abstract broker mint in EndPass (stored as LastSyncPoint and
	// never consumed here); no ITimeline signal/wait or handoff is armed, so
	// timeline-invalid adoption proceeds (broker-only mode) and the flag is
	// NOT added to the adoption conditions above: doing so would only fall
	// through to the equally timeline-invalid owned fallback, which fills today.
	if (!NativeComputeTimelineUsable(state)) { // COMPUTE-S3
		static bool logged_timeline_unusable = false; // COMPUTE-S3: once per process, in-file pattern (separate from swapchain's static; dual-log possible if both arms adopt timeline-invalid)
		if (!logged_timeline_unusable) {
			logged_timeline_unusable = true;
			Log::WriteToConsoleAndLog(
			    "[kyty-native] compute broker adopted without usable timeline (broker-only mode)\n"); // COMPUTE-S3
		}
	}
	const auto device = static_cast<VkDevice>(graphics.device);
	state.device_tag = reinterpret_cast<std::uintptr_t>(device); // BROKER-S1
	state.backend = std::make_unique<NativeBackend::VulkanBackend>(
	    device, NativeBackend::LoadVulkanDispatch(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr, device),
	    *state.broker);
	NativeBackend::ComputePipelineDesc desc {};
	desc.queue_family = graphics.queue_family;
	const auto props = graphics.GetPhysicalDeviceProperties();
	desc.device_tag = fmt::format("vendor:{:x} device:{:x}", props.vendorID, props.deviceID);
	desc.driver_tag = fmt::format("vendor:{:x} driver:{:x}", props.vendorID, props.driverVersion);
	// COMPUTE-TEMPLATE (mirror SWAP-TEMPLATE in swapchain.cpp): wire the
	// state-owned template store into the fresh backend exactly once, at
	// construction and before pipeline creation (creation is what saves
	// templates via PersistPipelineTemplate; the backend's store fields
	// are unsynchronized, so this is construction-time only -- the
	// HasTemplateStore guard plus the fresh make_unique above make a
	// second call impossible on this backend). Path: the same
	// KYTY_TEMPLATE_STORE_PATH env override as the composite arm
	// (shared env, separate default file below), else a fixed name
	// under PipelineCacheDirectory(). Expectations are taken verbatim
	// from the compute desc CreateComputePipeline will consume:
	// desc.device_tag/driver_tag as formatted above, and the desc's
	// feature_set_tag/version (the "compute-baseline"/1 defaults
	// MakeComputeCommandTemplate/MakeComputeTemplateKey carry into the
	// template key -- this caller sets neither). LoadFromDisk runs only
	// on the first wire in this process (template_store_loaded): after a
	// BROKER-S1 same-device mismatch-reset a NEW backend is created here
	// and must be re-wired, but the store member survives the reset and
	// is NOT reloaded (a reload would replace its contents). An absent
	// file (first run) or a corrupt/mismatched one leaves the store
	// empty and save-on-create repopulates it; only a pre-existing file
	// that fails to load is logged, once per process. Stamp==0 is
	// tolerated (SetTemplateStore warns once).
	std::filesystem::path template_path; // TEMPLATE-FIX-B: hoisted so the post-create save check below can name the store path
	if (!state.backend->HasTemplateStore()) {
		const auto                      template_stamp    = ShaderStoreBuildStamp();
		const char*                     template_override = std::getenv("KYTY_TEMPLATE_STORE_PATH"); // TEMPLATE-PATH
		if (template_override != nullptr && template_override[0] != '\0') { // TEMPLATE-PATH
			template_path = std::filesystem::path(template_override); // TEMPLATE-PATH
			// TEMPLATE-FIX-B (M3 + minor1, compute arm): exact derivation rules for the env override --
			//   1. Existing directory (std::filesystem::is_directory, error_code overload): the env
			//      names a directory, so the store is "<dir>/templates.compute.bin".
			//   2. Empty filename (trailing '/', not an existing directory): use stem "templates"
			//      under the parent path, i.e. "<parent>/templates.compute.bin" after rule 3.
			//   3. Otherwise already-derived iff stem == "compute" or stem ends with ".compute"
			//      (std::string::ends_with is C++20; project sets CXX_STANDARD 20 -- TEMPLATE-FIX-B2 minor4). If not
			//      already-derived, insert ".compute" before the final extension (append when
			//      there is none). Substring containment is NOT used: "composite-compute.bin"
			//      derives to "composite-compute.compute.bin" in this arm and
			//      "composite-compute.composite.bin" in the composite arm (always distinct), while
			//      "templates.composite.bin" stays unchanged in the composite arm (so it derives
			//      to "templates.composite.compute.bin" here). Rules 1-2 fall through to rule 3,
			//      which leaves both resulting names unchanged.
			// TEMPLATE-FIX-B2 (minors 1-3): rule 1 also when is_directory fails with
			//      permission_denied; rule 3 also treats extension == ".compute" as
			//      already-derived (leading-dot files: ".store" derives once to
			//      ".store.compute", re-feeding it stays unchanged); extension "." is
			//      no extension ("store." -> "store.compute") and stem "." or ".."
			//      (e.g. "foo/.") is treated as stem "templates".
			std::error_code template_dir_error; // TEMPLATE-FIX-B
			const bool template_is_dir = std::filesystem::is_directory(template_path, template_dir_error); // TEMPLATE-FIX-B2 (minor1)
			if (template_is_dir || template_dir_error == std::errc::permission_denied) { // TEMPLATE-FIX-B2 (minor1: permission-denied counts as directory; other errors fall through)
				template_path /= "templates.compute.bin"; // TEMPLATE-FIX-B
			} else if (template_path.filename().empty()) { // TEMPLATE-FIX-B
				template_path = template_path.parent_path() / "templates.bin"; // TEMPLATE-FIX-B
			} // TEMPLATE-FIX-B
			{ // TEMPLATE-FIX-B rule 3 (stem-suffix derivation); TEMPLATE-FIX-B2 (minors 2-4)
				const std::string suffix_str     = ".compute"; // TEMPLATE-FIX-B
				const std::string raw_stem_str   = template_path.stem().string(); // TEMPLATE-FIX-B2 (minor3)
				const std::string stem_str       = (raw_stem_str == "." || raw_stem_str == "..") ? "templates" : raw_stem_str; // TEMPLATE-FIX-B2 (minor3: degenerate stem "."/".." -> "templates")
				const std::string extension_str  = template_path.extension().string(); // TEMPLATE-FIX-B2 (minors 2-3)
				const bool        already_derived = // TEMPLATE-FIX-B2 (minors 2+4)
				    stem_str == "compute" || // TEMPLATE-FIX-B
				    stem_str.ends_with(suffix_str) || // TEMPLATE-FIX-B2 (minor4: C++20 ends_with, safe for short stems; == check above still needed for stem==arm)
				    extension_str == suffix_str; // TEMPLATE-FIX-B2 (minor2: leading-dot filename whose extension is the suffix, e.g. ".store.compute", stays unchanged)
				if (!already_derived) // TEMPLATE-FIX-B
					template_path = template_path.parent_path() / // TEMPLATE-FIX-B
					                (stem_str + suffix_str + (extension_str == "." ? std::string{} : extension_str)); // TEMPLATE-FIX-B2 (minor3: trailing-dot extension "." is no extension)
			} // TEMPLATE-FIX-B
		} else { // TEMPLATE-PATH
			template_path = PipelineCacheDirectory() / "native-compute-templates.bin"; // TEMPLATE-PATH
		} // TEMPLATE-PATH
		if (template_path.has_parent_path()) {
			std::error_code ignored;
			std::filesystem::create_directories(template_path.parent_path(), ignored);
		}
		const bool load_template_store = !state.template_store_loaded && state.template_store.empty();
		state.template_store_loaded    = true; // first wire in this process; later backends skip the load
		if (load_template_store) {
			NativeBackend::TemplateStoreExpectations expectations{};
			expectations.device_tag          = desc.device_tag;
			expectations.driver_tag          = desc.driver_tag;
			expectations.feature_set_tag     = desc.feature_set_tag;
			expectations.feature_set_version = desc.feature_set_version;
			expectations.recompiler_stamp    = template_stamp;
			std::error_code exists_error;
			const bool      template_file_existed = std::filesystem::exists(template_path, exists_error);
			if (const auto loaded = state.template_store.LoadFromDisk(template_path, expectations);
			    !loaded.ok && template_file_existed) {
				static bool logged_template_load_failure = false;
				if (!logged_template_load_failure) {
					logged_template_load_failure = true;
					Log::WriteToConsoleAndLog(fmt::format(
					    "native-backend compute: template store load failed ({}); starting empty, frozen fill path unchanged\n",
					    loaded.mismatches.empty() ? std::string{"<no mismatch detail>"}
					                              : NativeBackend::DescribeTemplateStoreMismatch(loaded.mismatches.front())));
				}
			}
		}
		state.backend->SetTemplateStore(&state.template_store, template_path, template_stamp);
	}
	const auto created = state.backend->CreateComputePipeline(desc);
	if (!created) return fail("pipeline creation");
	state.pipeline = created.value;
	// TEMPLATE-FIX-B (minor2): a template-store save failure during pipeline creation is
	// otherwise silent (creation still succeeds by backend design); surface it once per
	// process for this arm, naming the store path. No behavior change otherwise.
	if (state.backend->HasTemplateStore() && !template_path.empty() && // TEMPLATE-FIX-B
	    !state.backend->LastTemplateStoreSave().ok) {                    // TEMPLATE-FIX-B
		static bool logged_template_save_failure = false; // TEMPLATE-FIX-B once per process, in-file pattern
		if (!logged_template_save_failure) {              // TEMPLATE-FIX-B
			logged_template_save_failure = true;          // TEMPLATE-FIX-B
			const auto&       save_result = state.backend->LastTemplateStoreSave(); // TEMPLATE-FIX-B
			const std::string save_detail = save_result.mismatches.empty() // TEMPLATE-FIX-B
			                                  ? std::string{"<no mismatch detail>"} // TEMPLATE-FIX-B
			                                  : NativeBackend::DescribeTemplateStoreMismatch(save_result.mismatches.front()); // TEMPLATE-FIX-B
			const std::string save_path = template_path.string(); // TEMPLATE-FIX-B
			LOGF("native-backend compute: template store save failed (%s); templates not persisted to %s, native compute path unchanged\n", // TEMPLATE-FIX-B
			     save_detail.c_str(), save_path.c_str()); // TEMPLATE-FIX-B
		} // TEMPLATE-FIX-B
	} // TEMPLATE-FIX-B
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
	// BROKER-S1: the sole call site gates on NativeComputeEnsure first,
	// but revalidate here too (separate lock acquisition) before any
	// broker/backing/backend dereference, so a stack/device replacement
	// between Ensure and here -- or a future ungated caller -- can never
	// record through dangling pointers. Mismatch only refuses this fill
	// (frozen fallback); the reset/fail-closed decision stays in Ensure.
	if (!NativeComputeBorrowedStackCurrent(state, command.GetContext())) return false; // BROKER-S1
	// COMPUTE-S3: deliberately NOT gated on NativeComputeTimelineUsable()
	// here -- this path signals/waits no ITimeline point (see adoption
	// TODO in NativeComputeEnsure); gate this entry only when such a
	// mapping lands.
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
	// LIFETIME-FIX3 MINOR-2: BeginPass/elements/validation now run BEFORE
	// descriptor-set allocation. Verified against the previous order:
	// pass_desc.usages carries only the broker handle (BeginPass consumes
	// no descriptor set) and ValidateComputeFillTemplate takes only the
	// pipeline while pass_usages_ is populated, so neither needs the set
	// allocated or updated first; updateDescriptorSets (moved below,
	// after validation) is a plain device call whose set is only consumed
	// by the replay lambda further down. The sets_used>=4096 guard above
	// still caps total allocations, but the elements/validation failures
	// below now return without burning a pool slot (previously
	// ++sets_used had already consumed one before those checks).
	NativeBackend::PassDesc pass_desc {};
	pass_desc.id = {1};
	pass_desc.usages = {{handle_it->second, NativeBackend::AccessMode::ReadWrite,
	                     NativeBackend::PipelineStageAbstract::ComputeShader}};
	if (!state.backend->BeginPass(pass_desc)) return false;
	const auto elements = static_cast<std::uint32_t>(size / sizeof(std::uint32_t));
	if (elements == 0) { // LIFETIME-FIX3 MINOR-2: former set==nullptr arm dropped (allocation below is success-checked at alloc)
		state.backend->EndPass();
		return false;
	}
	// TEMPLATE-FIX-A: host-record template validation. This must run NOW,
	// while the pass begun above is still active (BeginPass populated
	// pass_usages_), and BEFORE the RecordRaw registration below: the
	// replay lambda runs later on the scheduler thread, after EndPass()
	// has cleared pass usages, and its RecordComputeFillReplay twin
	// deliberately skips validation -- calling the validating
	// RecordComputeFill there would spuriously fail MissingBinding.
	// On failure, end the pass and refuse the native fill; the caller's
	// frozen FillBuffer fallback handles it. With no template store
	// configured the wrapper is a no-op success (unchanged behavior).
	const NativeBackend::BackendStatus template_status = // TEMPLATE-FIX-A2: capture status for the once-per-process log below
	    state.backend->ValidateComputeFillTemplate(state.pipeline); // TEMPLATE-FIX-A2
	if (!template_status) { // TEMPLATE-FIX-A
		static bool logged_template_validation_failure = false; // TEMPLATE-FIX-A2: once per process, in-file pattern (cf. template load/save failure logs above)
		if (!logged_template_validation_failure) { // TEMPLATE-FIX-A2
			logged_template_validation_failure = true; // TEMPLATE-FIX-A2
			const std::string status_detail = // TEMPLATE-FIX-A2: pre-bound string, passed as %s arg (no format injection)
			    template_status.message.empty() ? std::string{"<no status detail>"} : template_status.message; // TEMPLATE-FIX-A2
			LOGF("native-backend compute: template validation failed (%s); frozen fill path unchanged\n", // TEMPLATE-FIX-A2
			     status_detail.c_str()); // TEMPLATE-FIX-A2
		} // TEMPLATE-FIX-A2
		state.backend->EndPass(); // TEMPLATE-FIX-A
		return false; // TEMPLATE-FIX-A
	} // TEMPLATE-FIX-A
	// LIFETIME-FIX3 MINOR-2: descriptor-set allocation + update, moved
	// here from before BeginPass (success path records the identical set
	// content; only the allocation timing relative to the checks above
	// changed). Allocation failure must EndPass first in this order --
	// previously it returned before any pass was begun.
	vk::DescriptorSetLayout layout {state.pipeline.set_layout}; // LIFETIME-FIX3 MINOR-2
	vk::DescriptorSetAllocateInfo alloc_info {}; // LIFETIME-FIX3 MINOR-2
	alloc_info.descriptorPool = state.pool; // LIFETIME-FIX3 MINOR-2
	alloc_info.descriptorSetCount = 1; // LIFETIME-FIX3 MINOR-2
	alloc_info.pSetLayouts = &layout; // LIFETIME-FIX3 MINOR-2
	vk::DescriptorSet set = nullptr; // LIFETIME-FIX3 MINOR-2
	if (graphics.device.allocateDescriptorSets(&alloc_info, &set) != vk::Result::eSuccess) { // LIFETIME-FIX3 MINOR-2
		state.backend->EndPass(); // LIFETIME-FIX3 MINOR-2
		return false; // LIFETIME-FIX3 MINOR-2
	} // LIFETIME-FIX3 MINOR-2
	++state.sets_used; // LIFETIME-FIX3 MINOR-2
	vk::DescriptorBufferInfo buffer_info {}; // LIFETIME-FIX3 MINOR-2
	buffer_info.buffer = dst.Handle(); // LIFETIME-FIX3 MINOR-2
	buffer_info.offset = dst_offset; // LIFETIME-FIX3 MINOR-2
	buffer_info.range = size; // LIFETIME-FIX3 MINOR-2
	vk::WriteDescriptorSet write {}; // LIFETIME-FIX3 MINOR-2
	write.dstSet = set; // LIFETIME-FIX3 MINOR-2
	write.descriptorType = vk::DescriptorType::eStorageBuffer; // LIFETIME-FIX3 MINOR-2
	write.descriptorCount = 1; // LIFETIME-FIX3 MINOR-2
	write.pBufferInfo = &buffer_info; // LIFETIME-FIX3 MINOR-2
	graphics.device.updateDescriptorSets(1, &write, 0, nullptr); // LIFETIME-FIX3 MINOR-2
	// RecordComputeFill validates all inputs before recording; those inputs
	// are fixed here, so success is deterministic in both direct and stream
	// modes.
	// LIFETIME-M1: RecordRaw stores this callable BY VALUE in the
	// CommandStream chunk (CommandStream::Record, commandRecorder.h) and
	// runs it later on the scheduler thread at replay, so it must not
	// capture pointers/references into `state` or locals. Capture
	// inventory after this fix: backend* (residual invariant below), the
	// three ComputePipeline HANDLE values copied at record time, the
	// pool-owned VkDescriptorSet handle value, and the elements/value
	// scalars. The whole ComputePipeline cannot be captured by value
	// (its TemplateKey holds std::strings, violating Record's
	// trivially-copyable static_assert), so the lambda reconstructs a
	// local ComputePipeline from the handle values; the replay twin
	// (require_pass==false) uses only valid()+pipeline+layout (template
	// validation is skipped there; bound_compute_pipeline_ readers use
	// only valid()/pipeline handle), so recorded Vulkan calls unchanged.
	// LIFETIME-M1: backend* residual invariant -- the backend is owned by
	// this process-static state and reset only in NativeComputeEnsure's
	// mismatch-reset under state.mutex (held by this function while
	// recording). state.mutex does NOT cover scheduler replay, so safety
	// additionally relies on drain-before-reentry: Ensure runs at
	// RenderContext re-entry after prior stream chunks were drained/
	// submitted, so no replay lambda can still be pending when
	// backend/pool/pipeline are destroyed there. The descriptor set
	// (pool-owned handle) rests on the same invariant: state.pool is
	// destroyed only in that reset, never mid-recording. backend* cannot
	// be dropped without editing vulkanBackend (out of scope here):
	// RecordComputeFillReplay needs `this` (dispatch_/bound pipeline).
	auto* const backend = state.backend.get(); // LIFETIME-M1
	const auto pipeline_set_layout = state.pipeline.set_layout; // LIFETIME-M1: handle by value
	const auto pipeline_layout = state.pipeline.layout; // LIFETIME-M1: handle by value
	const auto pipeline_handle = state.pipeline.pipeline; // LIFETIME-M1: handle by value
	const auto vk_set = static_cast<VkDescriptorSet>(set); // LIFETIME-M1: handle by value
	command.Handle().RecordRaw(
	    [backend, pipeline_set_layout, pipeline_layout, pipeline_handle, vk_set, elements, value](
	        vk::CommandBuffer c) { // LIFETIME-M1: all captures by value
		    NativeBackend::ComputePipeline pipeline {}; // LIFETIME-M1
		    pipeline.set_layout = pipeline_set_layout; // LIFETIME-M1
		    pipeline.layout = pipeline_layout; // LIFETIME-M1
		    pipeline.pipeline = pipeline_handle; // LIFETIME-M1
		    backend->RecordComputeFillReplay(static_cast<VkCommandBuffer>(c), pipeline, vk_set, elements,
		                                     value); // LIFETIME-M1
	    }); // LIFETIME-M1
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

// PROVEN-BY-EXEC: stamp execution-proven write ticks for a successfully
// recorded dispatch's WRITTEN bound buffers. Range enumeration mirrors
// RebindBuffers exactly (descriptors.cpp): program.info.buffers[i] with
// resource.written, resolved through resource.descriptor_index into
// bindings.buffer_sources (BufferSource{address,size} carries no written
// flag -- written-ness lives on the resource). Called ONLY from dispatch
// SUCCESS tails (guest dispatch recorded, gates passed); blocked/skipped
// attempts (dep/freshness gate, DispatchGuard refusal, no-pipeline,
// suspect-window, native-replaced guest suppression, clamp-pass-only
// records) all return or branch before those tails, so they stamp
// nothing -- no manufactured evidence. Cost: one bounded loop over the
// shader's buffer resources per successful dispatch (the same iteration
// RebindBuffers already performs); NoteProvenWrite is a leaf map Assign
// under m_readback_state_mutex -- no downloads, no waits.
static void NoteProvenWrittenBuffers(BufferCache& cache, const PreparedBindings& bindings,
                                     const ShaderRecompiler::IR::CompiledShaderInfo& program) { // PROVEN-BY-EXEC
	for (const auto& resource: program.info.buffers) { // PROVEN-BY-EXEC
		if (!resource.written || resource.descriptor_index == UINT32_MAX ||
		    resource.descriptor_index >= bindings.buffer_sources.size()) {
			continue; // PROVEN-BY-EXEC
		} // PROVEN-BY-EXEC
		const auto& source = bindings.buffer_sources[resource.descriptor_index]; // PROVEN-BY-EXEC
		cache.NoteProvenWrite(source.address, source.size);                      // PROVEN-BY-EXEC
	} // PROVEN-BY-EXEC
} // PROVEN-BY-EXEC

// BDA-S4-FIX (M1): the former ProducerRangesOf(vector<DescriptorValue>)
// overload was deleted here -- grep showed no callers (only the
// PreparedBindings overload above is used), and it called
// DecodeNativeDescriptor unguarded (dword_count < 4 would EXIT_IF).

// BDA-S4-FIX (m5): single named cap for taint-range vector size. The cap
// applies to the TOTAL ranges vector (pre-existing bound/window ranges
// plus extended appends on top of them), so the extended budget is
// kTaintMaxRangesTotal minus however many ranges already exist.
static constexpr size_t kTaintMaxRangesTotal = 512; // BDA-S4-FIX

// BDA-S4 taint-range extension: append one extended range (guest-valid,
// 256 MiB clip, exact dedup, kTaintMaxRangesTotal total cap enforced
// here). Returns false when the cap is reached so callers can stop
// enumerating.
static bool AppendTaintRange(std::vector<std::pair<uint64_t, uint64_t>>& ranges, uint64_t address, uint64_t size) {
	static constexpr uint64_t MaxRangeBytes = uint64_t {256} * 1024 * 1024;
	if (ranges.size() >= kTaintMaxRangesTotal) return false;
	size = std::min(size, MaxRangeBytes);
	if (!GuestRange {address, size}.Valid()) return true;
	const std::pair candidate {address, size};
	if (std::ranges::find(ranges, candidate) != ranges.end()) return true;
	ranges.push_back(candidate);
	return ranges.size() < kTaintMaxRangesTotal;
}

// BDA-S4: extended stage ranges beyond bound buffers + DMA windows, in
// spec order (self-sized head, dma_tables, dma_record_tables, indirect
// write tables last). Every guest read goes through TryReadBacking; no
// new locks are added here and the context is never mutated.
// BDA-S4-FIX (m6): MappedRanges internally shared-locks
// m_mapped_ranges_mutex (RenderContext::MappedRanges); precondition:
// callers hold m_context.GetMutex() (a different mutex), and this helper
// is never called with the mapped-ranges mutex held exclusively -- so
// the internal shared lock cannot self-deadlock. The mapped-range and
// gpu-modified queries below are otherwise read-only.
// producer_side gates only the self-sized written flag and selects the
// indirect-table address source (resources decode vs buffer_sources).
static void AppendExtendedStageRanges(RenderContext& context, const ShaderStageRuntime& stage,
                                      const PreparedBindings* bindings, bool producer_side,
                                      std::vector<std::pair<uint64_t, uint64_t>>& ranges) {
	if (stage.module == nullptr || stage.resources == nullptr) return;
	const auto& program = stage.module->info;
	const auto& user    = stage.resources->user_data;
	const auto  user_word = [&](uint32_t reg, uint32_t& value) {
		const auto index = static_cast<uint64_t>(reg) - program.user_data_base;
		if (reg < program.user_data_base || index >= user.size()) return false;
		value = user[index];
		return true;
	};
	const auto user_base = [&](uint32_t reg, uint64_t& base) {
		const auto index = static_cast<uint64_t>(reg) - program.user_data_base;
		if (reg < program.user_data_base || index + 1u >= user.size()) return false;
		base = user[index] | (static_cast<uint64_t>(user[index + 1u]) << 32u);
		return true;
	};
	auto& buffer_cache = context.GetBufferCache();

	// Self-sized buffers (phase 1: mapped head only). Producer registrations
	// only include buffers this stage is proven to write.
	for (const auto& buffer: program.info.self_sized_buffers) {
		if (producer_side && !buffer.written) continue;
		uint32_t low = 0;
		uint32_t high = 0;
		if (!user_word(buffer.base_low_register, low) || !user_word(buffer.base_high_register, high)) {
			continue;
		}
		const auto base = low | (static_cast<uint64_t>(high & 0xffffu) << 32u);
		if (base == 0) continue;
		RangeSet mapped;
		context.MappedRanges(base, RenderContext::SelfSizedHeaderBytes, mapped);
		mapped.ForEach([&](uint64_t begin, uint64_t end) {
			AppendTaintRange(ranges, begin, end - begin);
		});
		if (ranges.size() >= kTaintMaxRangesTotal) return; // BDA-S4-FIX (m5)
	}

	// dma_tables: fresh 12B-entry decode over the offset_bits submask
	// enumeration (mirrors SynchronizeDmaReach), wave-record reach on top
	// of each target. GPU-modified or unreadable entries are skipped.
	for (const auto& table: program.info.dma_tables) {
		uint64_t base = 0;
		if (!user_base(table.base_register, base)) continue;
		// BDA-S4-FIX (m1): checked-add for (base & ~3) + immediate
		// (immediate is int64_t and may be negative); a wrapping sum
		// would alias a low guest address, so skip the table instead.
		const auto aligned = base & ~uint64_t {3};
		uint64_t   entries = 0;
		if (table.immediate >= 0) {
			const auto imm = static_cast<uint64_t>(table.immediate);
			if (aligned > UINT64_MAX - imm) continue;
			entries = aligned + imm;
		} else {
			const auto mag = static_cast<uint64_t>(-(table.immediate + 1)) + 1u; // INT64_MIN-safe
			if (aligned < mag) continue;
			entries = aligned - mag;
		}
		uint32_t   enumerated = 0;
		for (uint32_t offset = table.offset_bits;; offset = (offset - 1u) & table.offset_bits) {
			const bool last = offset == 0;
			if (enumerated >= 4096u) break;
			++enumerated;
			const auto address = entries + offset;
			if (!GuestRange {address, 12}.Valid() || buffer_cache.IsRegionGpuModified(address, 12)) {
				if (last) break;
				continue;
			}
			ShaderBufferResource descriptor {};
			if (!LibKernel::Memory::TryReadBacking(address, descriptor.fields, 12)) {
				if (last) break;
				continue;
			}
			if (descriptor.Base48() != 0 && descriptor.NumRecords() != 0) {
				const auto stride = static_cast<uint64_t>(descriptor.Stride());
				const auto wanted = descriptor.GetSize() + std::max<uint64_t>(stride, 4u) * 64u;
				AppendTaintRange(ranges, descriptor.Base48(), wanted);
				if (ranges.size() >= kTaintMaxRangesTotal) return; // BDA-S4-FIX (m5)
			}
			if (last) break;
		}
	}

	// dma_record_tables: targets of the strided 12B entries in the record
	// buffer. The parent descriptor needs only its first 3 dwords
	// (address + count) for the table extent, so decode those 12B directly.
	for (const auto& table: program.info.dma_record_tables) {
		if (table.stride < 12u) continue;
		const auto& buffers = stage.resources->buffers;
		if (table.buffer >= buffers.size()) continue;
		const auto& value = buffers[table.buffer];
		if (value.dword_count < 3u) continue;
		ShaderBufferResource records {};
		std::memcpy(records.fields, value.dwords.data(), 3u * sizeof(uint32_t));
		const auto first = records.Base48();
		const auto bytes = records.GetSize();
		if (first == 0 || bytes == 0 || !GuestRange {first, bytes}.Valid()) continue;
		// BDA-S4-FIX (M2a): whole-table check kept as a fast path, plus a
		// per-entry check below before each entry is read (defense in
		// depth: the per-entry verdict is the one consulted at read time).
		if (buffer_cache.IsRegionGpuModified(first, bytes)) continue;
		uint64_t examined = 0;
		for (uint64_t offset = table.offset; offset + 12u <= bytes && examined < 4096u;
		     offset += table.stride, ++examined) {
			if (buffer_cache.IsRegionGpuModified(first + offset, 12)) continue; // BDA-S4-FIX (M2a)
			ShaderBufferResource target {};
			if (!LibKernel::Memory::TryReadBacking(first + offset, target.fields, 12)) continue;
			if (target.Base48() == 0 || target.NumRecords() == 0) continue;
			AppendTaintRange(ranges, target.Base48(), target.GetSize());
			if (ranges.size() >= kTaintMaxRangesTotal) return; // BDA-S4-FIX (m5)
		}
	}

	// Indirect write tables: full 16B V# entries, read in stack chunks.
	// Consumer side prefers the resolved buffer_sources extent; producer
	// side decodes resources->buffers[ri] (guarded to a full descriptor).
	for (uint32_t ri = 0; ri < program.info.buffers.size(); ++ri) {
		const auto& resource = program.info.buffers[ri];
		if (!resource.indirect_write_table) continue;
		uint64_t table_address = 0;
		uint64_t table_size    = 0;
		bool     resolved      = false; // BDA-S4-FIX (m2)
		if (!producer_side && bindings != nullptr && resource.descriptor_index != UINT32_MAX &&
		    resource.descriptor_index < bindings->buffer_sources.size()) {
			const auto& source = bindings->buffer_sources[resource.descriptor_index];
			table_address      = source.address;
			table_size         = source.size;
			resolved           = true; // BDA-S4-FIX (m2): resolved extent, even 0x0, is authoritative
		}
		// BDA-S4-FIX (m2): consumer side may fall back to the raw resources
		// decode only when there is no resolved extent because
		// bindings == nullptr or descriptor_index == UINT32_MAX. A 0x0
		// buffer_sources extent (FindBuffers nulling an invalid/oversized
		// descriptor) must NOT be resurrected via raw decode -- the
		// table_address/table_size == 0 check below then skips it. The
		// producer path above is unchanged (producer_side always allows
		// the raw decode). A consumer descriptor_index beyond
		// buffer_sources also gets no fallback and is skipped below.
		const bool allow_raw_fallback = producer_side || bindings == nullptr ||
		                                resource.descriptor_index == UINT32_MAX; // BDA-S4-FIX (m2)
		if (!resolved && allow_raw_fallback && ri < stage.resources->buffers.size()) {
			const auto& value = stage.resources->buffers[ri];
			if (value.dword_count >= 4u) {
				const auto descriptor = DecodeNativeDescriptor<ShaderBufferResource>(value);
				table_address         = descriptor.Base48();
				table_size            = descriptor.GetSize();
			}
		}
		if (table_address == 0 || table_size == 0 || resource.indirect_table_offset >= table_size) {
			continue;
		}
		const auto entries_address = table_address + resource.indirect_table_offset;
		// BDA-S4-FIX (B1): clamp examined entries to 4096 (mirror
		// dma_record_tables); without this an all-invalid/dup table of a
		// 256 MiB buffer would enumerate ~16.7M entries.
		const auto count         = std::min<uint64_t>(
		    (table_size - resource.indirect_table_offset) / sizeof(ShaderBufferResource), 4096u);
		const auto entries_bytes = count * sizeof(ShaderBufferResource);
		if (count == 0 || !GuestRange {entries_address, entries_bytes}.Valid()) continue;
		for (uint64_t first = 0; first < count;) {
			const auto chunk = std::min<uint64_t>(count - first, 64u); // 64 entries == 1 KiB
			const auto address     = entries_address + first * sizeof(ShaderBufferResource);
			const auto chunk_bytes = chunk * sizeof(ShaderBufferResource);
			// BDA-S4-FIX (M2b): per-chunk GPU-modified check over the chunk
			// extent only; a modified chunk skips just itself (the whole-
			// extent skip is gone, so clean chunks still contribute).
			if (buffer_cache.IsRegionGpuModified(address, chunk_bytes)) {
				first += chunk;
				continue;
			}
			std::array<ShaderBufferResource, 64> entries {};
			if (!LibKernel::Memory::TryReadBacking(address, entries.data(), chunk_bytes)) {
				first += chunk; // BDA-S4-FIX (m4): unreadable chunk -> next chunk, not break
				continue;
			}
			bool capped = false;
			for (uint64_t i = 0; i < chunk; ++i) {
				const auto range = IndirectWriteTables::TargetRange(entries[i]);
				if (range.size == 0) continue;
				AppendTaintRange(ranges, range.address, range.size);
				if (ranges.size() >= kTaintMaxRangesTotal) { // BDA-S4-FIX (m5)
					capped = true;
					break;
				}
			}
			if (capped) return;
			first += chunk;
		}
	}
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
static std::span<const std::pair<uint64_t, uint64_t>> ProducerRangesOfStage(RenderContext&              context,
                                                                           const ShaderStageRuntime& stage) {
	static thread_local std::vector<std::pair<uint64_t, uint64_t>> ranges;
	ranges.clear();
	if (stage.module == nullptr || stage.resources == nullptr) return ranges;
	const auto& program = stage.module->info;
	for (const auto& value: stage.resources->buffers) {
		// BDA-S4-FIX (M1): guard before DecodeNativeDescriptor (EXIT_IF on
		// <4 dwords); records with <4 dwords are skipped here (the
		// extended helper adds record-table parents' targets separately).
		if (value.dword_count < 4u) continue;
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
	AppendExtendedStageRanges(context, stage, nullptr, true, ranges);
	return ranges;
}

static std::span<const std::pair<uint64_t, uint64_t>> ConsumerRangesOf(RenderContext&              context,
                                                                       const ShaderStageRuntime& stage,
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
		AppendExtendedStageRanges(context, stage, &bindings, false, ranges);
	}
	return ranges;
}

// DEFER-REPLAY (step 1, CAPTURE-ONLY): retention of skipped producer /
// dep-blocked consumer dispatches for a future replay step. Nothing here
// executes, reads the store for replay, or calls NoteProducerReplayed.
// Gates are exact-"1" env strings, cached like other in-file gates; when
// off, call sites skip before any copy and behavior is unchanged.
// FB3C-P1: freshness-positive dep release for DispatchIndirectThreads.
// KYTY_FB3C_FRESHNESS_RELEASE (default 1; exactly "0" = legacy
// non-intersection/drift release). Window in scheduler ticks over which a
// committed authoritative GPU-write tick counts as writer evidence;
// KYTY_FB3C_FRESHNESS_WINDOW_TICKS overrides (clamped 1..2^20).
// FB3C-P2: evidence is now the EXECUTION-PROVEN tick domain only
// (LatestProvenGpuWriteTick: bitmap-drain / fence-proven registrations);
// "committed authoritative" ticks are kept queryable in BufferCache but
// no longer release this gate -- bind-time noting manufactures them.
// FB3C-P6: gate arming adds the armed latch (last tick any snapshot sampled
// a live registry; window = Fb3cFreshnessWindowTicks) and, for fb3c only,
// tick evidence is args/SRT-specific + GPU-only (uploads feed (d)
// excluded; see the DispatchIndirectThreads snapshot).
// FB3C-P9: for every other shader (and for classic DispatchIndirect) the
// evidence is an ALL-RANGE requirement over the ranges the dispatch actually
// reads (bound read sources + the args range), not the max over the set: ONE
// fresh GPU range must not release a dispatch whose other consumed range is
// unwritten (6809 e7a01e45 wedge). DMA reach-estimate windows, extended table
// targets and write-only bound sources are excluded from the requirement
// (Fb3cCollectRangeEvidence has the class rationale). The throttled
// blocked/released lines carry the per-range audit (ranges_total/required/
// with_tick/missing, min/max tick, first missing range + first K sample).
static bool Fb3cFreshnessReleaseEnabled() { // FB3C-P1
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_FB3C_FRESHNESS_RELEASE"); // FB3C-P1
		return value == nullptr || std::strcmp(value, "0") != 0; // FB3C-P1
	}(); // FB3C-P1
	return enabled; // FB3C-P1
} // FB3C-P1

static uint64_t Fb3cFreshnessWindowTicks() { // FB3C-P1
	static const uint64_t window = [] {
		const char* value = std::getenv("KYTY_FB3C_FRESHNESS_WINDOW_TICKS"); // FB3C-P1
		if (value == nullptr || value[0] == '\0') return uint64_t {4096}; // FB3C-P1
		// FB3C-P3 (MINOR-3): skip leading ASCII whitespace -- strtoull
		// skips it too, so "  -1" parsed (wrapped) while value[0]==' '
		// defeated the '-' reject below and clamped to the 2^20 max.
		const char* fb3c_value_begin = value; // FB3C-P3
		while (*fb3c_value_begin == ' ' || *fb3c_value_begin == '\t' || // FB3C-P3
		       *fb3c_value_begin == '\n' || *fb3c_value_begin == '\v' || // FB3C-P3
		       *fb3c_value_begin == '\f' || *fb3c_value_begin == '\r') { // FB3C-P3
			++fb3c_value_begin; // FB3C-P3
		} // FB3C-P3
		char*               end    = nullptr; // FB3C-P1
		const auto          parsed = std::strtoull(value, &end, 10); // FB3C-P1
		// FB3C-P2 (MINOR env): reject negatives explicitly (strtoull("-1")
		// wraps to UINT64_MAX and would silently clamp to the 2^20 max)
		// and log-and-default on any garbage, mirroring the in-file
		// DeferredReplay* parsers below (~:1705) and the '-' reject in
		// PipelineCache::DeferredDrainBudget (pipelineCache.cpp:5543).
		// parsed==0 also defaults (a zero window would block every
		// non-dep-blocked dispatch under a live registry).
		// FB3C-P3 (MINOR-3): '-' and empty-after-skip are tested at the
		// whitespace-skipped begin (empty-after-skip = garbage -> the
		// same log-and-default, not the silent empty-string return).
		if (end == value || *end != '\0' || *fb3c_value_begin == '-' || // FB3C-P2; FB3C-P3 (MINOR-3)
		    *fb3c_value_begin == '\0' || parsed == 0) { // FB3C-P3 (MINOR-3)
			LOGF("[fb3c-freshness] ignoring invalid KYTY_FB3C_FRESHNESS_WINDOW_TICKS=%s (expected 1..1048576), using 4096\n", // FB3C-P2
			     value); // FB3C-P2
			return uint64_t {4096}; // FB3C-P2
		} // FB3C-P2
		return std::min<uint64_t>(std::max<uint64_t>(parsed, 1), uint64_t {1} << 20u); // FB3C-P1 (clamp kept, FB3C-P2)
	}(); // FB3C-P1
	return window; // FB3C-P1
} // FB3C-P1

static bool DeferredReplayEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DEFERRED_REPLAY");
		return value != nullptr && std::strcmp(value, "1") == 0;
	}();
	return enabled;
}

static bool DeferredReplayConsumersEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DEFERRED_REPLAY_CONSUMERS");
		return value != nullptr && std::strcmp(value, "1") == 0;
	}();
	return enabled;
}

static bool DeferredReplayCaptureEnabledFor(RetainedDispatchKind kind) {
	if (!DeferredReplayEnabled()) return false;
	if (kind == RetainedDispatchKind::ConsumerIndirectThreads ||
	    kind == RetainedDispatchKind::ConsumerIndirect) {
		return DeferredReplayConsumersEnabled();
	}
	return true;
}

static size_t DeferredReplayMaxRecords() {
	static const size_t cap = [] {
		const char* value = std::getenv("KYTY_DEFERRED_REPLAY_MAX_RECORDS");
		if (value == nullptr || value[0] == '\0') return size_t {1024};
		char*               end    = nullptr;
		const auto          parsed = std::strtoull(value, &end, 10);
		if (end == value || *end != '\0') {
			LOGF("[kyty-defer-replay] ignoring invalid KYTY_DEFERRED_REPLAY_MAX_RECORDS=%s (expected 16..65536), using 1024\n",
			     value);
			return size_t {1024};
		}
		return static_cast<size_t>(std::clamp<unsigned long long>(parsed, 16, 65536));
	}();
	return cap;
}

static uint64_t DeferredReplayMaxBytes() {
	static const uint64_t cap = [] {
		constexpr uint64_t default_cap = uint64_t {32} << 20u;
		const char*        value       = std::getenv("KYTY_DEFERRED_REPLAY_MAX_BYTES");
		if (value == nullptr || value[0] == '\0') return default_cap;
		char*               end    = nullptr;
		const auto          parsed = std::strtoull(value, &end, 10);
		if (end == value || *end != '\0') {
			LOGF("[kyty-defer-replay] ignoring invalid KYTY_DEFERRED_REPLAY_MAX_BYTES=%s, using %llu\n",
			     value, static_cast<unsigned long long>(default_cap));
			return default_cap;
		}
		// Floor at the per-record reject (64 KiB) so a tiny env value cannot
		// silently retain nothing; no upper clamp (records cap still binds).
		return std::max<uint64_t>(static_cast<uint64_t>(parsed), uint64_t {64} << 10u);
	}();
	return cap;
}

// DEFER-REPLAY2: replay budget per pass (default 8, clamp 0..64; 0 =
// capture-only, the step-1 validation mode: pass hook inert).
static size_t DeferredReplayBudget() {
	static const size_t budget = [] {
		const char* value = std::getenv("KYTY_DEFERRED_REPLAY_BUDGET");
		if (value == nullptr || value[0] == '\0') return size_t {8};
		char*               end    = nullptr;
		const auto          parsed = std::strtoull(value, &end, 10);
		if (end == value || *end != '\0') {
			LOGF("[kyty-defer-replay] ignoring invalid KYTY_DEFERRED_REPLAY_BUDGET=%s (expected 0..64), using 8\n",
			     value);
			return size_t {8};
		}
		return static_cast<size_t>(std::clamp<unsigned long long>(parsed, 0, 64));
	}();
	return budget;
}

// DEFER-REPLAY2: retained-record TTL in frames (default 64; 0 expires
// every record older than its capture frame at the next pass).
static uint64_t DeferredReplayMaxAgeFrames() {
	static const uint64_t max_age = [] {
		const char* value = std::getenv("KYTY_DEFERRED_REPLAY_MAX_AGE_FRAMES");
		if (value == nullptr || value[0] == '\0') return uint64_t {64};
		char*               end    = nullptr;
		const auto          parsed = std::strtoull(value, &end, 10);
		if (end == value || *end != '\0') {
			LOGF("[kyty-defer-replay] ignoring invalid KYTY_DEFERRED_REPLAY_MAX_AGE_FRAMES=%s, using 64\n",
			     value);
			return uint64_t {64};
		}
		return static_cast<uint64_t>(std::clamp<unsigned long long>(parsed, 0, 1000000));
	}();
	return max_age;
}

static const char* DeferredReplayKindName(RetainedDispatchKind kind) {
	switch (kind) {
		case RetainedDispatchKind::ProducerDirect: return "producer-direct";
		case RetainedDispatchKind::ProducerIndirectThreads: return "producer-indirect-threads";
		case RetainedDispatchKind::ProducerIndirect: return "producer-indirect";
		case RetainedDispatchKind::ConsumerIndirectThreads: return "consumer-indirect-threads";
		case RetainedDispatchKind::ConsumerIndirect: return "consumer-indirect";
	}
	return "unknown";
}

// DEFER3-FIX (MINOR-1): pair hasher for the confirmed-key set (no
// std::hash specialization for std::pair in the stdlib headers used here).
struct DeferredConfirmedKeyHash { // DEFER3-FIX (MINOR-1)
	[[nodiscard]] size_t operator()(const std::pair<uint64_t, uint64_t>& key) const noexcept {
		uint64_t combined = key.first * 0x9e3779b97f4a7c15ull;
		combined ^= key.second + 0x9e3779b97f4a7c15ull + (combined << 6u) + (combined >> 2u);
		return static_cast<size_t>(combined);
	}
};

// DEFER-REPLAY counters + flood-brake state (function-local statics;
// execute-thread only, like the store itself). bytes_live is maintained
// incrementally (add on push, subtract the stored est_bytes on per-key FIFO
// eviction) and cross-checks against the deque contents.
struct DeferredReplayCounters {
	std::atomic<uint64_t> captured {0};
	std::atomic<uint64_t> deduped {0};
	std::atomic<uint64_t> capped {0};
	std::atomic<uint64_t> sampled_off {0};
	std::atomic<uint64_t> evicted {0};
	std::atomic<uint64_t> bytes_live {0};
	std::atomic<uint64_t> seq {0};
	std::atomic<uint64_t> logged {0};
	uint64_t              flood_frame = UINT64_MAX;
	uint64_t              flood_count = 0;
	// DEFER-REPLAY2 outcome counters (producer execution only).
	std::atomic<uint64_t> replayed {0};
	std::atomic<uint64_t> dropped_validation {0};
	std::atomic<uint64_t> requeued {0};
	std::atomic<uint64_t> expired {0};
	std::atomic<uint64_t> orphaned {0};
	std::atomic<uint64_t> tainted {0}; // DEFER-PASS-FIX2 (MAJOR-3): recorded producer executions with inputs_tainted (confirmation suppressed post-tail)
	std::atomic<uint64_t> live_match_dropped {0};
	// DEFER-REPLAY3 outcome counters (consumer execution).
	std::atomic<uint64_t> consumer_replayed {0};
	std::atomic<uint64_t> consumer_deps_satisfied {0};
	std::atomic<uint64_t> consumer_dep_expired {0};
	// DEFER-REPLAY3 latch progress: (hash,module) keys whose group was
	// replayed-confirmed via NoteProducerReplayed success (erased>0) in
	// this process. Execute-thread only, like the store. A consumer's
	// deps_satisfied latch is set when ALL its blocked_by keys appear
	// here AND no producer records for those keys remain in the store;
	// the store check guards against a stale entry from an earlier
	// skip/replay cycle of the same key.
	// DEFER3-FIX (B1/MINOR-1) + DEFER3-FIX2 (MAJOR-1/2): entries are no
	// longer never-removed. A (producer or consumer) (re)capture attempt
	// for a key erases it (MaybeRetainDispatch top, before flood/cap
	// refusals), as do the unconditional !compiled/taint registrations
	// (DEFER3-FIX2 MAJOR-2), a latched consumer re-checks
	// membership at execution time, and the set is hard-capped (flush on
	// overflow in DeferredKeyConfirm below). The store/seq checks remain
	// as defense-in-depth (see the pass latch comment).
	std::unordered_set<std::pair<uint64_t, uint64_t>, DeferredConfirmedKeyHash>
	    confirmed_producer_keys; // DEFER3-FIX (MINOR-1): was vector (find-guarded pushes)
};

static DeferredReplayCounters& DeferredReplayStats() {
	static DeferredReplayCounters counters;
	return counters;
}

// DEFER3-FIX (MINOR-1): confirmed-set hard cap. 4096 matches the default
// of PipelineCache::DeferredProducerCapacity() (KYTY_DEFERRED_PRODUCER_MAX_ENTRIES,
// default 4096 in pipelineCache.cpp); that accessor is declared in
// PipelineCache's private section (pipelineCache.h, private from line
// ~1162) with no RenderExecutor friend, so it is not callable from this TU
// and cannot be used without editing pipelineCache.h (outside this
// workstream's ownership) -- hence the matching in-file constant.
static constexpr size_t DeferredConfirmedKeysCap = 4096; // DEFER3-FIX (MINOR-1)

// DEFER3-FIX (MINOR-1): membership test (set contains; the pass-local
// key_confirmed lambda forwards here).
[[nodiscard]] static bool DeferredKeyConfirmed(const DeferredReplayCounters& counters, uint64_t hash,
                                               uint64_t module_id) {
	return counters.confirmed_producer_keys.contains(std::pair {hash, module_id});
}

// DEFER3-FIX (MINOR-1): find-guarded insert semantics preserved (existing
// key = no-op). Overflow flushes the whole set before inserting the new
// key: safe direction (latched/unlatched consumers dep-expire or block at
// the B1(b) re-check until the key re-confirms), and the size stays
// <= DeferredConfirmedKeysCap after every insert.
static void DeferredKeyConfirm(DeferredReplayCounters& counters, uint64_t hash, uint64_t module_id) {
	auto& keys = counters.confirmed_producer_keys;
	const std::pair key {hash, module_id};
	if (keys.contains(key)) return;
	if (keys.size() >= DeferredConfirmedKeysCap) keys.clear(); // DEFER3-FIX (MINOR-1): cap flush
	keys.insert(key);
}

// DEFER3-FIX (B1a) + DEFER3-FIX2 (MAJOR-1/2): erase a key's confirmation
// (any-kind (re)capture, or an unconditional !compiled/taint registration).
static void DeferredKeyInvalidate(DeferredReplayCounters& counters, uint64_t hash, uint64_t module_id) {
	counters.confirmed_producer_keys.erase(std::pair {hash, module_id});
}

// DEFER1-FIX (M1): ONE shared signature function for capture
// (MaybeRetainDispatch dedup) and live-match (DeferredReplayLiveMatchDrop);
// the formerly duplicated step-1 inline FNV block is deleted. In-memory
// only (never persisted), so extending the mix invalidates nothing on
// disk. cs_regs may be nullptr (mixes a 0 present-flag); capture passes
// the real register snapshot. Mix order is internal to this function only.
static uint64_t DeferredReplayComputeSig(RetainedDispatchKind                              kind,
                                         uint64_t                                          shader_hash,
                                         uint64_t                                          module_id,
                                         const ShaderRecompiler::IR::ResourceSnapshot&       snapshot,
                                         const ShaderComputeInputInfo&                       input_info,
                                         const HW::ComputeShaderInfo*                        cs_regs,
                                         const std::array<uint32_t, 3>&                    groups,
                                         uint32_t                                          mode,
                                         uint64_t                                          args_addr,
                                         const vk::DispatchIndirectCommand&                cpu_args_words,
                                         std::span<const std::pair<uint64_t, uint64_t>>      dep_ranges,
                                         std::span<const std::pair<uint64_t, uint64_t>>      blocked_by) {
	uint64_t sig = 14695981039346656037ull;
	const auto mix64 = [&sig](uint64_t value) {
		for (uint32_t byte = 0; byte < 8u; ++byte) {
			sig ^= (value >> (byte * 8u)) & 0xffu;
			sig *= 1099511628211ull;
		}
	};
	const auto mix32 = [&mix64](uint32_t value) { mix64(static_cast<uint64_t>(value)); };
	const auto mix_words = [&mix32](const std::vector<uint32_t>& words) {
		mix32(static_cast<uint32_t>(words.size()));
		for (const uint32_t word: words) mix32(word);
	};
	const auto mix_descriptors = [&mix32](const std::vector<ShaderRecompiler::IR::DescriptorValue>& values) {
		mix32(static_cast<uint32_t>(values.size()));
		for (const auto& value: values) {
			mix32(value.dword_count);
			// DEFER1-FIX (M1): ALL 8 dwords, not just dword_count of them.
			for (uint32_t index = 0; index < 8u; ++index) mix32(value.dwords[index]);
		}
	};
	const auto mix_ranges = [&mix64](std::span<const std::pair<uint64_t, uint64_t>> ranges) {
		mix64(static_cast<uint64_t>(ranges.size()));
		for (const auto& [first, last]: ranges) {
			mix64(first);
			mix64(last);
		}
	};
	mix64(shader_hash);
	mix64(module_id);
	mix64(static_cast<uint64_t>(kind));
	mix32(mode);
	mix64(args_addr);
	mix32(cpu_args_words.x);
	mix32(cpu_args_words.y);
	mix32(cpu_args_words.z);
	for (const uint32_t group: groups) mix32(group);
	mix_descriptors(snapshot.buffers);
	mix_descriptors(snapshot.images);
	mix_descriptors(snapshot.samplers);
	mix_words(snapshot.graphics_image_banks);
	mix_words(snapshot.flattened_srt);
	mix_words(snapshot.user_data);
	mix64(static_cast<uint64_t>(snapshot.specialization_reads.size()));
	for (const auto& [read_addr, read_size]: snapshot.specialization_reads) {
		mix64(read_addr);
		mix64(read_size);
	}
	mix64(static_cast<uint64_t>(snapshot.image_tables.size()));
	for (const auto& table: snapshot.image_tables) { // DEFER1-FIX2 (MINOR-3)
		mix32(table != nullptr ? 1u : 0u); // DEFER1-FIX2 (MINOR-3): present flag (null vs all-zero pointee)
		mix64(table != nullptr ? table->slots_id : 0);
		mix64(table != nullptr ? table->base : 0);
		mix64(table != nullptr ? table->size : 0);
		mix32(table != nullptr ? table->offset : 0); // DEFER1-FIX2 (MINOR-3)
		mix32(table != nullptr ? table->entry_mask : 0); // DEFER1-FIX2 (MINOR-3)
		mix32(table != nullptr && table->r128 ? 1u : 0u); // DEFER1-FIX2 (MINOR-3)
		// DEFER1-FIX2 (MINOR-3): bounded raw-content hash -- the full raw
		// vector is mixed only up to its size word plus the first 64 words
		// (raw can be large; slots_id/size still distinguish beyond the cap).
		mix64(table != nullptr ? static_cast<uint64_t>(table->raw.size()) : 0);
		if (table != nullptr) {
			const size_t raw_words = std::min<size_t>(table->raw.size(), 64);
			for (size_t index = 0; index < raw_words; ++index) mix32(table->raw[index]);
		}
	}
	// DEFER1-FIX (M1): extended uniform_fill coverage.
	mix32(static_cast<uint32_t>(snapshot.uniform_fill.kind));
	mix32(snapshot.uniform_fill.resource);
	for (const uint32_t stride: snapshot.uniform_fill.group_stride) mix32(stride);
	mix32(snapshot.uniform_fill.words);
	mix32(snapshot.uniform_fill.value);
	mix32(snapshot.uniform_fill.bounded_elements);
	mix32(snapshot.uniform_fill.pattern_elements);
	mix32(snapshot.uniform_fill.source);
	// DEFER1-FIX (M1): gpu_flat_loads coverage.
	mix64(static_cast<uint64_t>(snapshot.gpu_flat_loads.size()));
	for (const auto& load: snapshot.gpu_flat_loads) {
		mix64(load.address);
		mix32(load.slot);
		mix32(load.count);
	}
	// DEFER1-FIX (M1): input_info coverage. threads_num/tg_size_en/
	// workgroup_register mirror cs_regs num_thread/tg_size_en/user_sgpr
	// (ShaderGetStaticInputInfoCS) and are available at BOTH capture and
	// live-match, so they are the genuine live-match component.
	for (const uint32_t value: input_info.dispatch_threads_num) mix32(value);
	for (const uint32_t value: input_info.threads_num) mix32(value);
	mix32(input_info.workgroup_register);
	mix32(input_info.async_compute ? 1u : 0u);
	mix32(input_info.tg_size_en ? 1u : 0u);
	for (const bool flag: input_info.group_id) mix32(flag ? 1u : 0u);
	mix32(input_info.dispatch_thread_dimensions ? 1u : 0u);
	mix32(input_info.dispatch_indirect_threads ? 1u : 0u);
	// DEFER1-FIX (M1): cs_regs coverage (data_addr, user sgpr, num_thread,
	// tg_size_en, sgpr words). DEFER-REPLAY3: at live-match the caller now
	// passes the LIVE dispatch's cs_regs (widened declaration), so these
	// components are genuine live-vs-captured there too; (kind, hash,
	// module) equality is still required before comparison.
	// DEFER1-FIX2 (MINOR-2): remaining scalar CsStageRegisters fields are
	// now mixed too, so cs_regs coverage is full for every scalar field of
	// HW::CsStageRegisters (hardwareContext.h, read-only): data_addr,
	// num_thread_x/y/z, vgprs, priority, float_mode, dx10_clamp,
	// debug_mode, ieee_mode, require_forward_progress, fp16_overflow,
	// threadgroup_configuration, wave_size, scratch_en, user_sgpr,
	// tgid_x/y/z_en, tg_size_en, tidig_comp_cnt, lds_size, shared_vgprs.
	// Narrower-than-u32 fields widen to u32 (bools as 1/0); nothing omitted.
	mix32(cs_regs != nullptr ? 1u : 0u);
	if (cs_regs != nullptr) {
		const auto& regs = cs_regs->cs_regs; // DEFER1-FIX2 (MINOR-2)
		mix64(regs.data_addr);
		mix32(regs.num_thread_x);
		mix32(regs.num_thread_y);
		mix32(regs.num_thread_z);
		mix32(regs.vgprs); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.priority); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.float_mode); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.dx10_clamp ? 1u : 0u); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.debug_mode ? 1u : 0u); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.ieee_mode ? 1u : 0u); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.require_forward_progress ? 1u : 0u); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.fp16_overflow ? 1u : 0u); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.threadgroup_configuration ? 1u : 0u); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.wave_size); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.scratch_en ? 1u : 0u); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.user_sgpr);
		mix32(regs.tgid_x_en ? 1u : 0u); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.tgid_y_en ? 1u : 0u); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.tgid_z_en ? 1u : 0u); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.tg_size_en ? 1u : 0u);
		mix32(regs.tidig_comp_cnt); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.lds_size); // DEFER1-FIX2 (MINOR-2)
		mix32(regs.shared_vgprs); // DEFER1-FIX2 (MINOR-2)
		for (const uint32_t word: cs_regs->cs_user_sgpr.value) mix32(word);
	}
	// DEFER1-FIX (M1): consumer dependency coverage (hash pairs).
	mix_ranges(dep_ranges);
	mix_ranges(blocked_by);
	return sig;
}

// DEFER-REPLAY capture helper. Key = (kind, shader_hash, module_id).
// Order: gate -> flood brake -> per-record size reject -> sig/dedup ->
// global caps -> deep copy (build in a local) -> per-key FIFO (cap 4)
// eviction -> emplace. (DEFER1-FIX: global caps moved BEFORE the FIFO so
// a refusal never has evicted. DEFER1-FIX3: the FIFO now runs only after
// the build succeeds, immediately before emplace, so a build throw
// evicts nothing; see the build comment below.) The global-cap rule is
// refusal-only in v1 (documented deviation from spec section 1 evict-oldest-
// non-ready): PipelineCache has no side-effect-free ReadyToReplay accessor
// (HasDeferredProducer is the tick-advancing WantDeferredCompute and does
// not expose state; TakeReadyDeferredProducers has grant side effects), so
// no non-ready victim can be identified cheaply. Refusals are counted.
static void MaybeRetainDispatch(std::deque<RetainedDispatch>&              store,
                                RetainedDispatchKind                      kind,
                                const ShaderComputeInputInfo&             input_info,
                                const HW::ComputeShaderInfo&              cs_regs,
                                const std::array<uint32_t, 3>&            groups,
                                uint32_t                                  mode,
                                uint64_t                                  args_addr,
                                bool                                      cpu_args,
                                const vk::DispatchIndirectCommand&        cpu_args_words,
                                bool                                      fell_back,
                                std::span<const std::pair<uint64_t, uint64_t>> dep_ranges,
                                std::span<const std::pair<uint64_t, uint64_t>> blocked_by,
                                uint64_t                                  capture_tick,
                                uint64_t                                  capture_frame) {
	// DEFER-REPLAY: gate first -- when off, zero copies, zero behavior change.
	if (!DeferredReplayCaptureEnabledFor(kind)) return;
	if (input_info.stage.module == nullptr || input_info.stage.resources == nullptr) return;
	auto& counters = DeferredReplayStats();

	// DEFER3-FIX (B1a) + DEFER3-FIX2 (MAJOR-1): invalidate this record's
	// OWN key on ANY capture attempt (producer AND consumer kinds),
	// before the flood brake / per-record reject / dedup / global-cap
	// refusals below can return. Correct even when retention is then
	// refused: every producer capture call site (DispatchDirect /
	// DispatchIndirectThreads / DispatchIndirect, the !compiled
	// branches) calls NoteProducerSkipped for this key unconditionally
	// after MaybeRetainDispatch returns, so the key really was
	// re-skipped and a gen-1 confirmation is stale for gen-2 data.
	// Consumer-kind capture invalidates its OWN key (downstream latch
	// freshness: a key confirmed by an earlier producer/consumer-group
	// confirmation must not latch consumers blocked by a newly captured
	// consumer record of that same key), NOT its blocked_by producer
	// keys -- those are invalidated only by their own producer recapture
	// (here, producer kinds) or the MAJOR-2 registration/taint sites.
	// (The capture-enabled gate above is the same predicate every call
	// site checks before calling, so a gated-off attempt never reaches
	// here -- and with the global replay gate off no confirmation can be
	// consumed either.) The key is read from the module here because
	// shader_hash/module_id locals are only computed after the flood
	// brake below; consumer capture sites pass the same
	// input_info.stage.module source as producer sites (verified).
	DeferredKeyInvalidate(counters, input_info.stage.module->info.shader_hash,
	                      input_info.stage.module->id); // DEFER3-FIX2 (MAJOR-1)

	// DEFER-REPLAY flood brake (spec section 5): sampled_off past
	// records_cap/4 capture attempts in one frame, before any deep copy.
	if (capture_frame != counters.flood_frame) {
		counters.flood_frame = capture_frame;
		counters.flood_count = 0;
	}
	if (counters.flood_count++ >= static_cast<uint64_t>(DeferredReplayMaxRecords()) / 4u) {
		counters.sampled_off.fetch_add(1, std::memory_order_relaxed);
		return;
	}

	const auto&  snapshot     = *input_info.stage.resources;
	const uint64_t shader_hash = input_info.stage.module->info.shader_hash;
	const uint64_t module_id   = input_info.stage.module->id;

	// DEFER-REPLAY estimated retained bytes, from the SOURCE snapshot (no
	// copy yet): struct/input/cs_regs overhead plus every owned vector.
	// image_tables elements are shared_ptr<const> pointees: counted below
	// per record even though the pointee is shared with the source snapshot
	// (DEFER1-FIX M2), which only overcounts -- the safe direction.
	// Saturating adds keep a hostile vector size in the capped bucket
	// instead of wrapping.
	uint64_t est_bytes = sizeof(RetainedDispatch) + sizeof(ShaderComputeInputInfo) +
	                     sizeof(HW::ComputeShaderInfo) + 256;
	const auto add_bytes = [&est_bytes](uint64_t add) {
		est_bytes = add > UINT64_MAX - est_bytes ? UINT64_MAX : est_bytes + add;
	};
	const auto add_vector = [&add_bytes](size_t count, size_t elem_size) {
		add_bytes(static_cast<uint64_t>(count) * static_cast<uint64_t>(elem_size));
	};
	// DEFER1-FIX2 (MINOR-4): capacity() (not size()) for every snapshot
	// vector read here, so spare allocation in the source is not
	// undercounted; saturating adds unchanged. dep_ranges/blocked_by are
	// spans (no capacity_) -- size() stays for those two.
	add_vector(snapshot.buffers.capacity(), sizeof(ShaderRecompiler::IR::DescriptorValue)); // DEFER1-FIX2 (MINOR-4)
	add_vector(snapshot.images.capacity(), sizeof(ShaderRecompiler::IR::DescriptorValue)); // DEFER1-FIX2 (MINOR-4)
	add_vector(snapshot.samplers.capacity(), sizeof(ShaderRecompiler::IR::DescriptorValue)); // DEFER1-FIX2 (MINOR-4)
	add_vector(snapshot.graphics_image_banks.capacity(), sizeof(uint32_t)); // DEFER1-FIX2 (MINOR-4)
	add_vector(snapshot.flattened_srt.capacity(), sizeof(uint32_t)); // DEFER1-FIX2 (MINOR-4)
	add_vector(snapshot.image_tables.capacity(), sizeof(ShaderRecompiler::IR::ImageTableSnapshotPtr)); // DEFER1-FIX2 (MINOR-4)
	// DEFER1-FIX (M2): image_tables pointee bytes (raw + slots + mapping)
	// per non-null table. Pointees are shared with the source snapshot and
	// with other records captured from it; per-record counting overcounts
	// shared pointees -- acceptable/safe (caps refuse earlier).
	// DEFER1-FIX2 (MINOR-4): plus sizeof(ImageTableSnapshot) per non-null
	// table and capacity() for raw/slots/mapping.
	for (const auto& table: snapshot.image_tables) {
		if (table == nullptr) continue;
		add_bytes(sizeof(ShaderRecompiler::IR::ImageTableSnapshot)); // DEFER1-FIX2 (MINOR-4)
		add_bytes(static_cast<uint64_t>(table->raw.capacity()) * sizeof(uint32_t)); // DEFER1-FIX2 (MINOR-4)
		add_vector(table->slots.capacity(), sizeof(ShaderRecompiler::IR::DescriptorValue)); // DEFER1-FIX2 (MINOR-4)
		add_bytes(static_cast<uint64_t>(table->mapping.capacity()) * sizeof(uint32_t)); // DEFER1-FIX2 (MINOR-4)
	}
	add_vector(snapshot.user_data.capacity(), sizeof(uint32_t)); // DEFER1-FIX2 (MINOR-4)
	add_vector(snapshot.specialization_reads.capacity(), sizeof(std::pair<uint64_t, uint64_t>)); // DEFER1-FIX2 (MINOR-4)
	add_vector(snapshot.gpu_flat_loads.capacity(), sizeof(ShaderRecompiler::IR::GpuFlatLoad)); // DEFER1-FIX2 (MINOR-4)
	add_vector(dep_ranges.size(), sizeof(std::pair<uint64_t, uint64_t>));
	add_vector(blocked_by.size(), sizeof(std::pair<uint64_t, uint64_t>));
	constexpr uint64_t per_record_reject = uint64_t {64} << 10u;
	if (est_bytes > per_record_reject) {
		counters.capped.fetch_add(1, std::memory_order_relaxed);
		return;
	}

	// DEFER1-FIX (M1): shared signature (see DeferredReplayComputeSig);
	// reads the SOURCE snapshot/input_info/cs_regs before any copy.
	const uint64_t sig = DeferredReplayComputeSig(kind, shader_hash, module_id, snapshot, input_info,
	                                              &cs_regs, groups, mode, args_addr, cpu_args_words,
	                                              dep_ranges, blocked_by);

	const auto same_key = [kind, shader_hash, module_id](const RetainedDispatch& entry) {
		return entry.kind == kind && entry.shader_hash == shader_hash && entry.module_id == module_id;
	};
	for (const auto& entry: store) {
		if (same_key(entry) && entry.sig_hash == sig) {
			counters.deduped.fetch_add(1, std::memory_order_relaxed);
			return;
		}
	}

	// DEFER1-FIX (evict-then-refuse): global caps BEFORE per-key FIFO
	// eviction, so a refusal never has evicted (previously the FIFO ran
	// first and a capped capture still destroyed this key's oldest
	// record). Accepted consequence: at the global cap a capture that
	// same-key eviction would have made room for now refuses instead.
	// DEFER-REPLAY global caps (refusal-only v1, see header comment above).
	const uint64_t live_bytes  = counters.bytes_live.load(std::memory_order_relaxed);
	const uint64_t max_bytes   = DeferredReplayMaxBytes();
	if (store.size() >= DeferredReplayMaxRecords() || live_bytes >= max_bytes ||
	    est_bytes > max_bytes - live_bytes) {
		counters.capped.fetch_add(1, std::memory_order_relaxed);
		return;
	}

	// DEFER1-FIX3: per-key FIFO eviction moved to immediately before
	// store.emplace_back below (after the local record is fully built),
	// so a build-phase throw leaves `store` untouched. See the build
	// comment below for the residual emplace-throw note.

	// DEFER1-FIX (B1): snapshot lives in a heap pointee, NOT in the deque
	// element (deque erase/move relocates elements; &record.snapshot
	// would dangle). stage.resources -> record.snapshot.get() is the
	// invariant and stays valid across later push_back/erase. dep/blocked
	// spans are copied here, before callers recompute any thread_local
	// range vectors. DEFER1-FIX (M3): thread_groups sentinel -- for the
	// indirect kinds {0,0,0} means "grid in the guest args buffer at
	// args_addr" (see capture sites); replay must re-read that buffer,
	// never dispatch on captured zeros. ProducerDirect carries the real
	// grid here.
	// DEFER1-FIX2 (MINOR-1) + DEFER1-FIX3: build-then-emplace, with the
	// per-key FIFO eviction now immediately before the emplace (below).
	// The record is fully built in a local first (make_shared snapshot,
	// input_info copy + repoint, sig, dep/blocked assigns); a throw
	// anywhere in the build therefore leaves `store`, bytes_live,
	// captured and evicted untouched -- no same-key record is evicted
	// yet (previously, pre-DEFER1-FIX3, the FIFO ran before the build,
	// so a build throw permanently lost the evicted oldest record; and
	// pre-DEFER1-FIX2 a throw after store.emplace_back() left a phantom
	// default record in the deque with no bytes credited). seq choice
	// unchanged (DEFER1-FIX2): fetch_add is taken at the emplace moment,
	// into the local, immediately before the eviction+emplace below -- a
	// throw during the build consumes no seq, and inserted seqs stay
	// strictly increasing in insertion order (a throw from emplace_back
	// itself may waste one seq value, leaving a gap, never a duplicate
	// or a decrease).
	// Residual (DEFER1-FIX3): eviction and emplace are adjacent -- if
	// emplace_back throws AFTER eviction, the eviction is already
	// applied and is not rolled back, even though emplace itself is
	// strong-guarantee for deque push_back-like ops (the element is
	// constructed in a freshly allocated node before that node is
	// linked into the map, linking is pointer-only, so a throwing
	// allocation/construction discards the node and leaves the deque
	// itself unchanged). Accounting stays consistent in that case:
	// evicted bytes are debited from bytes_live and nothing is credited
	// (bytes_live/captured for the new record are credited only after
	// emplace succeeds), so bytes_live still equals the sum of live
	// records' est_bytes. Build-throw: store untouched. Emplace-throw:
	// eviction may have been applied, but accounting is never corrupted.
	RetainedDispatch record {}; // DEFER1-FIX2 (MINOR-1)
	record.kind                = kind;
	record.shader_hash         = shader_hash;
	record.module_id           = module_id;
	record.capture_tick        = capture_tick;
	record.capture_frame       = capture_frame;
	record.sig_hash            = sig;
	record.module              = input_info.stage.module;
	record.snapshot            = std::make_shared<const ShaderRecompiler::IR::ResourceSnapshot>(snapshot); // DEFER1-FIX (B1)
	record.input_info          = input_info;
	record.input_info.stage.resources = record.snapshot.get(); // DEFER1-FIX (B1)
	record.cs_regs             = cs_regs;
	record.thread_groups       = groups;
	record.mode                = mode;
	record.args_addr           = args_addr;
	record.cpu_args            = cpu_args;
	record.cpu_args_words      = cpu_args_words;
	record.fell_back           = fell_back;
	record.dep_ranges.assign(dep_ranges.begin(), dep_ranges.end());
	record.blocked_by.assign(blocked_by.begin(), blocked_by.end());
	record.attempts            = 0;
	record.est_bytes           = est_bytes;
	record.seq                 = counters.seq.fetch_add(1, std::memory_order_relaxed) + 1; // DEFER1-FIX2 (MINOR-1)
	const uint64_t inserted_seq = record.seq; // DEFER1-FIX2 (MINOR-1): stable log source after the move
	// DEFER1-FIX3: per-key FIFO eviction (cap 4), moved here from before
	// the build. Dedup and global-cap checks above are read-only and
	// already ran before the build, and every call site holds
	// m_context.GetMutex() (store single-threaded), so evicting only
	// now -- immediately before the imminent emplace makes room for it
	// -- preserves semantics while ensuring a build-phase throw above
	// left `store` untouched. bytes_live debit here pairs with the
	// credit after a successful emplace; see the residual emplace-throw
	// note in the build comment above.
	size_t key_count = 0; // DEFER1-FIX3
	for (const auto& entry: store) { // DEFER1-FIX3
		if (same_key(entry)) key_count++; // DEFER1-FIX3
	} // DEFER1-FIX3
	while (key_count >= 4) { // DEFER1-FIX3
		const auto oldest = std::find_if(store.begin(), store.end(), same_key); // DEFER1-FIX3
		if (oldest == store.end()) break; // DEFER1-FIX3
		counters.bytes_live.fetch_sub(oldest->est_bytes, std::memory_order_relaxed); // DEFER1-FIX3
		store.erase(oldest); // DEFER1-FIX3
		counters.evicted.fetch_add(1, std::memory_order_relaxed); // DEFER1-FIX3
		key_count--; // DEFER1-FIX3
	} // DEFER1-FIX3
	store.emplace_back(std::move(record)); // DEFER1-FIX2 (MINOR-1) + DEFER1-FIX3: last step, immediately after eviction; see notes above
	counters.captured.fetch_add(1, std::memory_order_relaxed); // DEFER1-FIX2 (MINOR-1): credited only after emplace
	counters.bytes_live.fetch_add(est_bytes, std::memory_order_relaxed); // DEFER1-FIX2 (MINOR-1)
	if (counters.logged.fetch_add(1, std::memory_order_relaxed) < 32) {
		LOGF("[kyty-defer-replay] captured kind=%s shader=0x%016llx module=0x%016llx seq=%llu "
		     "sig=0x%016llx tick=%llu frame=%llu groups=%ux%ux%u mode=0x%08x args_addr=0x%016llx "
		     "cpu_args=%d fell_back=%d dep_ranges=%zu blocked_by=%zu est_bytes=%llu live_records=%zu "
		     "live_bytes=%llu captured=%llu deduped=%llu capped=%llu sampled_off=%llu evicted=%llu\n",
		     DeferredReplayKindName(kind), static_cast<unsigned long long>(shader_hash),
		     static_cast<unsigned long long>(module_id),
		     static_cast<unsigned long long>(inserted_seq), static_cast<unsigned long long>(sig), // DEFER1-FIX2 (MINOR-1)
		     static_cast<unsigned long long>(capture_tick),
		     static_cast<unsigned long long>(capture_frame), groups[0], groups[1], groups[2], mode,
		     static_cast<unsigned long long>(args_addr), cpu_args ? 1 : 0, fell_back ? 1 : 0,
		     dep_ranges.size(), blocked_by.size(), static_cast<unsigned long long>(est_bytes),
		     store.size(),
		     static_cast<unsigned long long>(counters.bytes_live.load(std::memory_order_relaxed)),
		     static_cast<unsigned long long>(counters.captured.load(std::memory_order_relaxed)),
		     static_cast<unsigned long long>(counters.deduped.load(std::memory_order_relaxed)),
		     static_cast<unsigned long long>(counters.capped.load(std::memory_order_relaxed)),
		     static_cast<unsigned long long>(counters.sampled_off.load(std::memory_order_relaxed)),
		     static_cast<unsigned long long>(counters.evicted.load(std::memory_order_relaxed)));
	}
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

// COMPARE-RELOCATE: post a shadow-compare body for execution on the GPU
// execution thread between GpuOperations (GuestGpu::PostUrgentCommand,
// drained by GuestGpu::ExecutionThread after the current operation's
// Execute returns and before the next operation starts), instead of
// CommandScheduler::DeferHostOperation (RunOperation, where BUFFER-GUARD
// early-outs every DownloadMemorySync, so compared stayed 0 forever).
// The literal PM4 EmitCallback route is not usable from these record
// sites: EmitCallback is CommandProcessor-private and, in pipelined
// mode, may only be produced by the CP thread (m_operations is SPSC);
// these sites run inside CommandProcessor::Execute on the execution
// thread, so emitting there would violate the SPSC producer contract
// (and, non-pipelined, would execute inline before the guest dispatch
// is even recorded). PostUrgentCommand lands on the same execution
// thread at the next operation boundary -- after this dispatch op,
// guest dispatch included, has finished recording -- which is exactly
// the stream position an EmitCallback packet emitted here would get.
// Payloads move into a UniqueFunction (heap-erased, no triviality or
// size constraint, unlike CommandStream::Record), so the existing
// by-value captures carry over unchanged. Non-pipelined mode has no
// execution thread/urgent drain; it keeps the DeferHostOperation
// fallback (residual gap: compares there still hit BUFFER-GUARD).
static void PostShadowCompare(CommandScheduler& scheduler, Common::UniqueFunction<void>&& compare) {
	auto& gpu = scheduler.Context().GetGpu();
	if (gpu.Pipelined()) {
		gpu.PostUrgentCommand(std::move(compare), false); // COMPARE-RELOCATE
	} else {
		scheduler.DeferHostOperation(std::move(compare)); // COMPARE-RELOCATE fallback (non-pipelined only)
	}
}

// COMPARE-FIX2: shared download sequencing for the three shadow-compare
// bodies (prefix / argsgen / VIS). A bare DownloadMemorySync at urgent-drain
// time still fails (compared=0, runs 6792-6797): CollectDownloadCopies only
// copies ranges present in the GPU-modified tracking set
// (BufferCache::CollectDownloadCopies, bufferCache.cpp:704-805: tracker
// download ranges + authoritative m_gpu_modified_ranges extras; empty set
// -> copies.empty() -> DownloadMemory returns false at :894-896), and
// just-written guest ranges are not in that set yet -- BDA/indirect shader
// writes reach it only via the fault-buffer write-bitmap drain
// (BufferCache::ProcessWriteBuffer -> NoteGpuWrites page registration,
// bufferCache.cpp:6060-6065,6118-6123), which normally runs at GC time
// (renderContext.cpp:1781-1802), long after the urgent drain. Descriptor-
// bound written ranges are tracked at record time (ObtainSynchronizedRange
// bufferCache.cpp:3703) and need no drain, but draining is harmless there
// (empty bitmap scan).
// Sequence: Wait(record tick) submits+waits the guest segment so the GPU
// writes (and bitmap bits) are complete; ProcessWriteBuffer with a no-op
// (COMPARE-FIX3: ProcessFaultBuffer deliberately dropped -- fault-in is not
// needed here (Collect's pre-pass faults in tracked ranges) and a fault
// drain ahead of the write drain opens a stale-upload window)
// handler (the BufferCache-level NoteGpuWrites registration is the
// load-bearing part) record their scan dispatches into the fresh current
// segment and defer the scans (faultManager.cpp:399-412); Wait(current) +
// PopPendingOperations then runs those scans inline -- the exact forcing
// pattern of RenderContext::RunGarbageCollector (renderContext.cpp:
// 1798-1802). Only then does DownloadMemorySync collect copies: tracked
// non-resident segments are faulted in by Collect's own pre-pass
// (bufferCache.cpp:679-689), the readback queue refuses while
// needed >= CurrentTick / pending writes exist (:4445-4454) and the
// main-queue path records the mirror copy after the guest writes in
// stream order and publish-waits via Wait+WaitPriorityOperations
// (:992-1050), so guest bytes are executed and visible in backing before
// the caller's TryReadBacking. Alternatives rejected: ReadMemory (void,
// tracker-gated at bufferCache.cpp:1669-1675 -- cannot distinguish
// downloaded from stale-clean, and itself ends in DownloadMemory) and a
// bare EnsureRangeContents before download (faults in resident contents
// but creates no GPU-modified tracking, so copies stay empty; Collect's
// pre-pass already faults in tracked ranges).
// Degradation: in deferred context (the non-pipelined DeferHostOperation
// fallback) waits/drains are skipped -- Wait/Pop are unsafe there
// (BUFFER-GUARD, bufferCache.cpp:978-991) -- and the bare download keeps
// its peek/readback-queue best-effort semantics (compare-failed, the
// pre-existing non-pipelined residual). Inactive/non-recording scheduler
// likewise skips the drain and falls through to the download. Residual:
// a write path that neither binds written nor arms the write bitmap
// (unproven BDA reach) still yields no copies -> compare-failed, never a
// false ok, because ok requires this download to return true.
// COMPARE-FIX4 root cause (run 6798: argsgen hi tracked=0 tracked_pre=0
// drained=1) + fix: descriptor-SSBO outputs (argsgen lo/hi classified
// written-only) are registered at BIND time (ObtainSynchronizedRange,
// bufferCache.cpp:3703) BEFORE the hooks' ident downloads
// (DownloadMemorySync(srt_s4,48)/flag-ptr downloads Subtract whole
// TRACKER_PAGE_SIZE page runs, regionManager.h ForEachModifiedRange +
// CollectDownloadCopies Subtract) and before sequential compare downloads
// in the same lambda (argsgen lo before hi; VIS merged +152 before
// count +148) -- a same-page earlier download consumes the later range's
// tracking and nothing re-adds it (SSBO stores set no write-bitmap bit;
// BDA/flat qword-loaded stores (prefix B_pre/B_scan, fb3c records) are
// registered only via user-data DMA windows or an armed bitmap, neither
// of which covers qword-loaded pointers / non-DMA shaders). Fix: after
// Wait(tick) has PROVEN execution (and after the bitmap drain, so bitmap
// registration wins where it exists) and only if still untracked,
// RegisterProvenGpuWrites re-registers exactly [addr,size) -- the
// dispatch output range the site itself verified. Deferred/no-drain
// paths never register (tick guard inherited from the drain block).
// COMPARE-FIX5: registration is only for ranges the corresponding guest
// dispatch WRITES (shadow-compare output ranges), never for read-only
// inputs. allow_register=false (staged argsgen mismatch diagnostics:
// counters/flag words the dispatch only reads) restores exact
// COMPARE-FIX3 behaviour (Wait+drain+download, no registration,
// forced=0 in the log). Default true preserves all other call sites.
static bool CompareSyncDownload(BufferCache& cache, CommandScheduler& scheduler, uint64_t addr, uint64_t size,
                                uint64_t tick, bool allow_register = true) { // COMPARE-FIX2 // COMPARE-FIX5: allow_register
	const bool deferred = CommandScheduler::InDeferredOperation(); // COMPARE-FIX2
	bool       drained  = false; // COMPARE-FIX2: diagnostic only (sampled below before the download subtracts tracking)
	bool       tracked_pre = false; // COMPARE-FIX3 (a): pre-drain sample; stays false when unsampled (deferred/no-drain degrade paths below)
	bool       forced      = false; // COMPARE-FIX4: RegisterProvenGpuWrites attempted (drained+untracked only; never deferred/no-drain)
	if (!deferred && scheduler.Active() && scheduler.Recording() && // COMPARE-FIX3 (c): Recording() conjunct, GC guard shape (renderContext.cpp:1798); tick<=CurrentTick keeps Wait off its EXIT_IF (commandScheduler.cpp:402)
	    tick <= scheduler.CurrentTick()) { // COMPARE-FIX3 (c): any guard conjunct failing falls through to the bare download (deferred degrade path)
		scheduler.Wait(tick);              // COMPARE-FIX2: submit+wait the guest segment (now Recording()-guarded, COMPARE-FIX3 (c))
		tracked_pre = cache.HasAuthoritativeGpuModified(addr, size); // COMPARE-FIX3 (a): sampled BEFORE the write drain, after the deferred check (urgent path only; no lock taken when deferred)
		// COMPARE-FIX3 (b): ProcessFaultBuffer() deliberately dropped -- fault-in is not needed for compare
		// (CollectDownloadCopies pre-pass faults in tracked non-resident ranges itself, bufferCache.cpp:679-689;
		// fault/write bitmaps are independent readers, so no helper step depended on fault processing).
		// A fault drain queued ahead of the write drain opens a narrow stale-backing-upload window over
		// just-BDA-written dual-dirty pages (F1 arbitration only protects already-registered ranges);
		// the write-only drain closes it at this site. `drained` below now means write-scan-only, so the
		// reason taxonomy is unchanged (untracked-after-write-scan remains accurate).
		cache.ProcessWriteBuffer([](std::span<const uint64_t>) {});       // COMPARE-FIX2: BufferCache-level registration only (COMPARE-FIX3 (b): write-only drain)
		scheduler.Wait(scheduler.CurrentTick());                          // COMPARE-FIX2: submit+wait the scan segment
		scheduler.PopPendingOperations();                                 // COMPARE-FIX2: run scans inline (GC precedent)
		drained = true;                                                  // COMPARE-FIX2
		// COMPARE-FIX4: Wait(tick) above is the proof of execution (void Wait: returns only after the tick segment is submitted+waited, commandScheduler.cpp:401-412; tick<=CurrentTick guard above keeps it off its EXIT_IF). Register ONLY here -- inside the drained block, after the bitmap drain -- and ONLY if still untracked, so bitmap/bind registration wins where it exists and deferred/no-drain degrade paths keep pre-existing semantics.
		if (allow_register && !cache.HasAuthoritativeGpuModified(addr, size)) { // COMPARE-FIX4 // COMPARE-FIX5: allow_register gate (false = COMPARE-FIX3, forced stays 0)
			cache.RegisterProvenGpuWrites(addr, size);       // COMPARE-FIX4: exact compare range only
			forced = true;                                   // COMPARE-FIX4: taxonomy marker (tracked re-sampled below)
		}
	}
	// COMPARE-FIX2: tracked sampled after the drain but before DownloadMemorySync
	// (Collect subtracts on success), so a false return below distinguishes
	// "still untracked after the write scan" (copies.empty() expected) from
	// "tracked but the download itself failed". Skipped in deferred context,
	// where no blocking lock should be taken for a diagnostic.
	// COMPARE-FIX4: in the drained path this sample is now post-registration
	// (tracked_pre above remains the pre-drain/pre-registration evidence).
	const bool tracked = !deferred && cache.HasAuthoritativeGpuModified(addr, size); // COMPARE-FIX2
	const bool ok      = cache.DownloadMemorySync(addr, size); // COMPARE-FIX2
	if (!ok) { // COMPARE-FIX2: throttled like the per-site compare-failed logs (<=8, then every 64th)
		static std::atomic<uint64_t> sync_download_failed {0}; // COMPARE-FIX2
		const uint64_t               n_failed = sync_download_failed.fetch_add(1, std::memory_order_relaxed) + 1; // COMPARE-FIX2
		if (n_failed <= 8 || n_failed % 64 == 0) { // COMPARE-FIX2
			LOGF("[compare-sync] download-failed reason=%s tracked=%d tracked_pre=%d drained=%d forced=%d tick=%llu addr=0x%016llx size=%llu n_failed=%llu\n", // COMPARE-FIX2/COMPARE-FIX3 (a)/COMPARE-FIX4: forced appended after drained, throttle unchanged
			     deferred ? "deferred-bare" : // COMPARE-FIX2
			     !drained ? "no-drain" :      // COMPARE-FIX2
			     forced && tracked ? "registered-forced-download-failed" : // COMPARE-FIX4: registration tracked it, download itself still failed (e.g. non-resident outside mirror span)
			     forced ? "registered-forced-untracked" : // COMPARE-FIX4: registration attempted but range still untracked (invalid range dropped by the seam)
			     tracked  ? "tracked-download-failed" :
			                "untracked-after-write-scan", // COMPARE-FIX2
			     tracked ? 1 : 0, tracked_pre ? 1 : 0, drained ? 1 : 0, forced ? 1 : 0, static_cast<unsigned long long>(tick), // COMPARE-FIX3 (a): tracked_pre arg; COMPARE-FIX4: forced arg
			     static_cast<unsigned long long>(addr), static_cast<unsigned long long>(size), // COMPARE-FIX2
			     static_cast<unsigned long long>(n_failed)); // COMPARE-FIX2
		}
	}
	return ok; // COMPARE-FIX2
}

// PREFIX-FIX2: record the post-dispatch snapshot copies. The copies
// themselves mirror the arena PRE-copies in the sampled-shadow arm
// below (vk_buffer.copyBuffer on the same CommandRecorder), and the
// trailing transfer barrier makes the copies complete before any later
// op in the stream rewrites the guest ranges (the rebuild hazard this
// snapshot exists to defeat on the read side). Stream order at every
// call site is guest dispatch recorded FIRST, this helper second --
// both go through the caller's CommandRecorder (stream or direct), so
// recording order is execution order within the tick segment
// Wait(tick) later waits.
// PREFIX-FIX4: the leading barrier must NOT reuse ShaderAccessBarrier
// (the arena pre-copy barrier, deliberately unchanged below). Audit of
// ShaderAccessBarrier (pipeline/shaderResourceBarrier.cpp): it emits
// srcStage=source_stages (here eComputeShader), dstStage=eAllCommands,
// srcAccess=eShaderRead|eShaderWrite, dstAccess=eMemoryRead|
// eMemoryWrite. The stages cover transfer and eMemoryRead is de jure
// a superset of all reads, but dstAccess never names eTransferRead
// explicitly, and empirically that generic dependency did not flush
// the just-dispatched compute writes to transfer-visible memory for
// the vkCmdCopyBuffer source reads (transfer-read access) in this
// same command buffer (run-6802: snapshot read the ident pre-state
// for all 39 init-written A words). The arena pre-copies are not in
// this position -- they read
// buffers written by PREVIOUS ops, whose completion the surrounding
// tick/fence machinery already proved. Fix below: an explicit
// eComputeShader -> eTransfer memory barrier with
// srcAccess=eShaderRead|eShaderWrite (the guest writes) and
// dstAccess=eTransferRead|eTransferWrite, following the in-tree
// shader-write -> transfer-copy precedent in lodStats.cpp.
void NativeBackend::RecordPrefixScanShadowSnapshot(const PrefixScanShadowSnapshot& snapshot) { // PREFIX-FIX2
	if (!snapshot.valid || snapshot.command_buffer == nullptr || snapshot.snapshot_buffer == VK_NULL_HANDLE ||
	    snapshot.copy_count == 0 || snapshot.copy_count > 3) {
		return;
	}
	const auto vk_buffer = snapshot.command_buffer->Handle(); // PREFIX-FIX2
	// PREFIX-FIX4: explicit compute-write -> transfer-read barrier before the copies (see audit above; ShaderAccessBarrier's generic eMemoryRead/eMemoryWrite dstAccess never names eTransferRead).
	const vk::MemoryBarrier ready { // PREFIX-FIX4
	    .srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite, // PREFIX-FIX4: guest compute writes (reads kept from the audited barrier; harmless superset)
	    .dstAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite}; // PREFIX-FIX4: vkCmdCopyBuffer src reads (+ dst writes)
	vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, // PREFIX-FIX4
	                          vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags {}, 1, &ready, 0, nullptr, 0,
	                          nullptr); // PREFIX-FIX4
	for (uint32_t i = 0; i < snapshot.copy_count; ++i) { // PREFIX-FIX2
		const auto&      copy   = snapshot.copies[i];      // PREFIX-FIX2
		const vk::BufferCopy region {copy.src_offset, copy.dst_offset, copy.size}; // PREFIX-FIX2
		if (copy.src_buffer != VK_NULL_HANDLE && copy.size != 0) { // PREFIX-FIX2
			vk_buffer.copyBuffer(copy.src_buffer, snapshot.snapshot_buffer, 1, &region); // PREFIX-FIX2
		}
	}
	const vk::MemoryBarrier done { // PREFIX-FIX2: snapshot reads/writes complete before later stream ops
	    .srcAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite, // PREFIX-FIX2
	    .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite};     // PREFIX-FIX2
	vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, // PREFIX-FIX2
	                          vk::PipelineStageFlagBits::eAllCommands, vk::DependencyFlags {}, 1, &done, 0, nullptr, 0,
	                          nullptr); // PREFIX-FIX2
}

// L3-SCAN4 shared dispatch-site implementation (record lambda + thin sites).
// Extracted verbatim from the DispatchDirect record lambda (L3-SCAN3) with
// only mechanical substitutions (guest segments / scheduler / RA inputs)
// plus a builder-RA-present (nonzero) conjunct on the replacement arm
// (TOKEN-FIX7: ungated from the stale ENC2 dominant-RA constant).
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
	// GATE-FIX B2/M2: shadow evidence counters hoisted from the deferred
	// compare lambda to site-function statics so the replace gate can
	// read them. Incremented ONLY on ok compares (successful
	// download+compare); mismatched is incremented BEFORE compared.
	static std::atomic<uint64_t> scan_shadow_compared {0};
	static std::atomic<uint64_t> scan_shadow_mismatched {0};
	static std::atomic<uint64_t> scan_shadow_artifact {0}; // PREFIX-ACT: artifact-classified samples (always 0 in strict mode)
	static std::atomic<uint64_t> scan_validated {0}; // PREFIX-VALIDATE: independent-reference full matches
	static std::atomic<uint64_t> scan_validated_mismatch {0}; // PREFIX-VALIDATE: independent-reference disagreements (keep the gate closed)
	static std::atomic<uint64_t> scan_shadow_suppressed_same_tick {0}; // PREFIX-FIX3 MAJOR-1
	static std::atomic<uint64_t> scan_snapshot_deferred {0};          // PREFIX-FIX3 MAJOR-2
	static std::atomic<uint64_t> scan_evidence_gate_logged {0};
	// PRESTATUS-GATE (PREFIX-FIX6-REVIEW MAJOR): host-side prestatus
	// evidence for the REPLACE arm. The GPU preamble hard gates
	// (magic/q32/q80) and soft divergence bits (count/s2) are only
	// observable AFTER the gated op executes (status word binding 2
	// of prefixScanPreamble.comp, read back in the deferred shadow
	// compare below), so a pre-record readback cannot gate this
	// dispatch: it would read a PREVIOUS dispatch's word (shared
	// single-word buffer, scan_status) and stall the stream. The
	// sound host-side form is aggregate: the REPLACE arm may fire
	// only for a resolution shape whose last K sampled shadow
	// compares all reported prestatus==ok, with no prestatus
	// failure observed since. Keyed by resolution shape (a_tier,
	// bpre_tier, bscan_tier) -- a shape that never sampled (or last
	// sampled a failure) fails closed; see the tier plumbing at
	// find_segment_pref below. K=8: samples arrive every 64th
	// dispatch, so re-arming needs 8 consecutive clean samples
	// spanning >=512 dispatches after a failure -- a systematic
	// wrong-twin/divergence (sampled-failure prob ~1) never
	// reopens, an intermittent one (per-sample fail prob q) passes
	// with prob (1-q)^8, and a one-off transient costs only that
	// bounded probation. Updated ONLY on ok (Wait-proven) compares;
	// !ok compares prove nothing about the word and update nothing.
	// Kill switch: KYTY_PREFIXSCAN_PRESTATUS_GATE, default ON; the
	// exact value "0" disables (legacy behaviour, evidence gate only).
	static constexpr uint64_t kPrestatusGateK = 8; // PRESTATUS-GATE
	static const bool         prestatus_gate_enabled = [] { // PRESTATUS-GATE
		const char* setting = std::getenv("KYTY_PREFIXSCAN_PRESTATUS_GATE"); // PRESTATUS-GATE
		return !(setting != nullptr && std::string_view(setting) == "0"); // PRESTATUS-GATE
	}();                                                                      // PRESTATUS-GATE
	// PREFIX-ACT: evidence mode for the REPLACE evidence gate.
	// Accepted env values (KYTY_PREFIXSCAN_EVIDENCE_MODE, EXACT string
	// match, no trimming/case folding): the exact values
	// "artifact-tolerant" and "validated" (PREFIX-VALIDATE) select those
	// modes; unset or ANY other value -- including the literal "strict"
	// -- is "strict" (the default). "strict" is the historical
	// behaviour: >= 64 ok compares and 0 mismatched. // PREFIX-ACT2
	// "artifact-tolerant" is a DELIBERATE TRUST DECISION, not a proof
	// (see the compare classification below): a sampled compare whose
	// entire 64-word A image equals the record-time ident snapshot
	// (guest == ident for ALL A words, so neither == 0) with every
	// mismatch confined to the A region is classified ARTIFACT -- the
	// documented pre-state snapshot sequencing/twin artifact -- instead
	// of a mismatch. The gate then requires artifact_count >= 64 AND
	// ok_count >= 64 AND mismatched_real == 0. // PREFIX-ACT2
	// MAJOR-1 (review): artifacts are ZERO positive evidence (some "ok"
	// compares may themselves be both-pre-state), so an artifact
	// classification may only stop poisoning the mismatch count -- it
	// must never lower the ok bar; the positive bar stays the historical
	// >= 64 ok compares in BOTH modes. // PREFIX-ACT2
	// Any compare with neither > 0, guest != ident on a mismatched word,
	// or a mismatch outside A stays a REAL mismatch and keeps the gate
	// closed. Env-gated and reversible; strict mode is byte-identical to
	// the pre-PREFIX-ACT behaviour.
	// PREFIX-VALIDATE: the exact value "validated" enables the
	// independent-reference mode. It is a DIFFERENT positive signal, not
	// a relaxation of the ok bar: on Wait-proven compares with staged
	// inputs, the CPU reference (SimulatePrefixScanPreambleGpu +
	// PrefixScanHostReference, the differential-tested mirrors of the
	// shader spec) recomputes the expected A image and B_scan prefix from
	// the SAME inputs the native op consumed and compares them word-exact
	// with the native arena output. A full match increments `validated`;
	// any disagreement increments `validated_mismatch` and keeps the gate
	// closed. The mode then requires validated >= 8 (and
	// validated_mismatch == 0) instead of ok >= 64, because agreement of
	// an independent model with the GPU on REAL captured inputs is
	// stronger positive evidence than 64 self-consistent samples. The
	// other necessary conditions -- 0 real shadow mismatches and the
	// per-shape prestatus gate -- are unchanged. HONEST LIMIT: the CPU
	// mirror shares the shader SPEC source with the GPU implementation,
	// so this is model-vs-GPU agreement, not a fully independent oracle;
	// the capture-replay tool (KYTY_PREFIXSCAN_CAPTURE) remains the fully
	// independent oracle. Gate truth table:
	//   strict           : ok >= 64, real mismatched == 0, prestatus K
	//   artifact-tolerant: ok >= 64 AND artifact >= 64, real mismatched
	//                      == 0, prestatus K   (unchanged)
	//   validated        : validated >= 8 AND validated_mismatch == 0,
	//                      real mismatched == 0 (artifact-classified
	//                      samples excluded, as in artifact-tolerant),
	//                      prestatus K   (ok-compare bar waived; the
	//                      independent reference covers the artifact
	//                      predicate's honest limit)
	// Samples are only collected when KYTY_PREFIXSCAN_VALIDATE=1 is also
	// set (and the sampled shadow compare path is active,
	// KYTY_PREFIXSCAN_SHADOW=1): with the mode selected but collection
	// off, validated stays 0 and the gate stays closed (fail-closed, no
	// dead-gate surprise).
	static const bool evidence_mode_artifact_tolerant = [] { // PREFIX-ACT
		const char* setting = std::getenv("KYTY_PREFIXSCAN_EVIDENCE_MODE"); // PREFIX-ACT
		return setting != nullptr && std::string_view(setting) == "artifact-tolerant"; // PREFIX-ACT
	}();                                                                                // PREFIX-ACT
	static const bool evidence_mode_validated = [] { // PREFIX-VALIDATE
		const char* setting = std::getenv("KYTY_PREFIXSCAN_EVIDENCE_MODE"); // PREFIX-VALIDATE
		return setting != nullptr && std::string_view(setting) == "validated"; // PREFIX-VALIDATE
	}(); // PREFIX-VALIDATE
	static const char* const evidence_mode_name = // PREFIX-ACT
	    evidence_mode_artifact_tolerant ? "artifact-tolerant" // PREFIX-ACT
	    : evidence_mode_validated      ? "validated"          // PREFIX-VALIDATE
	                                   : "strict";           // PREFIX-ACT
	// PRESTATUS-GATE: shape index = branch*40 + ((bscan_tier*4)+bpre_tier)*2+a_tier
	// with branch in [0,2) (0 = init, 1 = merge), a_tier in [0,2),
	// bpre_tier in [0,4), bscan_tier in [0,5) (4 = no-scan n/a)
	// -> 80 reachable shapes. PREFIX-ACT2 (review MAJOR-2): the branch is
	// part of the key, so status evidence sampled on an init dispatch can
	// never arm a merge replacement (or vice versa).
	static constexpr uint32_t               kPrestatusShapeCount = 80; // PRESTATUS-GATE // PREFIX-ACT2
	static std::atomic<uint64_t>            prestatus_consec_ok[kPrestatusShapeCount] {}; // PRESTATUS-GATE
	static std::atomic<uint64_t>            prestatus_fail_by_shape[kPrestatusShapeCount] {}; // PRESTATUS-GATE
	static std::atomic<uint64_t>            prestatus_ok_samples {0};    // PRESTATUS-GATE
	static std::atomic<uint64_t>            prestatus_fail_samples {0};  // PRESTATUS-GATE
	static std::atomic<uint64_t>            prestatus_gate_blocked {0};  // PRESTATUS-GATE
	static std::atomic<uint64_t>            prestatus_gate_logged {0};   // PRESTATUS-GATE
	const uint64_t dispatch_index    = scan_seen.fetch_add(1, std::memory_order_relaxed);
	const bool     sampled_by_stride = PrefixScanShadowEnabled() && (dispatch_index % NativeBackend::PrefixScanSampleStride() == 0); // AM2-SAMPLE: stride env, default 64
	// PREFIX-ACT3: decouple the replace arm from stride sampling once the
	// validated evidence gate is ALREADY open at entry. Before this, a
	// sampled dispatch could never be a replace candidate (stride 1 made
	// EVERY dispatch sampled -> replacement never fired: 6818 validated=9
	// replaced=0), and at stride>1 the remaining unsampled dispatches died
	// before enough validated samples accrued (6819/6820/6827 validated
	// 0-2). This reads exactly the atomics the replace arm's evidence gate
	// reads (validated >= 8, validated_mismatch == 0); the arm re-checks
	// them AND the per-shape prestatus gate itself, so this is only a
	// ROUTING hint, never a substitute for those checks (a failed check in
	// the arm still falls back to Guest). kPrefixGateValidatedMin mirrors
	// kValidatedEvidenceSamples in the replace arm below (8).
	// Strict mode never opens this (evidence_mode_validated only), so
	// strict behaviour stays byte-identical.
	static constexpr uint64_t kPrefixGateValidatedMin = 8; // PREFIX-ACT3
	const bool prefix_gate_open_at_entry = // PREFIX-ACT3
	    PrefixScanReplaceEnabled() && evidence_mode_validated && // PREFIX-ACT3
	    scan_validated.load(std::memory_order_acquire) >= kPrefixGateValidatedMin && // PREFIX-ACT3
	    scan_validated_mismatch.load(std::memory_order_acquire) == 0; // PREFIX-ACT3
	if (sampled_by_stride && prefix_gate_open_at_entry) { // PREFIX-ACT3: this dispatch would have been a shadow sample; route it to replace instead (throttled log)
		static std::atomic<uint64_t> gate_open_routed {0}; // PREFIX-ACT3
		const uint64_t n_routed = gate_open_routed.fetch_add(1, std::memory_order_relaxed) + 1; // PREFIX-ACT3
		if (n_routed <= 8 || n_routed % 64 == 0) { // PREFIX-ACT3
			LOGF("[prefixscan] gate-open route=replace n=%llu validated=%llu validated_mismatch=%llu tick=%llu\n", // PREFIX-ACT3
			     static_cast<unsigned long long>(n_routed), // PREFIX-ACT3
			     static_cast<unsigned long long>(scan_validated.load(std::memory_order_relaxed)), // PREFIX-ACT3
			     static_cast<unsigned long long>(scan_validated_mismatch.load(std::memory_order_relaxed)), // PREFIX-ACT3
			     static_cast<unsigned long long>(scheduler.CurrentTick())); // PREFIX-ACT3
		} // PREFIX-ACT3
	} // PREFIX-ACT3
	const bool sampled_shadow    = sampled_by_stride && !prefix_gate_open_at_entry; // PREFIX-ACT3: gate-open dispatches go to replace, not shadow
	const bool replace_candidate = PrefixScanReplaceEnabled() && (!sampled_shadow || prefix_gate_open_at_entry); // PREFIX-ACT3: mutually exclusive -- replace wins when the gate is open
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
	// PREFIX-WIRE: per-PrefixScanExecutionBranch attempted/replaced
	// accounting (index = enum value Unknown..MergePlusScan); log-only.
	static std::atomic<uint64_t> branch_attempted[5] {};
	static std::atomic<uint64_t> branch_replaced[5] {};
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
			// PREFIX-WIRE: br_att_*/br_rep_* appended (existing fields unchanged).
			LOGF("[prefixscan] hist ops=%llu b0=%llu b1_8=%llu b9_64=%llu "
			     "b65_1024=%llu bgt1024=%llu unproven=%llu branch_init=%llu "
			     "branch_merge=%llu replaced=%llu ra_match=%llu ra_miss=%llu ra_unknown=%llu "
			     "br_att_unknown=%llu br_att_init_only=%llu br_att_merge_only=%llu "
			     "br_att_init_scan=%llu br_att_merge_scan=%llu "
			     "br_rep_unknown=%llu br_rep_init_only=%llu br_rep_merge_only=%llu "
			     "br_rep_init_scan=%llu br_rep_merge_scan=%llu "
			     "shadow_supp_same_tick=%llu snapshot_deferred=%llu "
			     "prestatus_blocked=%llu prestatus_fail=%llu prestatus_ok=%llu "
			     "artifact=%llu real_mismatch=%llu validated=%llu validated_mismatch=%llu "
			     "evidence_mode=%s\n", // PREFIX-FIX3 MAJOR-1/2: appended hist fields // PRESTATUS-GATE: appended prestatus fields // PREFIX-ACT: appended artifact/mode fields // PREFIX-VALIDATE: appended validated fields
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
			     static_cast<unsigned long long>(ra_unknown.load()),
			     // PREFIX-WIRE: enum order Unknown,InitOnly,MergeOnly,InitPlusScan,MergePlusScan.
			     static_cast<unsigned long long>(branch_attempted[0].load()),
			     static_cast<unsigned long long>(branch_attempted[1].load()),
			     static_cast<unsigned long long>(branch_attempted[2].load()),
			     static_cast<unsigned long long>(branch_attempted[3].load()),
			     static_cast<unsigned long long>(branch_attempted[4].load()),
			     static_cast<unsigned long long>(branch_replaced[0].load()),
			     static_cast<unsigned long long>(branch_replaced[1].load()),
			     static_cast<unsigned long long>(branch_replaced[2].load()),
			     static_cast<unsigned long long>(branch_replaced[3].load()),
			     static_cast<unsigned long long>(branch_replaced[4].load()),
			     static_cast<unsigned long long>(scan_shadow_suppressed_same_tick.load()), // PREFIX-FIX3 MAJOR-1
			     static_cast<unsigned long long>(scan_snapshot_deferred.load()),          // PREFIX-FIX3 MAJOR-2
			     static_cast<unsigned long long>(prestatus_gate_blocked.load()),          // PRESTATUS-GATE
			     static_cast<unsigned long long>(prestatus_fail_samples.load()),          // PRESTATUS-GATE
			     static_cast<unsigned long long>(prestatus_ok_samples.load()),           // PRESTATUS-GATE
			     static_cast<unsigned long long>(scan_shadow_artifact.load()),           // PREFIX-ACT
			     static_cast<unsigned long long>(scan_shadow_mismatched.load()),         // PREFIX-ACT: real mismatches (artifacts excluded in artifact-tolerant mode)
			     static_cast<unsigned long long>(scan_validated.load()),                 // PREFIX-VALIDATE
			     static_cast<unsigned long long>(scan_validated_mismatch.load()),        // PREFIX-VALIDATE
			     evidence_mode_name);                                                    // PREFIX-ACT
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
	// TOKEN-FIX7: replacement RA conjunct ungated from the stale constant.
	// Hash (caller) AND builder RA present (cp_ra != 0, origins captured).
	// The dominant-builder RA constant (0x9330eb6, run-6768 attribution) is
	// stale across builds (evidence runs 6794-6796: cp_ra=0x2f91f70 for the
	// 817d dispatches, == trace guest_pc).
	// TOKEN-FIX8: proof chain for replacement is shader hash (caller) +
	// per-dispatch live validation (A/B ident, host-verified count, magic,
	// subgroup/geometry) + >=64 zero-mismatch shadow evidence +
	// combined-desc validation (dep/op-ts gates likewise untouched).
	// Token match (mint RA == trace RA == cp_ra) is parallel
	// telemetry/kind-2 evidence only, NOT a conjunct of prefix replacement.
	// RA==0 means the origin ring had no exact
	// match (or origins env off): fail safe. Shadow (sampled) needs no RA.
	if (replace_candidate) {
		if (input.builder_ra != 0) {  // TOKEN-FIX7: was == kPrefixScanDominantBuilderRa (stale)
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
		// PREFIX-FIX6: twin-aware segment resolution. find_segment's
		// first-containing match is wrong when distinct bindings' VA
		// ranges overlap: in the evidenced geometry (qword(A+32)=0)
		// the 256B A binding [A,A+256) CONTAINS the effective B_pre
		// range [A+64,A+192) and precedes the B binding, so first-match
		// returned the A host buffer for B_pre. Guest B_pre stores land
		// in the distinct B binding's host buffer, so both the arena
		// pre-copy and the snapshot B_pre copy read the stale A twin
		// (run 6806: guest w16-19 == ident == 0 vs native 0xffffffff;
		// eq_ident_only=21 == exactly the init-only words
		// {16..31,35,44..47} under single-twin sourcing, whereas
		// correct-twin sourcing predicts 12). Prefer the identified
		// A binding for A, and for B_pre/B_scan the nominal/exact-base
		// binding distinct from A, then the identified B binding
		// (b_index, largest segment), then any containing segment
		// distinct from A, then the legacy first-containing fallback
		// (single-binding shapes unchanged).
		const auto seg_from = [&](const PrefixScanSiteSegment& src, uint64_t guest) { // PREFIX-FIX6
			Seg seg;                                                                    // PREFIX-FIX6
			seg.ok          = true;                                                     // PREFIX-FIX6
			seg.buffer      = static_cast<vk::Buffer>(src.buffer);                    // PREFIX-FIX6
			seg.host_offset = src.host_offset + (guest - src.address);                // PREFIX-FIX6
			seg.remaining   = src.size - (guest - src.address);                       // PREFIX-FIX6
			return seg;                                                                 // PREFIX-FIX6
		};                                                                              // PREFIX-FIX6
		const auto segment_contains = [&](const PrefixScanSiteSegment& src, uint64_t guest, uint64_t need) { // PREFIX-FIX6
			return src.buffer != VK_NULL_HANDLE && guest >= src.address &&            // PREFIX-FIX6
			       guest - src.address <= src.size && need <= src.size - (guest - src.address); // PREFIX-FIX6
		};                                                                              // PREFIX-FIX6
		// PREFIX-FIX7: A twin selection. a_index above is the FIRST 256B
		// binding (L3-SCAN2); the guest may bind several 256B descriptors
		// over the same guest VA (mirror twins at one a_base), and 6808
		// evidence (§3, w38-43) shows the first is not necessarily the
		// buffer this dispatch binds for the A struct: the A-copy was
		// ZERO at A-tail words where ident (guest backing at a_base) is
		// NONZERO, while the B_pre overlay words matched ident -- i.e.
		// a stale/zero twin, not a genuine zero tail write.
		//
		// Per-candidate CONTENT cannot be read pre-record without an
		// extra copy+wait: ident is TryReadBacking(a_base), which reads
		// the guest backing at that VA and is identical for every twin,
		// so it can never say WHICH host twin aliases it. The only
		// pre-record signals are binding metadata. The A struct is the
		// shader's read-write 256B binding, so prefer the UNIQUE 256B
		// candidate containing a_base whose descriptor is statically
		// written (seg.written: caller-filled from program.info.buffers
		// here, already filled by both thin callers from
		// bound.buffers/resource.written). A read-only mirror twin then
		// loses even when it comes first. Ambiguous (zero or more than
		// one written 256B candidate) keeps the legacy a_index choice --
		// no regression without evidence. Candidates are logged on the
		// sampled arm (throttled) so the next run exposes the actual
		// twin mapping empirically.
		//
		// PREFIX-FIX8: select by SLOT-ARRAY EXTENT, not by 256B uniqueness.
		// Run 6813 evidence: two WRITTEN exact-base candidates alias
		// a_base -- i=0 size=256 and i=1 size=14976 (= 234 slots x 64B) --
		// and FIX7 selected the 256B one solely because it was the unique
		// 256B candidate. The guest shader's record access is stride-64
		// slot indexing over a V# whose base is A (stride 64<<16), so the
		// wide twin IS the slot-array binding and a 256B binding is just a
		// header/sub-view of the same guest VA. The mirror window normally
		// maps the full allocation, so the guest's tail stores land in the
		// wide binding. Selection therefore prefers the LARGEST written
		// exact-base candidate (tie: lowest index).
		//
		// RECONCILIATION of count=1 vs 14976: the host count word is A+108
		// (kPrefixScanCountWordOffsetBytes) = the SCAN LENGTH, while the
		// descriptor's num_records comes from the V#/A header read by the
		// shader. They are different fields: count=1 does NOT imply a 64B
		// slot array -- 14976 = 234*64 is the V# byte extent, independent
		// of how many elements this dispatch scans. The A-copy below is a
		// fixed 256B read at the twin's host offset either way. If the
		// wide twin is ever the stale one the A-diff comparator will show
		// it again, and every candidate's size is logged. a256 is kept as
		// a summary field (written256).
		int32_t     a_sel_index  = a_index; // PREFIX-FIX7
		uint64_t    a_sel_size   = segments[static_cast<size_t>(a_index)].size; // PREFIX-FIX8
		const char* a_sel_reason = "legacy-first"; // PREFIX-FIX8
		{
			uint32_t candidate_count     = 0; // PREFIX-FIX7
			uint32_t written256_count    = 0; // PREFIX-FIX7: a256 summary
			uint32_t written_exact_count = 0; // PREFIX-FIX8
			int32_t  best_index          = -1; // PREFIX-FIX8
			uint64_t best_size           = 0;  // PREFIX-FIX8
			for (uint32_t i = 0; i < segments.size(); ++i) { // PREFIX-FIX7
				const auto& src = segments[i];              // PREFIX-FIX7
				if (!segment_contains(src, a_base, NativeBackend::kPrefixScanAStructBytes)) continue; // PREFIX-FIX7
				++candidate_count;                        // PREFIX-FIX7
				if (src.written && src.address == a_base) { // PREFIX-FIX8: exact A base, ANY extent
					++written_exact_count;                 // PREFIX-FIX8
					if (src.size == 256) ++written256_count; // PREFIX-FIX7: a256 summary
					if (best_index < 0 || src.size > best_size) { // PREFIX-FIX8: largest; strict > keeps the lowest index on ties
						best_index = static_cast<int32_t>(i); // PREFIX-FIX8
						best_size  = src.size;                // PREFIX-FIX8
					}
				}
			}                                             // PREFIX-FIX7
			if (best_index >= 0) { // PREFIX-FIX8
				a_sel_index  = best_index; // PREFIX-FIX8
				a_sel_size   = best_size;  // PREFIX-FIX8
				a_sel_reason = written_exact_count > 1 ? "largest-written-exact" : "only-written-exact"; // PREFIX-FIX8
			}                                             // PREFIX-FIX8
			if (sampled_shadow) {                         // PREFIX-FIX7: sampled arm only (already 1/64)
				static std::atomic<uint64_t> a_candidates_logged {0}; // PREFIX-FIX7
				const uint64_t n_log = a_candidates_logged.fetch_add(1, std::memory_order_relaxed) + 1; // PREFIX-FIX7
				if (n_log <= 32 || n_log % 64 == 0) {       // PREFIX-FIX7
					LOGF("[prefixscan] A-candidates PREFIX-FIX7 base=0x%016" PRIx64 " first=%d chosen=%d " // PREFIX-FIX7
					     "first_off=%llu chosen_off=%llu candidates=%u written256=%u " // PREFIX-FIX7
					     "ident_magic=%08x/%08x count=%u q32=0x%016" PRIx64 // PREFIX-FIX7
					     " q80=0x%016" PRIx64 " n=%llu" // PREFIX-FIX7
					     " written_exact=%u chosen_size=%llu reason=%s\n", // PREFIX-FIX8: selection summary
					     a_base, a_index, a_sel_index, // PREFIX-FIX7
					     static_cast<unsigned long long>(segments[static_cast<size_t>(a_index)].host_offset), // PREFIX-FIX7
					     static_cast<unsigned long long>(segments[static_cast<size_t>(a_sel_index)].host_offset), // PREFIX-FIX7
					     candidate_count, written256_count, // PREFIX-FIX7
					     a_words[236 / 4], a_words[240 / 4], // PREFIX-FIX7
					     a_words[NativeBackend::kPrefixScanCountWordOffsetBytes / 4], // PREFIX-FIX7
					     q32, q80, static_cast<unsigned long long>(n_log), // PREFIX-FIX7
					     written_exact_count, static_cast<unsigned long long>(a_sel_size), a_sel_reason); // PREFIX-FIX8
					uint32_t shown = 0;                    // PREFIX-FIX7
					for (uint32_t i = 0; i < segments.size() && shown < 8; ++i) { // PREFIX-FIX7
						const auto& src = segments[i];    // PREFIX-FIX7
						if (!segment_contains(src, a_base, NativeBackend::kPrefixScanAStructBytes)) continue; // PREFIX-FIX7
						LOGF("[prefixscan] A-candidate PREFIX-FIX7 i=%u addr=0x%016" PRIx64 // PREFIX-FIX7
						     " size=%llu off=%llu written=%d exact=%d a256=%d same_first=%d same_chosen=%d\n", // PREFIX-FIX7
						     i, src.address, static_cast<unsigned long long>(src.size), // PREFIX-FIX7
						     static_cast<unsigned long long>(src.host_offset), src.written ? 1 : 0, // PREFIX-FIX7
						     src.address == a_base ? 1 : 0, src.size == 256 ? 1 : 0, // PREFIX-FIX7
						     src.buffer == segments[static_cast<size_t>(a_index)].buffer ? 1 : 0, // PREFIX-FIX7
						     src.buffer == segments[static_cast<size_t>(a_sel_index)].buffer ? 1 : 0); // PREFIX-FIX7
						++shown;                          // PREFIX-FIX7
					}                                     // PREFIX-FIX7
				}                                         // PREFIX-FIX7
			}                                             // PREFIX-FIX7
		}                                                 // PREFIX-FIX7
		// PREFIX-FIX7: an A twin is excluded from B resolution whether or
		// not it is the selected A (both alias the A VA range the B rows
		// can overlap; keeping a_index excluded preserves FIX6 behavior).
		const auto is_a_twin = [&](uint32_t i) { // PREFIX-FIX7
			return static_cast<int32_t>(i) == a_index || static_cast<int32_t>(i) == a_sel_index; // PREFIX-FIX7
		}; // PREFIX-FIX7
		// PRESTATUS-GATE: tier_out (nullable) reports which resolution
		// path supplied the segment, for the prestatus shape key:
		// 0 = nominal/exact-base binding distinct from A, 1 = identified
		// B binding (b_index), 2 = any containing segment distinct
		// from A, 3 = legacy first-containing fallback. Resolution
		// itself is unchanged (same search order, same returns).
		const auto find_segment_pref = [&](uint64_t guest, uint64_t need, int32_t preferred_index, // PREFIX-FIX6 // PRESTATUS-GATE: +tier_out
		                                   uint64_t preferred_address, uint32_t* tier_out) {          // PRESTATUS-GATE
			if (tier_out != nullptr) *tier_out = 3;                                                   // PRESTATUS-GATE: legacy fallback (default)
			for (uint32_t i = 0; i < segments.size(); ++i) { // PREFIX-FIX6: nominal/exact-base binding, never the A twin
				if (is_a_twin(i)) continue; // PREFIX-FIX6 // PREFIX-FIX7: exclude every A twin
				const auto& src = segments[i];                    // PREFIX-FIX6
				if (src.address == preferred_address && segment_contains(src, guest, need)) { // PREFIX-FIX6
					if (tier_out != nullptr) *tier_out = 0;       // PRESTATUS-GATE
					return seg_from(src, guest);                  // PREFIX-FIX6
				}                                               // PREFIX-FIX6
			}                                                   // PREFIX-FIX6
			if (preferred_index >= 0 && static_cast<size_t>(preferred_index) < segments.size() && // PREFIX-FIX6
			    !is_a_twin(static_cast<uint32_t>(preferred_index))) {                                // PREFIX-FIX6 // PREFIX-FIX7
				const auto& src = segments[static_cast<size_t>(preferred_index)]; // PREFIX-FIX6: identified B binding
				if (segment_contains(src, guest, need)) {         // PREFIX-FIX6 // PRESTATUS-GATE: braces for tier report
					if (tier_out != nullptr) *tier_out = 1;       // PRESTATUS-GATE
					return seg_from(src, guest);                  // PREFIX-FIX6
				}                                               // PRESTATUS-GATE
			}                                                                                         // PREFIX-FIX6
			for (uint32_t i = 0; i < segments.size(); ++i) { // PREFIX-FIX6: any containing segment distinct from A
				if (is_a_twin(i)) continue; // PREFIX-FIX6 // PREFIX-FIX7: exclude every A twin
				const auto& src = segments[i];                    // PREFIX-FIX6
				if (segment_contains(src, guest, need)) {         // PREFIX-FIX6 // PRESTATUS-GATE: braces for tier report
					if (tier_out != nullptr) *tier_out = 2;       // PRESTATUS-GATE
					return seg_from(src, guest);                  // PREFIX-FIX6
				}                                               // PRESTATUS-GATE
			}                                                              // PREFIX-FIX6
			return find_segment(guest, need);                              // PREFIX-FIX6: legacy fallback
		};                                                                 // PREFIX-FIX6
		uint32_t a_tier = 1; // PRESTATUS-GATE: 0 = identified A binding, 1 = legacy fallback
		const Seg a_seg = [&] { // PREFIX-FIX6: identified A binding first, legacy fallback // PREFIX-FIX7: selected twin
			if (a_sel_index >= 0 && static_cast<size_t>(a_sel_index) < segments.size() && // PREFIX-FIX7
			    segment_contains(segments[static_cast<size_t>(a_sel_index)], a_base,
			                     NativeBackend::kPrefixScanAStructBytes)) { // PREFIX-FIX6
				a_tier = 0; // PRESTATUS-GATE
				return seg_from(segments[static_cast<size_t>(a_sel_index)], a_base); // PREFIX-FIX6 // PREFIX-FIX7
			}
			return find_segment(a_base, NativeBackend::kPrefixScanAStructBytes); // PREFIX-FIX6
		}();                                                                                 // PREFIX-FIX6
		uint32_t bpre_tier = 3; // PRESTATUS-GATE: overwritten by find_segment_pref
		const Seg bpre_seg  = find_segment_pref(bpre_eff, NativeBackend::kPrefixScanPreambleInitBytes, b_index, bpre_nominal, &bpre_tier); // PREFIX-FIX6 // PRESTATUS-GATE: +&bpre_tier
		if (!a_seg.ok || !bpre_seg.ok) {
			note_fallback(NativeBackend::PrefixScanReject::NullBuffer, "a/bpre-identification");
			return NativeBackend::PrefixScanSiteOutcome::Guest;
		}
		const bool run_scan = s2 && count != 0;
		Seg bscan_seg;
		uint32_t bscan_cap_elems = 0;
		uint32_t bscan_tier = 4; // PRESTATUS-GATE: 4 = no-scan n/a (find_segment_pref overwrites when run_scan)
		if (s2 && count != 0) {
			bscan_seg       = find_segment_pref(bscan_guest, 4, b_index, bscan_guest, &bscan_tier); // PREFIX-FIX6: exact-base binding distinct from A twin, then B binding, then legacy // PRESTATUS-GATE: +&bscan_tier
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
		// PRESTATUS-GATE: resolution-shape index for the prestatus
		// aggregate (encoding at the statics above; <80 by tier ranges
		// and branch). PREFIX-ACT2: branch (0 = init, 1 = merge) is part of
		// the key so per-branch status evidence stays separate.
		// Captured by value into the shadow compare and read by the
		// REPLACE arm below -- both sides key on the tiers resolved
		// for THIS dispatch, so a shape change re-proves from zero.
		const uint32_t prestatus_branch = merge_branch ? 1u : 0u; // PREFIX-ACT2
		const uint32_t prestatus_shape = prestatus_branch * 40u + ((bscan_tier * 4u) + bpre_tier) * 2u + a_tier; // PRESTATUS-GATE // PREFIX-ACT2
		// PREFIX-WIRE: branch-aware evidence, built after B_scan
		// segment/caps resolve. Log-only: no gate below reads it, and
		// on classification failure execution proceeds exactly as
		// before (evidence stays Unknown; shadow/replace logging
		// degrades to the unknown branch/source labels). a_words is
		// the already-downloaded 256B snapshot (readback failure
		// returned Guest above), so Classify... is the live path;
		// MakePrefixScanBranchEvidenceFromPlan is not used here
		// because this GPU-preamble path computes no host plan (and
		// computing one for merge would need a new B_pre download).
		// Caps are the locally resolved B_scan caps (0 when no scan
		// segment was resolved); proofs.scan_capacity_sufficient
		// stays vacuous on no-scan branches, so count_proven() must
		// not be repurposed as a gate for InitOnly/MergeOnly.
		NativeBackend::PrefixScanBranchEvidence evidence {};
		const bool evidence_ok = NativeBackend::ClassifyPrefixScanBranchEvidence(
		    a_words.data(), static_cast<uint32_t>(a_words.size()),
		    NativeBackend::PrefixScanCountSource::BufferWord108HostVerified,
		    bscan_cap_elems, bscan_cap_elems, &evidence);
		if (evidence_ok) {
			NativeBackend::SetPrefixScanEvidenceSpans(
			    &evidence, bpre_seg.remaining,
			    run_scan ? uint64_t {count} * 4 : uint64_t {0});
		}
		// PREFIX-WIRE: per-execution-branch attempted accounting.
		const uint32_t ev_branch_idx = std::min<uint32_t>(
		    static_cast<uint32_t>(evidence.execution_branch),
		    static_cast<uint32_t>(NativeBackend::PrefixScanExecutionBranch::MergePlusScan));
		branch_attempted[ev_branch_idx].fetch_add(1, std::memory_order_relaxed);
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
				// GATE-FIX B3: replay-failure visibility only (throttled
				// counter + log); control flow unchanged (guest already
				// suppressed on the replace arm when this executes).
				NativeBackend::PrefixScanReject reject = NativeBackend::PrefixScanReject::None;
				const bool recorded = NativeBackend::RecordPrefixScanGpuCombined(
				    static_cast<VkCommandBuffer>(cmd), dispatch_copy, preamble_copy,
				    static_cast<VkDescriptorSet>(pre_set), pipeline_copy,
				    static_cast<VkDescriptorSet>(set), combined, &reject);
				if (!recorded) { // GATE-FIX B3
					static std::atomic<uint64_t> record_failed {0};
					const uint64_t n_failed =
					    record_failed.fetch_add(1, std::memory_order_relaxed) + 1;
					if (n_failed <= 64 || n_failed % 64 == 0) {
						LOGF("[prefixscan] record-failed reason=%s run_scan=%d n=%llu\n",
						     NativeBackend::PrefixScanRejectName(reject), run_scan_copy ? 1 : 0,
						     static_cast<unsigned long long>(n_failed));
					}
				}
			});
		};
		if (sampled_shadow) {
			// PREFIX-FIX3 MAJOR-1: per-tick RECORDING suppression. This
			// sampled-arm entry is after the ident download above
			// (DownloadMemorySync(a_base, 256)) and BEFORE any arena
			// pre-copy / native recording / compare posting below.
			// At most one sampled shadow may record per scheduler
			// tick: a second sampled dispatch in the same tick returns
			// Guest WITHOUT recording native shadow or posting a
			// compare (record-but-don't-post would still overwrite the
			// shared arena/snapshot before the first compare runs).
			static uint64_t  last_shadow_tick = UINT64_MAX; // PREFIX-FIX3 MAJOR-1
			const uint64_t   cur_tick         = scheduler.CurrentTick(); // PREFIX-FIX3 MAJOR-1
			if (cur_tick == last_shadow_tick) { // PREFIX-FIX3 MAJOR-1
				scan_shadow_suppressed_same_tick.fetch_add(1, std::memory_order_relaxed); // PREFIX-FIX3 MAJOR-1
				return NativeBackend::PrefixScanSiteOutcome::Guest; // PREFIX-FIX3 MAJOR-1
			}
			last_shadow_tick = cur_tick; // PREFIX-FIX3 MAJOR-1 (note: tick consumed even if a later alloc/validation below fails)
			// PREFIX-ISO: isolated synchronized capture for offline prefix-scan
			// replay. KYTY_PREFIXSCAN_CAPTURE=<file> records at most
			// kCaptureMaxRecords sampled compares: the exact A/B_pre/B_scan
			// bytes the native combined op consumed (in-stream copies into a
			// compare-owned stage, i.e. the arena pre-copy sources, not a racy
			// host read), the native post images, the guest A triage image when
			// available, and the preamble status word. One ident line at file
			// open; no per-record logging. The replay tool
			// (native_backend/tests/prefixScanCaptureTest.cpp) validates the
			// captured inputs against an independent reference.
			constexpr uint32_t kCaptureAOffset      = 0;    // PREFIX-ISO: A[64] input (a_seg source)
			constexpr uint32_t kCaptureBpreOffset   = 256;  // PREFIX-ISO: B_pre[32] input
			constexpr uint32_t kCaptureBscanOffset  = 384;  // PREFIX-ISO: B_scan[count] input
			constexpr uint32_t kCaptureMaxScanWords = 8192; // PREFIX-ISO: per-record B_scan cap (32 KiB)
			constexpr uint32_t kCaptureMaxRecords   = 64;   // PREFIX-ISO: bounded file size
			constexpr uint64_t kCaptureStageBytes   = 64u << 10u; // PREFIX-ISO: 384B header + max B_scan
			static const bool validate_enabled = [] { // PREFIX-VALIDATE: in-process reference validation (KYTY_PREFIXSCAN_VALIDATE=1, default off)
				const char* setting = std::getenv("KYTY_PREFIXSCAN_VALIDATE"); // PREFIX-VALIDATE
				return setting != nullptr && std::string_view(setting) == "1"; // PREFIX-VALIDATE: exact value
			}(); // PREFIX-VALIDATE
			const char* const capture_env = std::getenv("KYTY_PREFIXSCAN_CAPTURE"); // PREFIX-ISO
			bool capture_enabled = capture_env != nullptr && capture_env[0] != '\0'; // PREFIX-ISO
			std::string capture_path; // PREFIX-ISO
			if (capture_enabled) capture_path.assign(capture_env); // PREFIX-ISO
			// PREFIX-VALIDATE: the stage copies feed BOTH consumers -- capture
			// (KYTY_PREFIXSCAN_CAPTURE, file) and validation (in-process
			// reference). They are recorded whenever either is enabled; the
			// capture record path itself is unchanged.
			static Buffer* scan_capture_stage = nullptr; // PREFIX-ISO
			bool stage_ok = false; // PREFIX-VALIDATE: stage copies recorded and usable this dispatch
			if (capture_enabled || validate_enabled) { // PREFIX-VALIDATE: was capture_enabled only
				if (scan_capture_stage == nullptr || // PREFIX-ISO: same latched-failure guard as scan_arena
				    static_cast<VkBuffer>(scan_capture_stage->Handle()) == VK_NULL_HANDLE) { // PREFIX-ISO
					delete scan_capture_stage; // PREFIX-ISO
					scan_capture_stage = new Buffer(graphics, scheduler, MemoryUsage::Download, 0, // PREFIX-ISO
					                                AllFlags | vk::BufferUsageFlagBits::eStorageBuffer, // PREFIX-ISO
					                                kCaptureStageBytes); // PREFIX-ISO
				} // PREFIX-VALIDATE
				stage_ok = scan_capture_stage != nullptr && // PREFIX-VALIDATE
				           static_cast<VkBuffer>(scan_capture_stage->Handle()) != VK_NULL_HANDLE; // PREFIX-VALIDATE
				if (!stage_ok) { // PREFIX-VALIDATE: diagnostic only; never fails the dispatch
					delete scan_capture_stage; // PREFIX-ISO
					scan_capture_stage = nullptr; // PREFIX-ISO
					capture_enabled = false; // PREFIX-ISO
				} // PREFIX-VALIDATE
			}
			bool stage_bscan_copied = false; // PREFIX-ISO // PREFIX-VALIDATE: shared by capture and validation
			// Scratch arena replicating the guest span; the
			// guest binding buffers are copied in first, then
			// the native combined op runs on the arena.
			static Buffer* scan_arena = nullptr;
			// PREFIX-FIX3 MINOR-2: a non-null pointer with a null
			// (VK_NULL_HANDLE) handle is a latched allocation
			// failure, not a usable buffer: treat as unallocated and
			// retry here; on renewed failure drop the pointer (delete
			// tolerates a null handle / nullptr) so the next sampled
			// dispatch retries instead of reusing the dead handle.
			if (scan_arena == nullptr ||
			    static_cast<VkBuffer>(scan_arena->Handle()) == VK_NULL_HANDLE) { // PREFIX-FIX3 MINOR-2
				delete scan_arena; // PREFIX-FIX3 MINOR-2
				scan_arena = new Buffer(graphics, scheduler, MemoryUsage::Download, 0,
				                        AllFlags | vk::BufferUsageFlagBits::eStorageBuffer, uint64_t {4} << 20u);
				if (static_cast<VkBuffer>(scan_arena->Handle()) == VK_NULL_HANDLE) { // PREFIX-FIX3 MINOR-2
					delete scan_arena;      // PREFIX-FIX3 MINOR-2
					scan_arena = nullptr;   // PREFIX-FIX3 MINOR-2: unlatch for retry
					return NativeBackend::PrefixScanSiteOutcome::Guest; // PREFIX-FIX3 MINOR-2
				}
			}
			// PREFIX-FIX2: separate compare-owned snapshot buffer (same
			// leaked-static pattern/size as scan_arena). Guest code never
			// binds it, so a later op rebuilding A/B in this submit cannot
			// overwrite the post-dispatch state the compare reads. Allocated
			// BEFORE any native recording below: failure -> Guest fallback
			// with nothing recorded and no compare posted.
			static Buffer* scan_snapshot = nullptr; // PREFIX-FIX2
			// PREFIX-FIX3 MINOR-2: same latched-failure guard as
			// scan_arena above (non-null ptr + VK_NULL_HANDLE ->
			// retry allocation; renewed failure -> unlatch + Guest).
			if (scan_snapshot == nullptr ||
			    static_cast<VkBuffer>(scan_snapshot->Handle()) == VK_NULL_HANDLE) { // PREFIX-FIX3 MINOR-2
				delete scan_snapshot; // PREFIX-FIX3 MINOR-2
				scan_snapshot = new Buffer(graphics, scheduler, MemoryUsage::Download, 0, // PREFIX-FIX2
				                           AllFlags | vk::BufferUsageFlagBits::eStorageBuffer, uint64_t {4} << 20u); // PREFIX-FIX2
				if (static_cast<VkBuffer>(scan_snapshot->Handle()) == VK_NULL_HANDLE) { // PREFIX-FIX3 MINOR-2
					delete scan_snapshot;    // PREFIX-FIX3 MINOR-2
					scan_snapshot = nullptr; // PREFIX-FIX3 MINOR-2: unlatch for retry
					return NativeBackend::PrefixScanSiteOutcome::Guest; // PREFIX-FIX3 MINOR-2
				}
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
			if (stage_ok) { // PREFIX-ISO: mirror the arena pre-copy SOURCES into the stage // PREFIX-VALIDATE: capture and/or validate
				const vk::Buffer stage = scan_capture_stage->Handle(); // PREFIX-ISO
				const vk::BufferCopy cap_a {a_seg.host_offset, kCaptureAOffset, 256}; // PREFIX-ISO
				vk_buffer.copyBuffer(a_seg.buffer, stage, 1, &cap_a); // PREFIX-ISO
				const vk::BufferCopy cap_bpre {bpre_seg.host_offset, kCaptureBpreOffset, 128}; // PREFIX-ISO
				vk_buffer.copyBuffer(bpre_seg.buffer, stage, 1, &cap_bpre); // PREFIX-ISO
				if (run_scan && count <= kCaptureMaxScanWords) { // PREFIX-ISO
					const vk::BufferCopy cap_bscan {bscan_seg.host_offset, kCaptureBscanOffset, // PREFIX-ISO
					                               uint64_t {count} * 4}; // PREFIX-ISO
					vk_buffer.copyBuffer(bscan_seg.buffer, stage, 1, &cap_bscan); // PREFIX-ISO
					stage_bscan_copied = true; // PREFIX-ISO // PREFIX-VALIDATE: shared flag
				}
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
			// PREFIX-WIRE: shadow evidence spans describe the arena
			// geometry (128B B_pre copy), not the real segment remaining.
			// Compare regions/bucketing below are unchanged (PREFIX-FIX2:
			// A-region compare-time overwrite is fixed on the snapshot path;
			// the legacy fallback keeps the old documented behavior).
			if (evidence_ok) {
				NativeBackend::SetPrefixScanEvidenceSpans(
				    &evidence, NativeBackend::kPrefixScanPreambleInitBytes,
				    run_scan ? uint64_t {count} * 4 : uint64_t {0});
			}
			// PREFIX-FIX2: fill the caller-owned snapshot descriptor (same
			// src ranges/dst layout as the arena pre-copies above). The
			// caller records the copies AFTER its guest dispatch (see
			// RecordPrefixScanShadowSnapshot); snapshot_posted=false (no
			// out-slot) keeps the compare on the legacy guest-download
			// path below -- defensive only, all in-tree callers set it.
			const bool snapshot_posted = input.shadow_snapshot != nullptr; // PREFIX-FIX2
			// PREFIX-FIX6: nonzero => the B_pre snapshot copy targets
			// scratch at [span, span+128) in the snapshot buffer and the
			// compare host-overlays it in guest store order (see
			// OverlayPrefixScanBPreOnGuestImage); 0 = legacy merged dst
			// at bpre_rel (scratch does not fit the 4MiB snapshot buffer
			// allocated above; same bound as the span guard). A merged
			// copy sequence cannot represent the guest VA post-state
			// when A/B_pre are distinct host twins: the B_pre copy
			// overwrites A-twin tail words inside the overlap with the
			// B twin's stale mirror (and vice versa), losing the union
			// the single arena buffer (native side) naturally has.
			uint64_t bpre_scratch_rel = 0; // PREFIX-FIX6
			// PRESTATUS-FIX: snapshot-buffer status slot at
			// [span+256, span+256+kPrefixScanPreambleStatusBytes),
			// clear of the [span, span+128) B_pre scratch whether or
			// not the scratch fits (independent fit guards, same
			// 4MiB bound as the span guard above and the PREFIX-FIX6
			// scratch guard below). 0 = unavailable (no caller
			// out-slot, or the slot would exceed the 4MiB snapshot
			// buffer): no copy is recorded and the compare keeps
			// the legacy shared scan_status read (see compare).
			uint64_t status_slot_rel = 0; // PRESTATUS-FIX: 0 = slot unavailable sentinel
			if (snapshot_posted &&
			    span + 256 + NativeBackend::kPrefixScanPreambleStatusBytes <= (uint64_t {4} << 20u)) { // PRESTATUS-FIX: fits snapshot buffer (span is 4B-aligned by the span guard above)
				status_slot_rel = span + 256; // PRESTATUS-FIX
			} // PRESTATUS-FIX
			if (snapshot_posted) {                                          // PREFIX-FIX2
				NativeBackend::PrefixScanShadowSnapshot snapshot_desc {};   // PREFIX-FIX2
				snapshot_desc.valid           = true;                       // PREFIX-FIX2
				snapshot_desc.command_buffer  = input.command_buffer;       // PREFIX-FIX2
				snapshot_desc.snapshot_buffer = scan_snapshot->Handle();    // PREFIX-FIX2
				snapshot_desc.copies[0]       = {a_seg.buffer, a_seg.host_offset, a_rel, 256}; // PREFIX-FIX2
				snapshot_desc.copies[1]       = {bpre_seg.buffer, bpre_seg.host_offset, bpre_rel, 128}; // PREFIX-FIX2
				if (span + NativeBackend::kPrefixScanPreambleInitBytes <= (uint64_t {4} << 20u)) { // PREFIX-FIX6: fits snapshot buffer (span is 4B-aligned by the span guard above)
					bpre_scratch_rel                   = span; // PREFIX-FIX6
					snapshot_desc.copies[1].dst_offset = bpre_scratch_rel; // PREFIX-FIX6: separate B_pre image, overlaid host-side in compare
				}                                                                            // PREFIX-FIX6
				snapshot_desc.copy_count      = 2;                          // PREFIX-FIX2
				if (s2 && count != 0) {                                     // PREFIX-FIX2: mirrors arena pre-copy condition
					snapshot_desc.copies[2] = {bscan_seg.buffer, bscan_seg.host_offset, bscan_rel, // PREFIX-FIX2
					                           uint64_t {count} * 4};                                 // PREFIX-FIX2
					snapshot_desc.copy_count = 3;                                                 // PREFIX-FIX2
				}
				*input.shadow_snapshot = snapshot_desc; // PREFIX-FIX2
			}
			// PRESTATUS-FIX: in-stream status snapshot, recorded
			// inline here instead of as a fourth PrefixScanShadow-
			// Snapshot copy in the caller-side helper: the caller
			// records its guest dispatch + helper guest copies only
			// AFTER this function returns, so recording here puts
			// the copy in stream order
			//   preamble compute (record_combined above, RecordRaw
			//   into this same recorder/stream) -> status copy ->
			//   guest dispatch -> guest snapshot copies ->
			//   Wait(tick) in the deferred compare.
			// The arena pre-copies above are the in-function
			// precedent that direct recorder-copy records and
			// RecordRaw records in this recorder keep recording
			// order. No intervening REPLACE-arm preamble can
			// execute between the preamble and this copy (later
			// segments/ops are stream-ordered after it), and the
			// guest dispatch never writes scan_status, so the slot
			// holds THIS dispatch's own preamble word. Barriers
			// mirror RecordPrefixScanShadowSnapshot's PREFIX-FIX4
			// pair (see the audit there): leading
			// eComputeShader -> eTransfer with eTransferRead named
			// so the shader write is visible to vkCmdCopyBuffer's
			// transfer read; trailing eTransfer -> eAllCommands
			// publishes the slot write before later stream ops.
			// Unavailable slot records nothing (legacy shared read
			// in the compare, which never samples -- fail-closed).
			// A replay-failed combined record (B3) leaves the slot
			// stale-possibly-different from the shared word (at least
			// as attributable); the guest still runs on this arm.
			if (status_slot_rel != 0) { // PRESTATUS-FIX
				const vk::MemoryBarrier ready { // PRESTATUS-FIX: mirror PREFIX-FIX4 leading barrier
				    .srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite, // PRESTATUS-FIX: preamble compute writes (scan_status)
				    .dstAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite}; // PRESTATUS-FIX: copy src read + slot write
				vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, // PRESTATUS-FIX
				                          vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags {}, 1, &ready, 0,
				                          nullptr, 0, nullptr); // PRESTATUS-FIX
				const vk::BufferCopy region {0, status_slot_rel, // PRESTATUS-FIX: scan_status[0..4) -> snapshot slot
				                             NativeBackend::kPrefixScanPreambleStatusBytes}; // PRESTATUS-FIX
				vk_buffer.copyBuffer(static_cast<vk::Buffer>(scan_status->Handle()), // PRESTATUS-FIX
				                     static_cast<vk::Buffer>(scan_snapshot->Handle()), 1, &region); // PRESTATUS-FIX
				const vk::MemoryBarrier done { // PRESTATUS-FIX: mirror helper trailing barrier
				    .srcAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite, // PRESTATUS-FIX
				    .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite}; // PRESTATUS-FIX
				vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, // PRESTATUS-FIX
				                          vk::PipelineStageFlagBits::eAllCommands, vk::DependencyFlags {}, 1, &done, 0,
				                          nullptr, 0, nullptr); // PRESTATUS-FIX
			} // PRESTATUS-FIX
			// COMPARE-RELOCATE: FULL-span compare posted to the execution
			// thread (PostShadowCompare); runs after this dispatch op
			// (guest included) finishes recording, before the next op.
			// PREFIX-FIX3 MAJOR-1: corrected reuse invariant (replaces
			// the PREFIX-FIX2 drain-only argument). Two conjuncts, not
			// one: (1) today PostShadowCompare drains per-GpuOperation
			// (urgent command at the next operation boundary, or the
			// non-pipelined DeferHostOperation fallback), so this
			// compare's host memcpy runs before any later op records;
			// AND (2) per-tick recording suppression at the sampled-arm
			// entry above guarantees at most one sampled shadow
			// records per scheduler tick -- no same-tick second sampled
			// dispatch can record arena pre-copies or snapshot copies
			// overwriting scan_arena/scan_snapshot before this
			// compare's Wait(tick) + memcpy. Conjunct (2) makes the
			// invariant same-tick-independent: even a pipelined/
			// delayed drain cannot race a same-tick rewrite; cross-tick
			// ordering still relies on conjunct (1) (a later-tick sampled
			// dispatch records in a later segment, execution-ordered
			// after this tick's segment, but a delayed compare memcpy
			// could still race it if conjunct (1) ever breaks).
			// Branch logged per compare; counter protocol unchanged.
			auto* const cache_ptr = &cache;
			auto* const scheduler_ptr = &scheduler; // COMPARE-FIX2
			Buffer* const arena_ptr = scan_arena;
			Buffer* const snapshot_ptr = scan_snapshot; // PREFIX-FIX2
			const uint64_t tick = scheduler.CurrentTick();
			const vk::Device device = graphics.device;
			const vk::DescriptorPool pool = scan_pool;
			const bool merge    = merge_branch;
			Buffer* const status_ptr = scan_status;
			PostShadowCompare(scheduler, // COMPARE-RELOCATE (was DeferHostOperation/RunOperation)
			    // PREFIX-WIRE: evidence captured by value (host snapshot
			    // classification only; prestatus is this dispatch's
			    // snapshot-slot word when present, else the live status word). // PRESTATUS-FIX
			    [cache_ptr, scheduler_ptr, arena_ptr, snapshot_ptr, snapshot_posted, status_ptr, arena_base, a_base, span, a_rel, bpre_rel, bscan_rel, count, tick, bpre_scratch_rel, run_scan, prestatus_shape, status_slot_rel, // COMPARE-FIX2: +scheduler_ptr // PREFIX-FIX2: +snapshot_ptr/snapshot_posted // PREFIX-FIX6: +bpre_scratch_rel/run_scan // PRESTATUS-GATE: +prestatus_shape // PRESTATUS-FIX: +status_slot_rel // PREFIX-TRIAGE: +a_base (live guest A read)
			     device, pool, pre_set, set, merge, evidence, ident_a_words = a_words, // PREFIX-FIX1: record-time ident snapshot (pre-state oracle for the A-diff discriminator)
			     capture_enabled, capture_path, capture_stage = scan_capture_stage, // PREFIX-ISO
			     stage_ok, stage_bscan_copied, // PREFIX-VALIDATE (validate_enabled is a function-local static: no capture)
			     capture_s2 = s2, capture_q32 = q32, capture_q80 = q80, // PREFIX-ISO
			     kCaptureAOffset, kCaptureBpreOffset, kCaptureBscanOffset, kCaptureMaxRecords]() mutable { // PREFIX-ISO
				    // GATE-FIX B2/M2: compared/mismatched are the hoisted
				    // site statics (scan_shadow_* next to scan_seen).
				    std::vector<uint32_t> guest(span / 4), native(span / 4);
				    bool ok = false; // PREFIX-FIX2
				    if (snapshot_posted) { // PREFIX-FIX2: compare reads the in-stream snapshot, not guest ranges
					    // PREFIX-FIX2: Wait(tick) is the execution proof (same guard conjuncts as
					    // CompareSyncDownload's drained path, COMPARE-FIX3 (c)): the tick segment
					    // contains, in stream order, the native arena op, the guest dispatch, and
					    // the snapshot copies recorded after it by the caller -- all one op/tick.
					    // No guest download, ProcessWriteBuffer drain, or RegisterProvenGpuWrites:
					    // the snapshot is a compare-owned host Buffer with no guest VA to track or
					    // register. Unproven (deferred/no-drain) -> ok=false -> compare-failed,
					    // counted in neither compared nor mismatched (gate semantics preserved).
					    const bool deferred = CommandScheduler::InDeferredOperation(); // PREFIX-FIX2
					    bool       waited   = false; // PREFIX-FIX2
					    if (!deferred && scheduler_ptr->Active() && scheduler_ptr->Recording() && // PREFIX-FIX2
					        tick <= scheduler_ptr->CurrentTick()) {                               // PREFIX-FIX2
						    scheduler_ptr->Wait(tick); // PREFIX-FIX2
						    waited = true;             // PREFIX-FIX2
					    }
					    ok = waited; // PREFIX-FIX2
					    if (!waited) { // PREFIX-FIX3 MAJOR-2: degraded (deferred / inactive / not recording / tick not yet submitted)
						    scan_snapshot_deferred.fetch_add(1, std::memory_order_relaxed); // PREFIX-FIX3 MAJOR-2 (surfaced in [prefixscan] hist; compared/mismatched protocol untouched)
					    }
					    if (waited) { // PREFIX-FIX3 MINOR-1: structural guard -- never memcpy unproven snapshot/arena contents (consumers below already gate on ok)
						    uint64_t snapshot_bytes = span + (bpre_scratch_rel != 0 ? uint64_t {NativeBackend::kPrefixScanPreambleInitBytes} : uint64_t {0}); // PREFIX-FIX2 // PREFIX-FIX6: cover B_pre scratch image
						    if (status_slot_rel != 0) { // PRESTATUS-FIX: also cover the status slot read below
							    snapshot_bytes = std::max(snapshot_bytes, status_slot_rel + NativeBackend::kPrefixScanPreambleStatusBytes); // PRESTATUS-FIX
						    } // PRESTATUS-FIX
						    snapshot_ptr->Invalidate(0, snapshot_bytes); // PREFIX-FIX2 // PREFIX-FIX6 // PRESTATUS-FIX
						    std::memcpy(guest.data(), snapshot_ptr->Mapped().data(), span); // PREFIX-FIX2: guest side = post-dispatch snapshot (PREFIX-FIX1 discriminator below unchanged, now against snapshot content)
						    if (bpre_scratch_rel != 0) { // PREFIX-FIX6: overlay the separate B_pre post image in guest store order (twin union; A-tail and B_scan words keep the flat-copy values)
							    std::array<uint32_t, NativeBackend::kPrefixScanPreambleInitBytes / sizeof(uint32_t)> bpre_scratch {}; // PREFIX-FIX6
							    std::memcpy(bpre_scratch.data(), snapshot_ptr->Mapped().data() + bpre_scratch_rel, sizeof(bpre_scratch)); // PREFIX-FIX6
							    NativeBackend::OverlayPrefixScanBPreOnGuestImage( // PREFIX-FIX6
							        guest.data(), span, a_rel, bpre_rel, bpre_scratch.data(), // PREFIX-FIX6
							        uint64_t {sizeof(bpre_scratch)}, bscan_rel,                 // PREFIX-FIX6
							        run_scan ? uint64_t {count} * 4u : uint64_t {0}, run_scan);  // PREFIX-FIX6
						    }                                                                      // PREFIX-FIX6
						    arena_ptr->Invalidate(0, span); // PREFIX-FIX2
						    std::memcpy(native.data(), arena_ptr->Mapped().data(), span); // PREFIX-FIX2
					    }
				    } else { // PREFIX-FIX2: legacy fallback (no caller out-slot; defensive, unused in-tree)
					    // PREFIX-FIX3 MINOR-3: log-once resurrection visibility for the legacy path.
					    static std::atomic<uint64_t> legacy_compare_logged {0}; // PREFIX-FIX3 MINOR-3
					    if (legacy_compare_logged.fetch_add(1, std::memory_order_relaxed) == 0) { // PREFIX-FIX3 MINOR-3
						    LOGF("[prefixscan-shadow] legacy compare fallback (no snapshot slot)\n"); // PREFIX-FIX3 MINOR-3
					    }
					    ok = CompareSyncDownload(*cache_ptr, *scheduler_ptr, arena_base, span, tick); // COMPARE-FIX2 (was DownloadMemorySync) // PREFIX-FIX2: legacy fallback
					    ok = LibKernel::Memory::TryReadBacking(arena_base, guest.data(), span) && ok; // PREFIX-FIX2: legacy fallback
					    arena_ptr->Invalidate(0, span); // PREFIX-FIX2: legacy fallback
					    std::memcpy(native.data(), arena_ptr->Mapped().data(), span); // PREFIX-FIX2: legacy fallback
				    }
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
				    // PREFIX-FIX1: A-region discriminator partition (guest vs
				    // record-time ident snapshot vs native arena post-state).
				    // The arena A span is [a_rel, a_rel+256) inside the compared
				    // span by construction (arena_end >= a_base+256); guard anyway.
				    NativeBackend::PrefixScanACompareDiscrimination a_disc {};
				    const uint32_t a_disc_base = static_cast<uint32_t>(a_rel / sizeof(uint32_t));
				    const uint32_t a_disc_words =
				        (a_rel + 256 <= span) ? 64u : 0u; // PREFIX-FIX1
				    if (a_disc_words != 0) {
					    a_disc = NativeBackend::ClassifyPrefixScanACompare(
					        ident_a_words.data(), guest.data() + a_disc_base,
					        native.data() + a_disc_base, a_disc_words); // PREFIX-FIX1
				    }
				    uint32_t pre_status = 0;
				    if (snapshot_posted && ok && status_slot_rel != 0) { // PRESTATUS-FIX: this dispatch's own word, snapshotted in-stream into the snapshot slot (Wait(tick)-proven and Invalidated with the guest read above); ok==waited on the snapshot path, so the slot is never read unproven
					    std::memcpy(&pre_status, snapshot_ptr->Mapped().data() + status_slot_rel,
					                NativeBackend::kPrefixScanPreambleStatusBytes); // PRESTATUS-FIX
				    } else { // PRESTATUS-FIX: legacy shared-word read (slot unavailable; or !ok, where the word is inert -- sampled into the gate only under ok below, as before)
					    status_ptr->Invalidate(0, NativeBackend::kPrefixScanPreambleStatusBytes);
					    std::memcpy(&pre_status, status_ptr->Mapped().data(),
					                NativeBackend::kPrefixScanPreambleStatusBytes);
				    } // PRESTATUS-FIX
				    const char* branch = merge ? "merge" : "init";
				    // PREFIX-WIRE: host-snapshot evidence names/count/source
				    // for this compare; not conflated with prestatus below.
				    const char* ev_branch   = NativeBackend::PrefixScanExecutionBranchName(evidence.execution_branch);
				    const char* ev_preamble = NativeBackend::PrefixScanPreambleBranchName(evidence.preamble_branch);
				    const char* ev_source   = NativeBackend::PrefixScanCountSourceName(evidence.count_source);
				    // GATE-FIX B2/M2: count ONLY ok compares; mismatched
				    // increments BEFORE compared (acq_rel). GATE-FIX2
				    // MAJOR-1: the gate re-loads mismatched after
				    // compared; this ordering plus the re-load narrows
				    // (does not eliminate -- see gate comment) the
				    // race window for a concurrent mismatch.
				    uint64_t n_compared = scan_shadow_compared.load(std::memory_order_acquire);
				    uint64_t n_mismatch = scan_shadow_mismatched.load(std::memory_order_acquire);
				    // PREFIX-ACT: artifact-tolerant classification (see the
				    // mode comment at the statics above). The signature is
				    // checked against the record-time ident snapshot and the
				    // A-region partition. HONEST LIMIT: this is a deliberate
				    // TRUST DECISION, not proof -- a native bug that failed
				    // to write where the guest PRESERVES input would also
				    // show guest == ident. It is accepted only because the
				    // native module correctness is independently multiply
				    // proven (asm-exact A+24 formula, SPIR-V/ACO store map
				    // == native preamble store list, host differential 3950
				    // cases / 8446 checks 0 failures), the mode is env opt-in
				    // and reversible, and every classification is logged.
				    // PREFIX-ACT2: artifact classification extracted to the pure
				    // helper ClassifyPrefixScanArtifact (prefixScan.h) with unit
				    // tests. Still gated on a Wait-proven compare (ok), the
				    // artifact-tolerant mode, and a full A image (a_disc_words).
				    // PREFIX-VALIDATE: artifact classification is also active in
				    // "validated" mode. The artifact predicate's honest limit (a
				    // native failed-to-write bug looks like a pre-state) is covered
				    // there by the independent reference: such a bug makes the
				    // expected/native word differ -> validated_mismatch, so the
				    // artifact trust decision no longer has to stand alone.
				    const bool artifact = ok && (evidence_mode_artifact_tolerant || // PREFIX-ACT2
				                                 evidence_mode_validated) &&       // PREFIX-VALIDATE
				        a_disc_words != 0 &&                                    // PREFIX-ACT2
				        NativeBackend::ClassifyPrefixScanArtifact(                   // PREFIX-ACT2
				            ident_a_words.data(), guest.data() + a_disc_base,        // PREFIX-ACT2
				            native.data() + a_disc_base, a_disc_words,               // PREFIX-ACT2
				            region_a, region_bpre, region_bscan);                    // PREFIX-ACT2
				    std::array<uint32_t, 64> capture_live_a {}; // PREFIX-ISO: PREFIX-TRIAGE live-now A when it ran
				    bool capture_live_ok = false; // PREFIX-ISO
				    if (ok) {
					    if (first != static_cast<uint32_t>(span / 4) && !artifact) { // PREFIX-ACT
						    n_mismatch =
						        scan_shadow_mismatched.fetch_add(1, std::memory_order_acq_rel) + 1;
					    }
					    if (artifact) { // PREFIX-ACT: classified ARTIFACT -- not ok, not mismatch
						    static std::atomic<uint64_t> artifact_logged {0}; // PREFIX-ACT
						    const uint64_t n_artifact =
						        scan_shadow_artifact.fetch_add(1, std::memory_order_acq_rel) + 1; // PREFIX-ACT
						    const uint64_t n_log =
						        artifact_logged.fetch_add(1, std::memory_order_relaxed) + 1; // PREFIX-ACT
						    if (n_log <= 8 || n_log % 64 == 0) { // PREFIX-ACT: first 8 then every 64th
							    // PREFIX-ACT2: per-word ident/native dump for the differing
							    // A words (same throttled dump shape as A-diff/A-tail). By
							    // construction guest == ident on every A word here, so
							    // ident/native is the complete artifact signature.
							    std::string artifact_dump; // PREFIX-ACT2
							    for (uint32_t w = 0; w < a_disc_words; ++w) { // PREFIX-ACT2
								    const uint32_t i_word = ident_a_words[w];          // PREFIX-ACT2
								    const uint32_t n_word = native[a_disc_base + w];   // PREFIX-ACT2
								    if (i_word == n_word) continue; // PREFIX-ACT2: differing words only
								    artifact_dump += fmt::format(" w{}:ident={:08x},native={:08x};", w, // PREFIX-ACT2
								                                 i_word, n_word); // PREFIX-ACT2
							    } // PREFIX-ACT2
							    LOGF("[prefixscan-shadow] ARTIFACT branch=%s tick=%llu " // PREFIX-ACT
							         "A_words=%u eq_native=%u eq_ident_only=%u neither=%u " // PREFIX-ACT
							         "dwordsA=%u dwordsBpre=%u dwordsBscan=%u " // PREFIX-ACT
							         "artifact=%llu compared=%llu real_mismatch=%llu mode=%s n=%llu " // PREFIX-ACT
							         "dump=%s\n", // PREFIX-ACT2
							         branch, static_cast<unsigned long long>(tick), a_disc.word_count, // PREFIX-ACT
							         a_disc.eq_native, a_disc.eq_ident_only, a_disc.neither, // PREFIX-ACT
							         region_a, region_bpre, region_bscan, // PREFIX-ACT
							         static_cast<unsigned long long>(n_artifact), // PREFIX-ACT
							         static_cast<unsigned long long>(n_compared), // PREFIX-ACT
							         static_cast<unsigned long long>(n_mismatch), // PREFIX-ACT
							         evidence_mode_name, static_cast<unsigned long long>(n_log), // PREFIX-ACT
							         artifact_dump.c_str()); // PREFIX-ACT2
						    } // PREFIX-ACT
					    } else {
						    n_compared =
						        scan_shadow_compared.fetch_add(1, std::memory_order_acq_rel) + 1;
					    }
				    } else {
					    static std::atomic<uint64_t> compare_failed {0}; // GATE-FIX B2
					    const uint64_t n_failed =
					        compare_failed.fetch_add(1, std::memory_order_relaxed) + 1;
					    if (n_failed <= 8 || n_failed % 64 == 0) {
						    LOGF("[prefixscan-shadow] compare-failed tick=%llu "
						         "compared=%llu mismatched=%llu ok=0 n_failed=%llu\n",
						         static_cast<unsigned long long>(tick),
						         static_cast<unsigned long long>(n_compared),
						         static_cast<unsigned long long>(n_mismatch),
						         static_cast<unsigned long long>(n_failed));
					    }
				    }
				    // PRESTATUS-GATE: sample this compare's prestatus
				    // into the per-shape aggregate. PRESTATUS-FIX:
				    // pre_status is normally this dispatch's OWN
				    // word, copied in-stream from scan_status into
				    // the snapshot status slot immediately after
				    // the native preamble recorded (see the
				    // recording site above) and read here after
				    // Wait(tick) + Invalidate, so an intervening
				    // REPLACE-arm preamble overwriting the shared
				    // word between recording and this deferred
				    // read can no longer pollute the sample:
				    // consec_ok increments only from this shape's
				    // own ok status, and a prestatus-fail line is
				    // attributable to this dispatch. Residual
				    // (fallback only): when the slot is unavailable
				    // (no caller out-slot, or span+260 exceeds the
				    // 4MiB snapshot buffer; status_slot_rel==0) the
				    // legacy shared-word read above is used and
				    // the pre-existing pollution window remains
				    // (polluted nonzero fails closed; polluted ok
				    // on a hard-gate shadow still surfaces as a
				    // mismatch above, evidence gate). Only an ok
				    // (Wait-proven) compare is a sample: !ok proves
				    // nothing about the word (stale/never-written).
				    // Any nonzero status -- hard gate OR soft
				    // count/scan-enable divergence bit -- resets the
				    // shape's consecutive-ok run to zero.
				    if (ok && status_slot_rel != 0) { // PRESTATUS-GATE; PRESTATUS-FIX-REVIEW: slot-required -- shared-word fallback never samples (fail-closed)
					    if (pre_status == NativeBackend::kPrefixScanPreambleStatusOk) { // PRESTATUS-GATE
						    prestatus_consec_ok[prestatus_shape].fetch_add(1, std::memory_order_acq_rel); // PRESTATUS-GATE
						    prestatus_ok_samples.fetch_add(1, std::memory_order_relaxed); // PRESTATUS-GATE
					    } else { // PRESTATUS-GATE
						    prestatus_consec_ok[prestatus_shape].store(0, std::memory_order_acq_rel); // PRESTATUS-GATE
						    prestatus_fail_by_shape[prestatus_shape].fetch_add(1, std::memory_order_acq_rel); // PRESTATUS-GATE
						    const uint64_t n_pre_fail = prestatus_fail_samples.fetch_add(1, std::memory_order_relaxed) + 1; // PRESTATUS-GATE
						    if (n_pre_fail <= 8 || n_pre_fail % 64 == 0) { // PRESTATUS-GATE
							    LOGF("[prefixscan-shadow] prestatus-fail branch=%s shape=%u status=%s(0x%x) "
							         "tick=%llu compared=%llu mismatched=%llu n=%llu\n", // PRESTATUS-GATE // PREFIX-ACT2: branch is part of the shape key
							         branch, prestatus_shape, NativeBackend::PrefixScanPreambleStatusName(pre_status), pre_status, // PRESTATUS-GATE // PREFIX-ACT2
							         static_cast<unsigned long long>(tick), // PRESTATUS-GATE
							         static_cast<unsigned long long>(n_compared), // PRESTATUS-GATE
							         static_cast<unsigned long long>(n_mismatch), // PRESTATUS-GATE
							         static_cast<unsigned long long>(n_pre_fail)); // PRESTATUS-GATE
						    } // PRESTATUS-GATE
					    } // PRESTATUS-GATE
				    } // PRESTATUS-GATE
				    if (ok && first == span / 4) {
					    if (n_compared <= 8) {
						    LOGF("[prefixscan-shadow] match branch=%s count=%u span=%llu "
							         "tick=%llu compared=%llu mismatched=%llu prestatus=%s(0x%x) "
							         "ev_branch=%s ev_preamble=%s ev_count=%u ev_count_src=%s "
							         "ev_count_proven=%d ev_magic=%d ev_scan_cap_ok=%d "
							         "ev_bpre_span=%llu ev_bscan_span=%llu\n",
							     branch, count, static_cast<unsigned long long>(span),
							     static_cast<unsigned long long>(tick),
							     static_cast<unsigned long long>(n_compared),
							     static_cast<unsigned long long>(n_mismatch),
							     NativeBackend::PrefixScanPreambleStatusName(pre_status), pre_status,
							     // PREFIX-WIRE: appended evidence fields (prestatus unchanged above).
							     ev_branch, ev_preamble, evidence.count, ev_source,
							     evidence.count_proven() ? 1 : 0,
							     evidence.proofs.magic_pair_equal ? 1 : 0,
							     evidence.proofs.scan_capacity_sufficient ? 1 : 0,
							     static_cast<unsigned long long>(evidence.b_pre_span_bytes),
							     static_cast<unsigned long long>(evidence.b_scan_span_bytes));
					    }
				    } else if (!artifact) { // PREFIX-ACT: artifact samples log the ARTIFACT line, not MISMATCH
					    const uint64_t byte_off = uint64_t {first} * 4;
					    const char* region =
					        byte_off >= a_rel && byte_off < a_rel + 256 ? "A" :
					        byte_off >= bpre_rel && byte_off < bpre_rel + 128 ? "Bpre" : "Bscan";
					    const uint64_t region_off =
					        byte_off >= a_rel && byte_off < a_rel + 256 ? byte_off - a_rel :
					        byte_off >= bpre_rel && byte_off < bpre_rel + 128 ? byte_off - bpre_rel :
					        byte_off - bscan_rel;
					    // GATE-FIX B2: n_mismatch was already incremented
					    // (pre-compared) above iff ok; !ok compares count
					    // nothing and log only via compare-failed above.
					    if (ok && (n_mismatch <= 64 || n_mismatch % 64 == 0)) {
						    LOGF("[prefixscan-shadow] MISMATCH branch=%s region=%s off=%llu "
							         "count=%u span=%llu first_dword=%u guest=0x%08x native=0x%08x "
							         "tick=%llu compared=%llu mismatched=%llu ok=%d "
							         "dwordsA=%u dwordsBpre=%u dwordsBscan=%u prestatus=%s(0x%x) "
							         "ev_branch=%s ev_preamble=%s ev_count=%u ev_count_src=%s "
							         "ev_count_proven=%d ev_magic=%d ev_scan_cap_ok=%d "
							         "ev_bpre_span=%llu ev_bscan_span=%llu\n",
							     branch, region, static_cast<unsigned long long>(region_off), count,
							     static_cast<unsigned long long>(span), first, guest[first],
							     native[first], static_cast<unsigned long long>(tick),
							     static_cast<unsigned long long>(n_compared),
							     static_cast<unsigned long long>(n_mismatch), ok ? 1 : 0, region_a,
							     region_bpre, region_bscan,
							     NativeBackend::PrefixScanPreambleStatusName(pre_status), pre_status,
							     // PREFIX-WIRE: appended evidence fields (prestatus unchanged above).
							     ev_branch, ev_preamble, evidence.count, ev_source,
							     evidence.count_proven() ? 1 : 0,
							     evidence.proofs.magic_pair_equal ? 1 : 0,
							     evidence.proofs.scan_capacity_sufficient ? 1 : 0,
							     static_cast<unsigned long long>(evidence.b_pre_span_bytes),
							     static_cast<unsigned long long>(evidence.b_scan_span_bytes));
						    if (a_disc_words != 0) { // PREFIX-FIX1 discriminator (same throttle as MISMATCH above)
							    std::string a_dump; // PREFIX-FIX1
							    uint32_t    a_shown = 0; // PREFIX-FIX1
							    for (uint32_t w = 0; w < a_disc_words && a_shown < 64; ++w) { // PREFIX-FIX1 // PREFIX-FIX6: full A-word dump (was 12) so neither-class words past w12 are identifiable (throttle above unchanged)
								    const uint32_t g_word = guest[a_disc_base + w]; // PREFIX-FIX1
								    const uint32_t n_word = native[a_disc_base + w]; // PREFIX-FIX1
								    if (g_word == n_word) continue; // PREFIX-FIX1
								    const char* cls = g_word == ident_a_words[w] ? "I" : "X"; // PREFIX-FIX1: I=guest==ident, X=neither
								    a_dump += fmt::format(" w{}:ident={:08x},guest={:08x},native={:08x},{};", w, // PREFIX-FIX1
								                          ident_a_words[w], g_word, n_word, cls); // PREFIX-FIX1
								    ++a_shown; // PREFIX-FIX1
							    }
							    LOGF("[prefixscan-shadow] A-diff PREFIX-FIX1 tick=%llu a_words=%u "
							         "eq_native=%u eq_ident_only=%u neither=%u mismatched=%u dump=%s\n", // PREFIX-FIX1
							         static_cast<unsigned long long>(tick), a_disc.word_count, // PREFIX-FIX1
							         a_disc.eq_native, a_disc.eq_ident_only, a_disc.neither, // PREFIX-FIX1
							         a_disc.mismatched(), a_dump.c_str()); // PREFIX-FIX1
							    // PREFIX-TRIAGE: decisive 4-way A-region dump. The three
							    // candidate root causes are separated by reading the LIVE
							    // guest A range once more AFTER Wait(tick) proved the
							    // dispatch segment executed:
							    //   ident    = record-time guest backing snapshot (pre-state)
							    //   snapshot = post-dispatch copy of the SELECTED A twin (guest[])
							    //   live_now = live guest backing at a_base read now (this download)
							    //   native   = arena A post-state (native preamble/scan)
							    // Per-word signature (I/S/L/N) -> conclusion:
							    //   L==I (pre-state at drain)         -> (i) ordering: guest not executed
							    //   L==N-ish post, S!=L              -> (ii) snapshot stale/misplaced
							    //   L==S==I, N!=I                    -> (i) or (ii), cannot separate
							    //   L!=I && L!=N && L!=S              -> (iii) snapshot source twin wrong
							    //   L==S!=I, L!=N                    -> native side / arena twin differs
							    // Read-only diagnostic: allow_register=false so it never
							    // registers guest writes; counters/gate accounting are
							    // untouched. Runs only inside the existing MISMATCH-log
							    // throttle, so the +1 download stays sampled 1/64.
							    std::array<uint32_t, 64> live_a_words {}; // PREFIX-TRIAGE
							    bool live_ok = CompareSyncDownload(*cache_ptr, *scheduler_ptr, a_base, 256, tick, false); // PREFIX-TRIAGE: extra read after Wait(tick), never register
							    live_ok = LibKernel::Memory::TryReadBacking(a_base, live_a_words.data(), sizeof(live_a_words)) && live_ok; // PREFIX-TRIAGE
							    capture_live_a  = live_a_words; // PREFIX-ISO: reuse the proven live-now A read for the capture
							    capture_live_ok = live_ok;      // PREFIX-ISO
							    uint32_t live_eq_ident = 0, live_eq_native = 0, live_eq_snapshot = 0; // PREFIX-TRIAGE
							    std::string triage_dump; // PREFIX-TRIAGE
							    uint32_t    triage_shown = 0; // PREFIX-TRIAGE
							    for (uint32_t w = 0; w < a_disc_words; ++w) { // PREFIX-TRIAGE
								    const uint32_t i_word = ident_a_words[w];        // PREFIX-TRIAGE
								    const uint32_t s_word = guest[a_disc_base + w];  // PREFIX-TRIAGE
								    const uint32_t l_word = live_a_words[w];         // PREFIX-TRIAGE
								    const uint32_t n_word = native[a_disc_base + w]; // PREFIX-TRIAGE
								    if (live_ok) {                                  // PREFIX-TRIAGE
									    if (l_word == i_word) ++live_eq_ident;       // PREFIX-TRIAGE
									    if (l_word == n_word) ++live_eq_native;      // PREFIX-TRIAGE
									    if (l_word == s_word) ++live_eq_snapshot;    // PREFIX-TRIAGE
								    }                                               // PREFIX-TRIAGE
								    if (i_word == s_word && s_word == l_word && l_word == n_word) continue; // PREFIX-TRIAGE
								    if (live_ok && triage_shown < 64) {              // PREFIX-TRIAGE: never print an unproven live word
									    triage_dump += fmt::format(" w{}:{:08x}/{:08x}/{:08x}/{:08x};", w, i_word, s_word, l_word, n_word); // PREFIX-TRIAGE: w:ident/snapshot/live/native
									    ++triage_shown;                             // PREFIX-TRIAGE
								    }                                               // PREFIX-TRIAGE
							    }                                                   // PREFIX-TRIAGE
							    if (!live_ok) triage_dump = "<live-unavailable>"; // PREFIX-TRIAGE
							    LOGF("[prefixscan-shadow] A-triage PREFIX-TRIAGE tick=%llu branch=%s merge=%d " // PREFIX-TRIAGE
							         "live_ok=%d words=%u live_eq_ident=%u live_eq_native=%u live_eq_snapshot=%u dump=%s\n", // PREFIX-TRIAGE
							         static_cast<unsigned long long>(tick), branch, merge ? 1 : 0, // PREFIX-TRIAGE
							         live_ok ? 1 : 0, a_disc_words, live_eq_ident, live_eq_native, // PREFIX-TRIAGE
							         live_eq_snapshot, triage_dump.c_str()); // PREFIX-TRIAGE
							    // PREFIX-FIX7: raw A-copy tail w32..47, ALL words (not only
							    // mismatches): fmt w:ident/guest/native. Distinguishes a
							    // stale-zero twin (guest==native==0 while ident nonzero) from
							    // a genuine zero tail write (ident also zero) and shows which
							    // tail words the overlay never touches. Same MISMATCH throttle
							    // as above, A-region mismatches only.
							    if (region_a != 0) { // PREFIX-FIX7
								    std::string a_tail; // PREFIX-FIX7
								    for (uint32_t w = 32; w < 48; ++w) { // PREFIX-FIX7
									    a_tail += fmt::format("{}{}:{:08x}/{:08x}/{:08x}", // PREFIX-FIX7
									                         w == 32 ? "" : " ", w, ident_a_words[w], // PREFIX-FIX7
									                         guest[a_disc_base + w], native[a_disc_base + w]); // PREFIX-FIX7
								    } // PREFIX-FIX7
								    LOGF("[prefixscan-shadow] A-tail PREFIX-FIX7 tick=%llu "
								         "fmt=w:ident/guest/native tail=%s\n", // PREFIX-FIX7
								         static_cast<unsigned long long>(tick), a_tail.c_str()); // PREFIX-FIX7
							    } // PREFIX-FIX7
						    }
					    }
				    }
				    // PREFIX-VALIDATE: in-process reference validation of the native output.
				    // Runs only on a Wait-proven compare (ok) whose in-stream stage
				    // copies exist. The reference consumes exactly the inputs the
				    // native op consumed: A/B_pre/B_scan staged from the same guest
				    // bindings (composed in the arena pre-copy order A, B_pre,
				    // B_scan) and count/s2/q32/q80 from the same downloaded A
				    // snapshot the preamble push constants used. Expected A image +
				    // B_scan prefix come from SimulatePrefixScanPreambleGpu (the
				    // CPU mirror of the preamble shader) and PrefixScanHostReference
				    // (sequential exclusive scan), then compare word-exact with the
				    // native arena output. HONEST LIMIT: the CPU mirror shares the
				    // shader SPEC source with the GPU implementation, so a match is
				    // model-vs-GPU agreement, not a fully independent oracle; the
				    // capture-replay tool remains the fully independent oracle.
				    if (validate_enabled && ok) { // PREFIX-VALIDATE
					    if (!stage_ok || (run_scan && !stage_bscan_copied)) { // PREFIX-VALIDATE
						    static std::atomic<uint64_t> validate_skipped {0}; // PREFIX-VALIDATE
						    const uint64_t n_skip = validate_skipped.fetch_add(1, std::memory_order_relaxed) + 1; // PREFIX-VALIDATE
						    if (n_skip <= 8 || n_skip % 64 == 0) { // PREFIX-VALIDATE
							    LOGF("[prefixscan-validate] skip tick=%llu stage_ok=%d bscan_copied=%d run_scan=%d n=%llu\n", // PREFIX-VALIDATE
							         static_cast<unsigned long long>(tick), stage_ok ? 1 : 0, // PREFIX-VALIDATE
							         stage_bscan_copied ? 1 : 0, run_scan ? 1 : 0, // PREFIX-VALIDATE
							         static_cast<unsigned long long>(n_skip)); // PREFIX-VALIDATE
						    } // PREFIX-VALIDATE
					    } else { // PREFIX-VALIDATE
						    const uint32_t scan_cap = run_scan // PREFIX-VALIDATE: same span-derived cap the preamble push used
						        ? static_cast<uint32_t>(std::min<uint64_t>((span - bscan_rel) / 4, UINT32_MAX)) // PREFIX-VALIDATE
						        : 0u; // PREFIX-VALIDATE
						    const uint64_t stage_bytes = std::max<uint64_t>( // PREFIX-VALIDATE
						        uint64_t {kCaptureBpreOffset} + 128u, // PREFIX-VALIDATE
						        run_scan ? uint64_t {kCaptureBscanOffset} + uint64_t {count} * 4u : uint64_t {0}); // PREFIX-VALIDATE
						    capture_stage->Invalidate(0, stage_bytes); // PREFIX-VALIDATE
						    std::array<uint32_t, 64> stage_a {}; // PREFIX-VALIDATE
						    std::array<uint32_t, 32> stage_bpre {}; // PREFIX-VALIDATE
						    std::vector<uint32_t>   stage_bscan(run_scan ? count : 0u); // PREFIX-VALIDATE
						    std::memcpy(stage_a.data(), capture_stage->Mapped().data() + kCaptureAOffset, sizeof(stage_a)); // PREFIX-VALIDATE
						    std::memcpy(stage_bpre.data(), capture_stage->Mapped().data() + kCaptureBpreOffset, sizeof(stage_bpre)); // PREFIX-VALIDATE
						    if (run_scan) { // PREFIX-VALIDATE
							    std::memcpy(stage_bscan.data(), capture_stage->Mapped().data() + kCaptureBscanOffset, // PREFIX-VALIDATE
							                size_t {count} * 4u); // PREFIX-VALIDATE
						    } // PREFIX-VALIDATE
						    // Arena pre-state, copy order A -> B_pre -> B_scan (a
						    // later copy wins an overlap), then the preamble.
						    std::vector<uint32_t> flat(span / 4, 0u); // PREFIX-VALIDATE
						    std::memcpy(flat.data() + a_rel / 4, stage_a.data(), sizeof(stage_a)); // PREFIX-VALIDATE
						    std::memcpy(flat.data() + bpre_rel / 4, stage_bpre.data(), sizeof(stage_bpre)); // PREFIX-VALIDATE
						    if (run_scan) { // PREFIX-VALIDATE
							    std::memcpy(flat.data() + bscan_rel / 4, stage_bscan.data(), size_t {count} * 4u); // PREFIX-VALIDATE
						    } // PREFIX-VALIDATE
						    NativeBackend::PrefixScanPreambleGpuInputs sim_in {}; // PREFIX-VALIDATE
						    sim_in.host_count             = count; // PREFIX-VALIDATE
						    sim_in.scan_capacity_elems    = scan_cap; // PREFIX-VALIDATE
						    sim_in.host_q32               = capture_q32; // PREFIX-VALIDATE
						    sim_in.host_q80               = capture_q80; // PREFIX-VALIDATE
						    sim_in.predicted_scan_enabled = capture_s2; // PREFIX-VALIDATE
						    sim_in.bpre_eff_rel_a_bytes   = static_cast<int64_t>(bpre_rel) - // PREFIX-VALIDATE
						        static_cast<int64_t>(a_rel); // PREFIX-VALIDATE
						    const uint32_t sim_status = NativeBackend::SimulatePrefixScanPreambleGpu( // PREFIX-VALIDATE
						        flat.data(), static_cast<uint64_t>(flat.size()), // PREFIX-VALIDATE
						        static_cast<uint32_t>(a_rel / 4), sim_in); // PREFIX-VALIDATE
						    std::vector<uint32_t> expected_bscan(run_scan ? count : 0u); // PREFIX-VALIDATE
						    if (run_scan) { // PREFIX-VALIDATE
							    // Scan input = post-preamble B_scan image (the guest scan
							    // runs after the preamble and may overlap its stores).
							    NativeBackend::PrefixScanHostReference(flat.data() + bscan_rel / 4, // PREFIX-VALIDATE
							                                           expected_bscan.data(), count); // PREFIX-VALIDATE
							    // Scan stores last in guest order: fold them into the A
							    // image too so an overlapping A region compares scan-final.
							    std::memcpy(flat.data() + bscan_rel / 4, expected_bscan.data(), size_t {count} * 4u); // PREFIX-VALIDATE
						    } // PREFIX-VALIDATE
						    uint32_t    a_diff     = 0; // PREFIX-VALIDATE
						    uint32_t    bscan_diff = 0; // PREFIX-VALIDATE
						    std::string diff_dump; // PREFIX-VALIDATE
						    for (uint32_t w = 0; w < 64; ++w) { // PREFIX-VALIDATE
							    const uint32_t exp = flat[static_cast<size_t>(a_rel / 4) + w]; // PREFIX-VALIDATE
							    const uint32_t got = native[static_cast<size_t>(a_rel / 4) + w]; // PREFIX-VALIDATE
							    if (exp == got) continue; // PREFIX-VALIDATE
							    ++a_diff; // PREFIX-VALIDATE
							    if (a_diff <= 8) { // PREFIX-VALIDATE
								    diff_dump += fmt::format(" A{}:exp={:08x},native={:08x};", w, exp, got); // PREFIX-VALIDATE
							    } // PREFIX-VALIDATE
						    } // PREFIX-VALIDATE
						    for (uint32_t w = 0; run_scan && w < count; ++w) { // PREFIX-VALIDATE
							    const uint32_t exp = expected_bscan[w]; // PREFIX-VALIDATE
							    const uint32_t got = native[static_cast<size_t>(bscan_rel / 4) + w]; // PREFIX-VALIDATE
							    if (exp == got) continue; // PREFIX-VALIDATE
							    ++bscan_diff; // PREFIX-VALIDATE
							    if (bscan_diff <= 8) { // PREFIX-VALIDATE
								    diff_dump += fmt::format(" B{}:exp={:08x},native={:08x};", w, exp, got); // PREFIX-VALIDATE
							    } // PREFIX-VALIDATE
						    } // PREFIX-VALIDATE
						    const bool full_match = sim_status == NativeBackend::kPrefixScanPreambleStatusOk && // PREFIX-VALIDATE
						                            a_diff == 0 && bscan_diff == 0; // PREFIX-VALIDATE
						    if (full_match) { // PREFIX-VALIDATE
							    const uint64_t n_validated = scan_validated.fetch_add(1, std::memory_order_relaxed) + 1; // PREFIX-VALIDATE
							    if (n_validated <= 8 || n_validated % 64 == 0) { // PREFIX-VALIDATE
								    LOGF("[prefixscan-validate] VALIDATED branch=%s tick=%llu count=%u scan=%d " // PREFIX-VALIDATE
								         "merge=%d a_words=64 bscan_words=%u validated=%llu validated_mismatch=%llu n=%llu\n", // PREFIX-VALIDATE
								         merge ? "merge" : "init", static_cast<unsigned long long>(tick), count, // PREFIX-VALIDATE
								         run_scan ? 1 : 0, merge ? 1 : 0, run_scan ? count : 0u, // PREFIX-VALIDATE
								         static_cast<unsigned long long>(n_validated), // PREFIX-VALIDATE
								         static_cast<unsigned long long>(scan_validated_mismatch.load(std::memory_order_acquire)), // PREFIX-VALIDATE
								         static_cast<unsigned long long>(n_validated)); // PREFIX-VALIDATE
							    } // PREFIX-VALIDATE
						    } else { // PREFIX-VALIDATE
							    const uint64_t n_mismatch = scan_validated_mismatch.fetch_add(1, std::memory_order_acq_rel) + 1; // PREFIX-VALIDATE
							    if (n_mismatch <= 8 || n_mismatch % 64 == 0) { // PREFIX-VALIDATE
								    LOGF("[prefixscan-validate] VERDICT branch=%s tick=%llu count=%u scan=%d merge=%d " // PREFIX-VALIDATE
								         "status=%s(0x%x) a_diff=%u bscan_diff=%u validated=%llu validated_mismatch=%llu diffs=%s\n", // PREFIX-VALIDATE
								         merge ? "merge" : "init", static_cast<unsigned long long>(tick), count, // PREFIX-VALIDATE
								         run_scan ? 1 : 0, merge ? 1 : 0, // PREFIX-VALIDATE
								         NativeBackend::PrefixScanPreambleStatusName(sim_status), sim_status, // PREFIX-VALIDATE
								         a_diff, bscan_diff, // PREFIX-VALIDATE
								         static_cast<unsigned long long>(scan_validated.load(std::memory_order_acquire)), // PREFIX-VALIDATE
								         static_cast<unsigned long long>(n_mismatch), diff_dump.c_str()); // PREFIX-VALIDATE
							    } // PREFIX-VALIDATE
						    } // PREFIX-VALIDATE
					    } // PREFIX-VALIDATE
				    } // PREFIX-VALIDATE
				    if (capture_enabled && ok) { // PREFIX-ISO: append one synchronized record (Wait-proven only)
					    const uint32_t captured_bscan_words = stage_bscan_copied ? count : 0u; // PREFIX-ISO // PREFIX-VALIDATE: shared flag
					    uint64_t stage_bytes = kCaptureBpreOffset + 128; // PREFIX-ISO
					    if (captured_bscan_words != 0) { // PREFIX-ISO
						    stage_bytes = std::max<uint64_t>(stage_bytes, // PREFIX-ISO
						                                     kCaptureBscanOffset + uint64_t {captured_bscan_words} * 4); // PREFIX-ISO
					    }
					    capture_stage->Invalidate(0, stage_bytes); // PREFIX-ISO
					    std::array<uint32_t, 64> stage_a {};    // PREFIX-ISO
					    std::array<uint32_t, 32> stage_bpre {}; // PREFIX-ISO
					    std::vector<uint32_t>   stage_bscan(captured_bscan_words); // PREFIX-ISO
					    std::memcpy(stage_a.data(), capture_stage->Mapped().data() + kCaptureAOffset, sizeof(stage_a)); // PREFIX-ISO
					    std::memcpy(stage_bpre.data(), capture_stage->Mapped().data() + kCaptureBpreOffset, // PREFIX-ISO
					                sizeof(stage_bpre)); // PREFIX-ISO
					    if (captured_bscan_words != 0) { // PREFIX-ISO
						    std::memcpy(stage_bscan.data(), capture_stage->Mapped().data() + kCaptureBscanOffset, // PREFIX-ISO
						                size_t {captured_bscan_words} * 4); // PREFIX-ISO
					    }
					    const uint32_t native_a_words     = a_disc_words == 64 ? 64u : 0u; // PREFIX-ISO
					    const uint32_t native_bscan_words = captured_bscan_words; // PREFIX-ISO
					    const uint32_t guest_a_words = capture_live_ok ? 64u : (a_disc_words == 64 ? 64u : 0u); // PREFIX-ISO
					    uint32_t capture_flags = 1u << 8; // PREFIX-ISO: kFlagWaitProven (guard above)
					    if (run_scan) capture_flags |= 1u << 0; // PREFIX-ISO kFlagRunScan
					    if (capture_s2) capture_flags |= 1u << 1; // PREFIX-ISO kFlagS2
					    if (merge) capture_flags |= 1u << 2; // PREFIX-ISO kFlagMerge
					    if (status_slot_rel != 0) capture_flags |= 1u << 3; // PREFIX-ISO kFlagStatusSlot
					    if (guest_a_words != 0 && !capture_live_ok) capture_flags |= 1u << 4; // PREFIX-ISO kFlagGuestSnapshot
					    if (capture_live_ok) capture_flags |= 1u << 5; // PREFIX-ISO kFlagGuestLive
					    if (captured_bscan_words != 0) capture_flags |= 1u << 6; // PREFIX-ISO kFlagBscanCopied
					    capture_flags |= 1u << 7; // PREFIX-ISO kFlagBpreCopied

					    static std::mutex capture_mutex; // PREFIX-ISO
					    static std::ofstream capture_out; // PREFIX-ISO
					    static uint32_t capture_records = 0; // PREFIX-ISO
					    static bool capture_init = false, capture_dead = false; // PREFIX-ISO
					    std::lock_guard<std::mutex> capture_lock(capture_mutex); // PREFIX-ISO
					    if (!capture_init) { // PREFIX-ISO
						    capture_init = true; // PREFIX-ISO
						    capture_out.open(capture_path, std::ios::binary | std::ios::trunc); // PREFIX-ISO
						    if (!capture_out) { // PREFIX-ISO
							    capture_dead = true; // PREFIX-ISO
						    } else { // PREFIX-ISO
							    LOGF("[prefixscan-capture] PREFIX-ISO file=%s max_records=%u\n", // PREFIX-ISO
							         capture_path.c_str(), kCaptureMaxRecords); // PREFIX-ISO
							    const uint32_t file_header[4] {0x31435350u, 1u, 0u, 0u}; // PREFIX-ISO: "PSC1", version 1
							    capture_out.write(reinterpret_cast<const char*>(file_header), sizeof(file_header)); // PREFIX-ISO
						    }
					    }
					    if (!capture_dead && capture_records < kCaptureMaxRecords) { // PREFIX-ISO
						    const auto put32 = [&](uint32_t v) { // PREFIX-ISO
							    capture_out.write(reinterpret_cast<const char*>(&v), 4); // PREFIX-ISO
						    }; // PREFIX-ISO
						    const auto put64 = [&](uint64_t v) { // PREFIX-ISO
							    capture_out.write(reinterpret_cast<const char*>(&v), 8); // PREFIX-ISO
						    }; // PREFIX-ISO
						    const auto put_words = [&](const uint32_t* p, uint32_t n) { // PREFIX-ISO
							    if (n != 0) capture_out.write(reinterpret_cast<const char*>(p), std::streamsize {n} * 4); // PREFIX-ISO
						    }; // PREFIX-ISO
						    put32(0x32435350u);          // PREFIX-ISO record magic "PSC2"
						    put32(88u);                  // PREFIX-ISO header bytes
						    put32(capture_flags);        // PREFIX-ISO
						    put32(pre_status);           // PREFIX-ISO preamble status word (prestatus slot)
						    put32(count);                // PREFIX-ISO
						    put32(capture_s2 ? 1u : 0u);  // PREFIX-ISO
						    put32(64u);                  // PREFIX-ISO A input words
						    put32(64u);                  // PREFIX-ISO ident A words
						    put32(32u);                  // PREFIX-ISO B_pre input words
						    put32(captured_bscan_words); // PREFIX-ISO B_scan input words
						    put32(native_a_words);       // PREFIX-ISO
						    put32(native_bscan_words);   // PREFIX-ISO
						    put32(guest_a_words);        // PREFIX-ISO
						    put64(tick);                 // PREFIX-ISO
						    put64(capture_q32);          // PREFIX-ISO
						    put64(capture_q80);          // PREFIX-ISO
						    put32(run_scan ? static_cast<uint32_t>( // PREFIX-ISO: B_scan capacity at record time
						              std::min<uint64_t>((span - bscan_rel) / 4, UINT32_MAX)) : 0u); // PREFIX-ISO
						    put32(0u); put32(0u); // PREFIX-ISO reserved
						    put_words(stage_a.data(), 64);       // PREFIX-ISO A input (arena pre-copy source)
						    put_words(ident_a_words.data(), 64); // PREFIX-ISO record-time ident A
						    put_words(stage_bpre.data(), 32);     // PREFIX-ISO B_pre input
						    put_words(stage_bscan.data(), captured_bscan_words); // PREFIX-ISO B_scan input
						    put_words(native_a_words != 0 ? native.data() + a_disc_base : nullptr, // PREFIX-ISO
						              native_a_words); // PREFIX-ISO
						    put_words(native_bscan_words != 0 ? native.data() + bscan_rel / 4 : nullptr, // PREFIX-ISO
						              native_bscan_words); // PREFIX-ISO
						    if (guest_a_words != 0) { // PREFIX-ISO
							    put_words(capture_live_ok ? capture_live_a.data() : guest.data() + a_disc_base, // PREFIX-ISO
							              guest_a_words); // PREFIX-ISO
						    }
						    ++capture_records; // PREFIX-ISO
						    capture_out.flush(); // PREFIX-ISO: one bounded record at a time survives a crash
						    if (!capture_out) capture_dead = true; // PREFIX-ISO: stop on write failure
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
		// GATE-FIX B2: evidence threshold BEFORE recording (sampled
		// dispatches above stay shadow+guest and are the only source
		// of compares, by construction). Loads are acquire-order,
		// mismatched first (M2): require >=64 ok compares, 0 mismatches.
		// GATE-FIX2 MAJOR-1: double-check -- mismatched is re-loaded
		// after compared and must still be 0. Residual race (honest):
		// a deferred compare whose mismatched increment lands AFTER
		// the final re-load is not seen by this decision; the window
		// is narrowed to that post-final-load interval, not eliminated.
		{
			const uint64_t evidence_mismatched_first = // GATE-FIX2 MAJOR-1
			    scan_shadow_mismatched.load(std::memory_order_acquire); // GATE-FIX B2/M2
			const uint64_t evidence_compared =
			    scan_shadow_compared.load(std::memory_order_acquire); // GATE-FIX B2/M2
			const uint64_t evidence_artifact = // PREFIX-ACT: monotonic threshold, single load is enough
			    scan_shadow_artifact.load(std::memory_order_acquire); // PREFIX-ACT
			const uint64_t evidence_validated = // PREFIX-VALIDATE: monotonic positive evidence
			    scan_validated.load(std::memory_order_acquire); // PREFIX-VALIDATE
			const uint64_t evidence_validated_mismatch = // PREFIX-VALIDATE
			    scan_validated_mismatch.load(std::memory_order_acquire); // PREFIX-VALIDATE
			const uint64_t evidence_mismatched = // GATE-FIX2 MAJOR-1: re-load
			    scan_shadow_mismatched.load(std::memory_order_acquire);
			// PREFIX-ACT2: the positive bar stays the historical >=64 ok
			// compares in BOTH artifact modes (review MAJOR-1: artifacts are
			// zero positive evidence -- some "ok" samples may be both-pre-
			// state -- so an artifact classification may only stop poisoning
			// the mismatch count, never lower the ok bar). artifact-tolerant
			// additionally requires >=64 ARTIFACT samples AND 0 real
			// mismatches (double-loaded). strict is unchanged: >=64 ok
			// compares and 0 mismatches.
			// PREFIX-VALIDATE: mode "validated" is a DIFFERENT positive
			// signal -- >=8 word-exact agreements between the independent
			// CPU reference and the native output on real staged inputs --
			// and requires validated_mismatch == 0. It waives the ok bar
			// (documented rationale in the mode comment above) but the
			// common 0-real-mismatch conjunct and the prestatus gate below
			// still apply. Truth table:
			//   strict           : compared >= 64
			//   artifact-tolerant: compared >= 64 && artifact >= 64
			//   validated        : validated >= 8 && validated_mismatch == 0
			static constexpr uint64_t kEvidenceCompares = 64;         // PREFIX-ACT2
			static constexpr uint64_t kArtifactEvidenceSamples = 64;  // PREFIX-ACT2
			static constexpr uint64_t kValidatedEvidenceSamples = 8;  // PREFIX-VALIDATE
			const bool evidence_sufficient = evidence_mode_artifact_tolerant // PREFIX-ACT2
			    ? (evidence_artifact >= kArtifactEvidenceSamples &&          // PREFIX-ACT2
			       evidence_compared >= kEvidenceCompares)                   // PREFIX-ACT2
			    : evidence_mode_validated                                    // PREFIX-VALIDATE
			    ? (evidence_validated >= kValidatedEvidenceSamples &&        // PREFIX-VALIDATE
			       evidence_validated_mismatch == 0)                          // PREFIX-VALIDATE
			    : (evidence_compared >= kEvidenceCompares);                  // PREFIX-ACT2
			// PREFIX-ACT4 (run 6828): in validated mode the common
			// 0-real-mismatch conjunct must read validated_mismatch, NOT
			// scan_shadow_mismatched. The shadow readback compare is the
			// proven pre-state artifact (A1: guest snapshot is pre-state):
			// in 6828 all 8 validated samples incremented shadow_mismatched
			// (compared=8 mismatched=8) while the in-process reference
			// adjudicated them word-exact (validated=8,
			// validated_mismatch=0), so the old common conjunct could
			// NEVER clear in validated mode -- and after ACT3 routing no
			// new shadow compares accrue to clear it either. Strict and
			// artifact-tolerant modes keep the shadow conjunct unchanged
			// (double-loaded, GATE-FIX2); validated mode relies on
			// validated_mismatch==0 (in evidence_sufficient above, loaded
			// here as the conjunct) plus the per-shape prestatus gate.
			const bool shadow_mismatch_ok = evidence_mismatched_first == 0 && // GATE-FIX2 // PREFIX-ACT
			                                evidence_mismatched == 0;          // GATE-FIX2 // PREFIX-ACT4
			const bool mismatch_conjunct_ok = evidence_mode_validated // PREFIX-ACT4
			    ? (evidence_validated_mismatch == 0)                  // PREFIX-ACT4
			    : shadow_mismatch_ok;                                 // PREFIX-ACT4
			if (!evidence_sufficient || !mismatch_conjunct_ok) {      // GATE-FIX2 // PREFIX-ACT4
				note_fallback(NativeBackend::PrefixScanReject::InvalidArgument,
				              "shadow-evidence-gate"); // GATE-FIX B2
				const uint64_t n_logged =
				    scan_evidence_gate_logged.fetch_add(1, std::memory_order_relaxed) + 1;
				if (n_logged <= 8 || n_logged % 64 == 0) {
					LOGF("[prefixscan-replace] evidence-gate compared=%llu mismatched=%llu "
					     "artifact=%llu validated=%llu validated_mismatch=%llu mode=%s tick=%llu n=%llu\n", // PREFIX-ACT2: dedup -- mismatched IS the real-mismatch total (artifact samples are not counted there) // PREFIX-VALIDATE: validated fields
					     static_cast<unsigned long long>(evidence_compared),
					     static_cast<unsigned long long>(evidence_mismatched),
					     static_cast<unsigned long long>(evidence_artifact), // PREFIX-ACT
					     static_cast<unsigned long long>(evidence_validated), // PREFIX-VALIDATE
					     static_cast<unsigned long long>(evidence_validated_mismatch), // PREFIX-VALIDATE
					     evidence_mode_name,                                  // PREFIX-ACT
					     static_cast<unsigned long long>(scheduler.CurrentTick()),
					     static_cast<unsigned long long>(n_logged));
				}
				return NativeBackend::PrefixScanSiteOutcome::Guest;
			}
		}
		// PRESTATUS-GATE: second necessary condition (the evidence
		// gate above is unchanged and still checked first). The
		// REPLACE arm records the native op and suppresses the guest
		// dispatch, so a GPU-hard-gate return on THIS dispatch
		// (magic/pointer/NaN: no stores) would silently lose the
		// guest writes; the evidence gate only catches systematic
		// wrong-twin shapes via sampled mismatches. Require the
		// LAST K sampled compares for THIS resolution shape to all
		// report prestatus==ok (consecutive-ok run >= K, no failure
		// sampled since -- a failure stores 0, so run<K covers both
		// "last was failure" and "never sampled"). Double-load with
		// fail-total unchanged, mirroring GATE-FIX2's narrowing of
		// the concurrent-compare race (residual: a failure landing
		// after the final load is unseen by this decision, same
		// honest window as the evidence gate). KYTY_PREFIXSCAN_
		// PRESTATUS_GATE=0 (exact) skips this block entirely (legacy).
		if (prestatus_gate_enabled) { // PRESTATUS-GATE
			const uint64_t pre_consec_1 = prestatus_consec_ok[prestatus_shape].load(std::memory_order_acquire); // PRESTATUS-GATE
			const uint64_t pre_fail_1   = prestatus_fail_by_shape[prestatus_shape].load(std::memory_order_acquire); // PRESTATUS-GATE
			const uint64_t pre_consec_2 = prestatus_consec_ok[prestatus_shape].load(std::memory_order_acquire); // PRESTATUS-GATE
			const uint64_t pre_fail_2   = prestatus_fail_by_shape[prestatus_shape].load(std::memory_order_acquire); // PRESTATUS-GATE
			if (pre_consec_1 < kPrestatusGateK || pre_consec_2 < kPrestatusGateK || pre_fail_1 != pre_fail_2) { // PRESTATUS-GATE
				note_fallback(NativeBackend::PrefixScanReject::InvalidArgument, "prestatus-gate"); // PRESTATUS-GATE
				const uint64_t n_blocked = prestatus_gate_blocked.fetch_add(1, std::memory_order_relaxed) + 1; // PRESTATUS-GATE
				const uint64_t n_logged  = prestatus_gate_logged.fetch_add(1, std::memory_order_relaxed) + 1; // PRESTATUS-GATE
				if (n_logged <= 8 || n_logged % 64 == 0) { // PRESTATUS-GATE
					LOGF("[prefixscan-replace] prestatus-gate blocked branch=%s shape=%u consec_ok=%llu "
					     "fail=%llu K=%llu tick=%llu n=%llu\n", // PRESTATUS-GATE // PREFIX-ACT2: branch is part of the shape key
					     merge_branch ? "merge" : "init", // PREFIX-ACT2
					     prestatus_shape, // PRESTATUS-GATE
					     static_cast<unsigned long long>(pre_consec_2), // PRESTATUS-GATE
					     static_cast<unsigned long long>(pre_fail_2), // PRESTATUS-GATE
					     static_cast<unsigned long long>(kPrestatusGateK), // PRESTATUS-GATE
					     static_cast<unsigned long long>(scheduler.CurrentTick()), // PRESTATUS-GATE
					     static_cast<unsigned long long>(n_blocked)); // PRESTATUS-GATE
				} // PRESTATUS-GATE
				return NativeBackend::PrefixScanSiteOutcome::Guest; // PRESTATUS-GATE
			} // PRESTATUS-GATE
		} // PRESTATUS-GATE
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
		const auto pre_desc = make_preamble_desc(a_seg.buffer, a_seg.host_offset, a_seg.remaining,
		                                         bpre_seg.buffer, bpre_seg.host_offset, bpre_seg.remaining,
		                                         bscan_cap_elems);
		// GATE-FIX B3: pure host-side validation before recording;
		// reject -> note_fallback -> Guest (in-record checks remain).
		{
			NativeBackend::PrefixScanGpuCombinedDesc combined {};
			combined.preamble = pre_desc;
			combined.scan     = scan_desc;
			combined.run_scan = run_scan;
			NativeBackend::PrefixScanReject reject = NativeBackend::PrefixScanReject::None;
			if (!NativeBackend::ValidatePrefixScanGpuCombinedDesc(combined, preamble_pipeline,
			                                                      scan_pipeline, &reject)) {
				note_fallback(reject, "gpu-combined-desc-validate"); // GATE-FIX B3
				return NativeBackend::PrefixScanSiteOutcome::Guest;
			}
		}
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
		record_combined(pre_set, pre_desc, set, scan_desc);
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
		// PREFIX-WIRE: per-execution-branch replaced accounting (log-only).
		const uint64_t n_replaced_branch =
		    branch_replaced[ev_branch_idx].fetch_add(1, std::memory_order_relaxed) + 1;
		if (n_replaced <= 8 || n_replaced % 1000 == 0) {
			LOGF("[prefixscan-replace] replaced branch=%s scan=%d count=%u tick=%llu total=%llu "
			     "ev_branch=%s ev_preamble=%s ev_count=%u ev_count_src=%s "
			     "ev_count_proven=%d ev_magic=%d ev_scan_cap_ok=%d "
			     "ev_bpre_span=%llu ev_bscan_span=%llu br_replaced=%llu\n",
			     merge_branch ? "merge" : "init", s2 ? 1 : 0, count,
			     static_cast<unsigned long long>(
			         scheduler.CurrentTick()),
			     static_cast<unsigned long long>(n_replaced),
			     // PREFIX-WIRE: appended evidence fields (existing fields unchanged above).
			     NativeBackend::PrefixScanExecutionBranchName(evidence.execution_branch),
			     NativeBackend::PrefixScanPreambleBranchName(evidence.preamble_branch),
			     evidence.count,
			     NativeBackend::PrefixScanCountSourceName(evidence.count_source),
			     evidence.count_proven() ? 1 : 0,
			     evidence.proofs.magic_pair_equal ? 1 : 0,
			     evidence.proofs.scan_capacity_sufficient ? 1 : 0,
			     static_cast<unsigned long long>(evidence.b_pre_span_bytes),
			     static_cast<unsigned long long>(evidence.b_scan_span_bytes),
			     static_cast<unsigned long long>(n_replaced_branch));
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
	// DEFER-REPLAY2: producer replay pass (after PopPendingOperations +
	// mutex held, before TryThinDispatch/live resolve; cheap env+empty
	// gate here, full guards inside the pass).
	if (DeferredReplayEnabled() && !m_retained_dispatches.empty()) {
		DeferredReplayProducerPass(buffer);
	}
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
	// DEFER2-FIX (M3 residual): this early thin success bypasses resolve
	// entirely, so no input_info/snapshot exists yet and the shared sig
	// is NOT computable here -- DeferredReplayLiveMatchDrop cannot run
	// on this path (cs_regs alone lacks the snapshot/input components).
	// The retained record is left for a later resolved/live match or
	// TTL expiry; the resolved-thin site below does drop (sig computable).
	// DEFER2-FIX2 (M3): superseded on this path by the snapshot-less
	// prefix drop below (kind + guest data_addr + mode + capture-
	// equivalent groups; hash/module are not resolvable pre-resolve --
	// data_addr is the identity resolve keys off, and retained records
	// store their hash/module for logging). Direct has no consumer-
	// direct kind, so only ProducerDirect records match.
	// ACCEL-DEP (DEP-CONTRACT): early thin (plain-plan arm in
	// renderThin.cpp:486-556) carries no buffer ranges and performs NO
	// skipped-producer check at all, and the bound arm checks only
	// registry intersection (legacy non-intersection release, the run
	// 6798 drift disease) -- neither applies the FB3C freshness
	// predicate, and neither registers the taint the full Direct path
	// registers in its record lambda. While the registry is live (the dep-starved
	// regime this contract exists for), decline early thin HERE at the
	// call site (renderThin.cpp is outside this workstream) and fall
	// through to the resolved/full path, which taints and registers
	// skipped outputs. Independent work is unaffected: the query is
	// registry-liveness only, false in healthy regimes, and the guest
	// thread never blocks (the full path executes or retains below).
	// KYTY_FB3C_FRESHNESS_RELEASE=0 restores legacy thin behaviour.
	const bool accel_dep_early_thin_deferred = // ACCEL-DEP
	    Fb3cFreshnessReleaseEnabled() && m_context.GetPipelineCache().HasLiveSkippedProducers(); // ACCEL-DEP
	if (!accel_dep_early_thin_deferred && // ACCEL-DEP: see block above
	    TryThinDispatch(buffer, cs_regs, thin_groups, mode, async_compute)) {
		if (DeferredReplayEnabled() && DeferredReplayBudget() > 0 && !m_retained_dispatches.empty()) {
			std::array<uint32_t, 3> prefix_groups {thread_group_x, thread_group_y, thread_group_z};
			if ((mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0) {
				// Mirror the capture-time conversion below (workgroup
				// counts from thread dimensions) so prefix groups
				// equal the retained thread_groups.
				const uint32_t group_sizes[] = {cs_regs.cs_regs.num_thread_x, cs_regs.cs_regs.num_thread_y,
				                                cs_regs.cs_regs.num_thread_z};
				for (uint32_t axis = 0; axis < 3u; ++axis) {
					const auto size = std::max(group_sizes[axis], 1u);
					const auto threads = prefix_groups[axis];
					prefix_groups[axis] = threads / size + (threads % size != 0u);
				}
			}
			DeferredReplayLiveMatchDropByPrefix(cs_regs, mode, prefix_groups, 0, false, false); // DEFER2-FIX2 (M3)
		}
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

	// DEFER-REPLAY2: live supersedes an identical retained producer
	// record (same kind/hash/module/sig; groups = the capture-time
	// workgroup_counts after thread-dimension conversion above).
	if (DeferredReplayEnabled() && DeferredReplayBudget() > 0 && !m_retained_dispatches.empty()) {
		DeferredReplayLiveMatchDrop(RetainedDispatchKind::ProducerDirect, input_info, cs_regs, mode, 0, false, // DEFER-REPLAY3
		                            vk::DispatchIndirectCommand {},
		                            {input_info.workgroup_counts[0], input_info.workgroup_counts[1],
		                             input_info.workgroup_counts[2]});
	}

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
			// DEFER-REPLAY: capture-only retention (rt_pass 0 = the real
			// guest dispatch; check passes 1-6 never retain duplicates).
			if (rt_pass == 0 &&
			    DeferredReplayCaptureEnabledFor(RetainedDispatchKind::ProducerDirect)) {
				MaybeRetainDispatch(m_retained_dispatches, RetainedDispatchKind::ProducerDirect, input_info,
				                    cs_regs,
				                    {input_info.workgroup_counts[0], input_info.workgroup_counts[1],
				                     input_info.workgroup_counts[2]},
				                    mode, 0, false, vk::DispatchIndirectCommand {}, fell_back,
				                    ProducerRangesOfStage(m_context, input_info.stage),
				                    std::span<const std::pair<uint64_t, uint64_t>> {},
				                    m_context.GetCommandScheduler().CurrentTick(),
				                    static_cast<uint64_t>(m_context.GetGpu().GetFrameNum()));
			}
			// Workstream B v2: record this dispatch's bound ranges as skipped-
			// producer outputs (keyed by shader hash + module id, retained
			// cross-frame while the pipeline stays missing) so consumers do
			// not execute against stale data (Class R). Conservative: all
			// bound buffers.
			// DEFER3-FIX2 (MAJOR-2a): unconditional invalidation (outside the
			// rt_pass==0 / capture-enabled guards above, mirroring the
			// unconditional NoteProducerSkipped below): check passes
			// (rt_pass>0) register a skip without attempting capture, so
			// the MaybeRetainDispatch B1a invalidation never ran there; at
			// rt_pass==0 this double-invalidates (idempotent set erase).
			DeferredKeyInvalidate(DeferredReplayStats(), input_info.stage.module->info.shader_hash,
			                      input_info.stage.module->id); // DEFER3-FIX2 (MAJOR-2a)
			m_context.GetPipelineCache().NoteProducerSkipped(
			    ProducerRangesOfStage(m_context, input_info.stage),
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
		// BDA-S4-FIX (M3): compute once; span stays valid (thread_local
		// inside ConsumerRangesOf, no intervening Consumer/ProducerRangesOfStage
		// call, NoteProducerSkipped copies synchronously).
		const auto consumer_ranges = ConsumerRangesOf(m_context, input_info.stage, *descriptor_stage);
		if (m_context.GetPipelineCache().SkippedProducerIntersects(consumer_ranges)) {
			// DEFER3-FIX2 (MAJOR-2b): own-key invalidation immediately before
			// the taint registration (this dispatch's outputs are now
			// skipped/tainted, so any prior confirmation of its key is stale).
			DeferredKeyInvalidate(DeferredReplayStats(), program.shader_hash,
			                      input_info.stage.module->id); // DEFER3-FIX2 (MAJOR-2b)
			m_context.GetPipelineCache().NoteProducerSkipped(
			    consumer_ranges, program.shader_hash, input_info.stage.module->id);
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
		// replacement additionally requires a nonzero builder RA
		// (cp_ra, TOKEN-FIX7: was kPrefixScanDominantBuilderRa, stale across
		// builds) via ComputeDispatchTrace::current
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
		// ENC-M1: peek-then-decide replaces the bare FIFO pop above. The head
		// token is peeked (no pop), classified against this live dispatch,
		// and popped via consume-if-seq ONLY on a full match. A mismatching
		// head is left queued and counted as stale-head (see below), so a
		// bypassed dispatch now surfaces as observable stale-head drift on
		// the next reaching dispatch instead of a silent false match. The
		// consume site stays here (rt_pass==0 record lambda) this round:
		// thin/meta/pipeline-missing/RuntimeTablesFit/check-pass bypasses
		// still skip it entirely (sequencing is main's decision).
		// KIND2-WIRE: matched-token locals threaded (record-lambda scope)
		// from the ENC-M1 consume below to the kind=2 ack after
		// TryPrefixScanAtDispatchSite returns Replaced -- the ENC block
		// runs BEFORE that call, so the replace decision is unknown at
		// consume time and no ack may fire there. Set only on a
		// ConsumeIfSeq / TOKEN-SCANPOP scan-pop match, from the matched token's own stamped values.
		std::uint64_t l3_kind2_seq = 0;
		std::uint64_t l3_kind2_serial = 0;
		std::uint64_t l3_kind2_data = 0;
		std::uint64_t l3_kind2_cp_data = 0;
		std::uint64_t l3_kind2_token_ra = 0;
		std::uint64_t l3_kind2_cp_ra = 0;
		std::uint32_t l3_kind2_ordinal = 0;
		std::uint32_t l3_kind2_groups[3] = {0, 0, 0};
		std::uint64_t l3_kind2_matched_n = 0;
		std::uint64_t l3_kind2_mismatched_at_match = 0;
		std::uint64_t l3_kind2_stale_at_match = 0;
		bool l3_kind2_matched = false;
		bool l3_kind2_log_match = false;
		bool l3_kind2_ack_written = false;
		static std::atomic<uint64_t> token_ack_no_symbol {0}; // KIND2-WIRE: DLL-mode null ack symbol
		// KIND2-WIRE: mirrors EntryGpu L3SuppressRequested (exact "1",
		// cached once) so ack_written below only claims a registry
		// insert EntryGpu would actually perform (it no-ops otherwise;
		// shadow is already proven by the ENC block gate).
		static const bool l3_suppress_requested = [] {
			const char* setting = std::getenv("KYTY_L3_BUILDER_SUPPRESS");
			return setting != nullptr && std::string_view(setting) == "1";
		}();
		{
			static const bool l3_shadow_enabled = [] {
				const char* setting = std::getenv("KYTY_L3_BUILDER_SHADOW");
				return setting != nullptr && std::string_view(setting) == "1";
			}();
			// ENC-M1: counters hoisted so the no-symbol (DLL mode) path below
			// can count without entering the peek block. token_mismatched is
			// retained (summary/log field compatibility) but no longer
			// incremented: classification failures are stale-head now.
			static std::atomic<uint64_t> token_matched {0};
			static std::atomic<uint64_t> token_mismatched {0};
			static std::atomic<uint64_t> token_empty {0};
			static std::atomic<uint64_t> token_stale_head {0};     // ENC-M1
			static std::atomic<uint64_t> token_no_symbol {0};      // ENC-M1
			static std::atomic<uint64_t> token_consume_raced {0};  // ENC-M1
			static std::atomic<uint64_t> token_stale_dropped {0};  // TOKEN-FIX-6792
			static std::atomic<uint64_t> token_drop_no_symbol {0}; // TOKEN-FIX2 MAJOR-2: K-threshold drop with null DropHeadIfSeq symbol (mirrors token_ack_no_symbol)
			static std::atomic<uint64_t> token_scan_matched {0};  // TOKEN-SCANPOP (CP-side mirror of EntryGpu scan_matched)
			// TOKEN-FIX-6792: consecutive-stale tracker for the current head
			// seq (0 = none; mint seqs start at 1). Reset on seq change, on a
			// successful pop, and consec reset after any drop attempt; seq cleared only on pop/successful drop (see stale branch).
			// TOKEN-FIX2 MAJOR-1(2): a reason=="dims" stale neither increments
			// nor resets/adopts into this tracker (see stale branch below).
			static std::atomic<uint64_t> token_stale_head_seq {0};
			static std::atomic<uint64_t> token_stale_head_consec {0};
			if (l3_shadow_enabled &&
			    program.shader_hash == NativeBackend::kPrefixScanGuestShaderHash && rt_pass == 0) {
				const uint64_t cp_ra = ComputeDispatchTrace::current.caller_return;
				const uint64_t cp_data = cs_regs.cs_regs.data_addr;
				// TOKEN-SCANPOP (TOKEN-GROUP-REVIEW BLOCKER-1): dims are RAW builder
				// thread counts on BOTH sides. token.groups are builder
				// threadGroupX/Y/Z verbatim (Dispatch.cpp mint; e.g. 559x1x1), but
				// thread_group_* at this site are CONVERTED workgroup counts when
				// use_thread_dimensions: workgroup_counts were rewritten by dividing
				// by num_thread_* above and thread_group_* reassigned from them, so
				// token.groups vs thread_group_* compares raw against converted
				// (1x1x1) and real 817d tokens could never match (and dims-stales
				// were tracker-excluded forever). Raw source:
				// input_info.dispatch_threads_num, populated from the pre-conversion
				// thread_group_* right after resolve/fallback iff
				// use_thread_dimensions (nonzero: zero-sized dispatches return early
				// in DispatchDirect). When conversion is off it is never written
				// (stays {0,0,0}) and conversion is identity (no reassignment), so
				// thread_group_* ARE the raw counts -- the only case they may be
				// used here. If conversion is on but the raw counts are zero
				// (unreachable per above), raw dims are unavailable: the scan is
				// skipped and classify yields "dims" (tracker-excluded) instead of
				// comparing converted dims. This is the ENC token-groups domain
				// only; DeferredReplayLiveMatchDrop sig groups (capture sentinel {}
				// for GPU-args indirect, workgroup_counts otherwise) are a different
				// identity domain and are deliberately unchanged.
				const bool raw_dims_available = !use_thread_dimensions ||
				    (input_info.dispatch_threads_num[0] != 0 && input_info.dispatch_threads_num[1] != 0 &&
				     input_info.dispatch_threads_num[2] != 0);
				const uint32_t raw_groups[3] = {
				    use_thread_dimensions ? input_info.dispatch_threads_num[0] : thread_group_x,
				    use_thread_dimensions ? input_info.dispatch_threads_num[1] : thread_group_y,
				    use_thread_dimensions ? input_info.dispatch_threads_num[2] : thread_group_z};
				// TOKEN-SCANPOP: token_* hoisted so a scan-pop hit (already popped
				// scan-side, kind=1 ack written there) feeds the exact same classify /
				// match / stale paths below as a peeked token; peek fills them only
				// when the scan missed. Scan FIRST (symbol present, cp_ra != 0 -- a
				// zero RA can never equality-match, raw dims available): first
				// stamped token in ring order matching (cp_data, cp_ra, raw_groups).
				// If the head matches it is necessarily that first match, so scan
				// and peek-then-consume agree; a deeper hit breaks head-of-line
				// blocking. On a miss the peeked-head stale/K=16 path below runs
				// unchanged. Null symbol (DLL/older shim): peek sequence unchanged.
				uint64_t token_packet = 0, token_seq = 0, token_serial = 0, token_data = 0, token_ra = 0;
				uint64_t token_stamped_data = 0;  // TOKEN-FIX4: peek/scan stamped_data_addr (effective source)
				uint32_t token_ordinal = 0, token_stamped = 0;
				uint32_t token_groups[3] = {0, 0, 0};  // ENC-M1: matched/peeked token dims
				bool scan_found = false;
				if (&AgcDriverL3BuilderShadowConsumeMatching_nid_no_patch != nullptr && cp_ra != 0 &&
				    raw_dims_available) {
					uint64_t scan_packet = 0, scan_ra = 0, scan_data = 0, scan_stamped_data = 0;
					scan_found = AgcDriverL3BuilderShadowConsumeMatching_nid_no_patch(
					    cp_data, cp_ra, raw_groups, &scan_packet, &scan_ra, &scan_data, &token_seq,
					    &token_serial, &token_ordinal, &scan_stamped_data);
					if (scan_found) {
						// SCANPOP-MINORS: invariant -- scan predicate guarantees classify
						// reason=="" below, so scan_matched fires only with a following
						// matched; if classify changes, move increment into success block.
						token_scan_matched.fetch_add(1, std::memory_order_relaxed);
						token_packet = scan_packet;
						token_ra = scan_ra;
						token_data = scan_data;
						token_stamped = 1;  // scan predicate requires a stamped token
						token_groups[0] = raw_groups[0];  // equal by the scan predicate
						token_groups[1] = raw_groups[1];
						token_groups[2] = raw_groups[2];
						token_stamped_data = scan_stamped_data;  // TOKEN-FIX4 (scan_data out is already effective)
					}
				}
				// ENC-M1: weak-symbol guard (DLL mode: shim TU replaced, peek /
				// consume-if-seq are null -> consume disabled, counted, never
				// falls back to the legacy bare pop).
				if (!scan_found && (&AgcDriverL3BuilderShadowPeekNext_nid_no_patch == nullptr ||  // TOKEN-SCANPOP: a scan-pop hit needs no peek
				    &AgcDriverL3BuilderShadowConsumeIfSeq_nid_no_patch == nullptr)) {
					const uint64_t n = token_no_symbol.fetch_add(1, std::memory_order_relaxed) + 1;
					if (n <= 16 || n % 64 == 0) {
						LOGF("[l3-shadow-token] no-symbol peek=%u consume_if_seq=%u hash=0x%016" PRIx64
						     " groups=%ux%ux%u tick=%llu disabled=%llu matched=%llu stale_head=%llu\n",
						     &AgcDriverL3BuilderShadowPeekNext_nid_no_patch != nullptr ? 1u : 0u,
						     &AgcDriverL3BuilderShadowConsumeIfSeq_nid_no_patch != nullptr ? 1u : 0u,
						     program.shader_hash, thread_group_x, thread_group_y, thread_group_z,
						     static_cast<unsigned long long>(m_context.GetCommandScheduler().CurrentTick()),
						     static_cast<unsigned long long>(n),
						     static_cast<unsigned long long>(token_matched.load(std::memory_order_relaxed)),
						     static_cast<unsigned long long>(token_stale_head.load(std::memory_order_relaxed)));
					}
				} else {
					// TOKEN-SCANPOP: token_* declared above (scan-populated on a hit, peek-populated on a miss).
					// ENC-M1: peek only (no pop, kind=1 ack not yet written).
					if (scan_found || AgcDriverL3BuilderShadowPeekNext_nid_no_patch(&token_packet, &token_ra, &token_data,  // TOKEN-SCANPOP: scan hit skips peek (already popped scan-side)
					                                                  &token_seq, &token_serial, &token_ordinal,
					                                                  &token_stamped, token_groups,
					                                                  &token_stamped_data)) {  // TOKEN-FIX4
						// TOKEN-FIX4: effective data (stamped walk value wins;
						// mint field is 0 since derivation moved to stamp).
						// Scan path token_data is already effective EntryGpu-side
						// and token_stamped_data is its stamped value, so this
						// yields the same effective on both paths.
						const uint64_t token_data_eff =
						    token_stamped_data != 0 ? token_stamped_data : token_data;
						const bool data_match =
						    token_stamped != 0 && token_data_eff == cp_data;
						const bool ra_match =
						    token_stamped != 0 && token_ra != 0 && token_ra == cp_ra;
						// ENC-M1/TOKEN-SCANPOP: token groups vs live RAW counts (no hardcoded 1x1x1, never converted workgroup_counts).
						const bool dims_match = raw_dims_available &&  // TOKEN-SCANPOP: raw domain (see raw_groups above)
						    token_groups[0] == raw_groups[0] && token_groups[1] == raw_groups[1] &&
						    token_groups[2] == raw_groups[2];
						const char* reason = token_stamped == 0   ? "unstamped"
						                   : !data_match         ? "data_addr"
						                   : !ra_match           ? "builder_ra"
						                   : !dims_match         ? "dims"
						                                       : "";
						if (reason[0] == '\0') {
							// ENC-M1: full match -> pop only if head is still the (TOKEN-SCANPOP: scan-pop hit already popped, short-circuits below)
							// peeked seq (kind=1 ack written by EntryGpu on pop).
							if (scan_found || AgcDriverL3BuilderShadowConsumeIfSeq_nid_no_patch(token_seq)) {  // TOKEN-SCANPOP: scan hit already popped + kind=1 acked scan-side
								const uint64_t n =
								    token_matched.fetch_add(1, std::memory_order_relaxed) + 1;
								// TOKEN-FIX-6792: successful pop resets the stale tracker.
								token_stale_head_seq.store(0, std::memory_order_relaxed);
								token_stale_head_consec.store(0, std::memory_order_relaxed);
								// KIND2-WIRE: capture the peeked token's own
								// stamped identity for the kind=2 ack below.
								// The match LOGF is deferred until after
								// TryPrefixScanAtDispatchSite (same record
								// invocation, no early return between) so
								// its appended ack_written field is truthful;
								// throttle (n<=16 || n%64==0) and the
								// mismatched/stale snapshot are taken here.
								l3_kind2_matched = true;
								l3_kind2_seq = token_seq;
								l3_kind2_serial = token_serial;
								l3_kind2_data = token_data_eff;  // TOKEN-FIX4: ack.data == effective (matches kind=1 ack + drain identity)
								l3_kind2_cp_data = cp_data;
								l3_kind2_token_ra = token_ra;
								l3_kind2_cp_ra = cp_ra;
								l3_kind2_ordinal = token_ordinal;
								l3_kind2_groups[0] = token_groups[0];
								l3_kind2_groups[1] = token_groups[1];
								l3_kind2_groups[2] = token_groups[2];
								l3_kind2_matched_n = n;
								l3_kind2_mismatched_at_match =
								    token_mismatched.load(std::memory_order_relaxed);
								l3_kind2_stale_at_match =
								    token_stale_head.load(std::memory_order_relaxed);
								l3_kind2_log_match = (n <= 16 || n % 64 == 0);
								const uint64_t total = token_matched.load(std::memory_order_relaxed) +
								                       token_stale_head.load(std::memory_order_relaxed);
								if (total != 0 && total % 256 == 0) {
									uint64_t minted = 0, dropped = 0, addr_vs_expected_mismatch = 0, unresolved = 0,
									         stamped_total = 0;
									if (&AgcDriverL3BuilderShadowCounters_nid_no_patch != nullptr) {
										AgcDriverL3BuilderShadowCounters_nid_no_patch(
										    &minted, &dropped, &addr_vs_expected_mismatch, &unresolved, &stamped_total);
									}
									LOGF("[l3-shadow-token] summary matched=%llu mismatched=%llu stale_head=%llu empty=%llu disabled=%llu minted=%llu "
									     "dropped=%llu addr_vs_expected_mismatch=%llu unresolved=%llu stamped=%llu ack_no_symbol=%llu stale_dropped=%llu drop_no_symbol=%llu scan_matched=%llu\n",  // TOKEN-FIX-6792 / TOKEN-FIX2 MAJOR-2 (append-only)
									     static_cast<unsigned long long>(
									         token_matched.load(std::memory_order_relaxed)),
									     static_cast<unsigned long long>(
									         token_mismatched.load(std::memory_order_relaxed)),
									     static_cast<unsigned long long>(
									         token_stale_head.load(std::memory_order_relaxed)),
									     static_cast<unsigned long long>(
									         token_empty.load(std::memory_order_relaxed)),
									     static_cast<unsigned long long>(
									         token_no_symbol.load(std::memory_order_relaxed)),
									     static_cast<unsigned long long>(minted),
									     static_cast<unsigned long long>(dropped),
									     static_cast<unsigned long long>(addr_vs_expected_mismatch),
									     static_cast<unsigned long long>(unresolved),
									     static_cast<unsigned long long>(stamped_total),
									     static_cast<unsigned long long>(
									         token_ack_no_symbol.load(std::memory_order_relaxed)),
									     static_cast<unsigned long long>(
									         token_stale_dropped.load(std::memory_order_relaxed)),
									     static_cast<unsigned long long>(
									         token_drop_no_symbol.load(std::memory_order_relaxed)),  // TOKEN-FIX2 MAJOR-2
									         static_cast<unsigned long long>(token_scan_matched.load(std::memory_order_relaxed)));  // TOKEN-SCANPOP
								}
							} else {
								// ENC-M1: head changed between peek and consume (lost
								// the race); nothing was popped by us, not a match.
								const uint64_t n =
								    token_consume_raced.fetch_add(1, std::memory_order_relaxed) + 1;
								if (n <= 16 || n % 64 == 0) {
									LOGF("[l3-shadow-token] consume-raced seq=%llu serial=%llu ordinal=%u "
									     "hash=0x%016" PRIx64 " groups=%ux%ux%u tick=%llu raced=%llu matched=%llu "
									     "stale_head=%llu\n",
									     static_cast<unsigned long long>(token_seq),
									     static_cast<unsigned long long>(token_serial), token_ordinal,
									     program.shader_hash, thread_group_x, thread_group_y, thread_group_z,
									     static_cast<unsigned long long>(
									         m_context.GetCommandScheduler().CurrentTick()),
									     static_cast<unsigned long long>(n),
									     static_cast<unsigned long long>(
									         token_matched.load(std::memory_order_relaxed)),
									     static_cast<unsigned long long>(
									         token_stale_head.load(std::memory_order_relaxed)));
								}
							}
						} else {
							// ENC-M1: stale head -- DO NOT pop on this mismatch.
							// TOKEN-FIX-6792: the token stays queued and is
							// re-evaluated by the next reaching dispatch. If
							// truly orphaned it blocks the head: mint drops at
							// capacity (ring_head - ring_tail >= RingSlots,
							// counted as dropped at mint) and the head advances
							// only via a successful pop (ConsumeIfSeq match) or
							// the TOKEN-FIX stale-head drop after 16 consecutive
							// stale classifications of the same seq (below). The
							// bounded ring does not wrap past a queued head.
							const uint64_t n =
							    token_stale_head.fetch_add(1, std::memory_order_relaxed) + 1;
							if (n <= 64 || n % 64 == 0) {
								LOGF("[l3-shadow-token] stale-head reason=%s seq=%llu serial=%llu ordinal=%u stamped=%u "
								     "token_data=0x%016" PRIx64 " cp_data=0x%016" PRIx64 " token_ra=0x%" PRIx64
								     " cp_ra=0x%" PRIx64 " token_packet=0x%016" PRIx64 " hash=0x%016" PRIx64
								     " groups=%ux%ux%u token_groups=%ux%ux%u tick=%llu stale_head=%llu matched=%llu "
								     "mismatched=%llu empty=%llu\n",
								     reason, static_cast<unsigned long long>(token_seq),
								     static_cast<unsigned long long>(token_serial), token_ordinal, token_stamped,
								     token_data_eff, cp_data, token_ra, cp_ra, token_packet, program.shader_hash,  // TOKEN-FIX5 MINOR-1: log effective (stamped-preferred) data the classify used, not raw token_data
								     thread_group_x, thread_group_y, thread_group_z, token_groups[0],
								     token_groups[1], token_groups[2],
								     static_cast<unsigned long long>(
								         m_context.GetCommandScheduler().CurrentTick()),
								     static_cast<unsigned long long>(n),
								     static_cast<unsigned long long>(
								         token_matched.load(std::memory_order_relaxed)),
								     static_cast<unsigned long long>(
								         token_mismatched.load(std::memory_order_relaxed)),
								     static_cast<unsigned long long>(
								         token_empty.load(std::memory_order_relaxed)));
							}
							// TOKEN-FIX-6792: K=16 consecutive stale classifications
							// of the SAME head seq -> drop that head (seq-guarded
							// in EntryGpu; no ack written, not consumed-as-matched).
							// Never drop on the first mismatch: the stale-head log
							// path above runs first on every stale classification,
							// and only the 16th consecutive stale peek of this seq
							// reaches the drop. Tracker resets on seq change (here),
							// on a successful pop (match branch above), and after
							// any drop attempt.
							// TOKEN-FIX2 MAJOR-1(2): reason=="dims" stales are excluded from
							// the tracker entirely -- no increment, no reset, no seq adoption,
							// and no drop check (the stale_head count/log above still run on
							// every stale). The classify above yields "dims" only when
							// data/ra matched but live RAW groups != token raw groups
							// (TOKEN-GROUP-REVIEW BLOCKER-1 / TOKEN-SCANPOP: token.groups are
							// builder threadGroup* verbatim and the live side is the raw
							// dispatch counts above -- dispatch_threads_num pre-conversion, or
							// thread_group_* only when conversion is identity; the converted
							// workgroup_counts are a different domain never compared here), so
							// such a live dispatch could never have minted the queued head
							// (the builder records its own threadGroup* verbatim), and counting
							// it toward K could drop a head on dims-only evidence. Decision: PRESERVE
							// the count across dims interruptions (not reset) -- dims
							// dispatches interleaved among mintable-shape stales of the same
							// seq neither advance nor restart the count, so a later non-dims
							// stale of a different seq still resets via the seq-change arm.
							const bool dims_stale = std::strcmp(reason, "dims") == 0; // TOKEN-FIX2 (reason string plumbed from classify above; no new classify logic)
							if (!dims_stale) { // TOKEN-FIX2
								uint64_t stale_consec = 0;
								if (token_stale_head_seq.load(std::memory_order_relaxed) != token_seq) {
									token_stale_head_seq.store(token_seq, std::memory_order_relaxed);
									token_stale_head_consec.store(1, std::memory_order_relaxed);
									stale_consec = 1;
								} else {
									stale_consec = token_stale_head_consec.fetch_add(1, std::memory_order_relaxed) + 1;
								}
								if (stale_consec >= 16) {
									if (&AgcDriverL3BuilderShadowDropHeadIfSeq_nid_no_patch != nullptr) { // TOKEN-FIX2 MAJOR-2: split null-symbol from raced-false below
										if (AgcDriverL3BuilderShadowDropHeadIfSeq_nid_no_patch(token_seq)) {
											const uint64_t dropped_n =
											    token_stale_dropped.fetch_add(1, std::memory_order_relaxed) + 1;
											token_stale_head_seq.store(0, std::memory_order_relaxed);
											token_stale_head_consec.store(0, std::memory_order_relaxed);
											if (dropped_n <= 16 || dropped_n % 64 == 0) {
												LOGF("[l3-shadow-token] stale-head-dropped seq=%llu reason=%s after=16 stale_dropped=%llu stale_head=%llu matched=%llu\n",
												     static_cast<unsigned long long>(token_seq), reason,
												     static_cast<unsigned long long>(dropped_n),
												     static_cast<unsigned long long>(n),
												     static_cast<unsigned long long>(
												         token_matched.load(std::memory_order_relaxed)));
											}
										} else {
											// TOKEN-FIX2 MINOR-1: raced drop failure (symbol present, head
											// changed between peek and drop) -- keep silent (rare; the
											// count reset below is its only trace), reset count only; the
											// next stale classification of this seq restarts at 1.
											token_stale_head_consec.store(0, std::memory_order_relaxed);
										}
									} else {
										// TOKEN-FIX2 MAJOR-2: K-threshold drop attempt with a null
										// DropHeadIfSeq symbol (weak guard fails) -- count it, mirror
										// token_ack_no_symbol. In pure DLL mode peek is also null, so
										// this ENC block is never entered and this stays 0 there; a
										// nonzero value distinguishes mixed-shim skew (peek/consume
										// present, drop symbol absent). Reset count only (as raced).
										const uint64_t drop_no_symbol_n =
										    token_drop_no_symbol.fetch_add(1, std::memory_order_relaxed) + 1;
										if (drop_no_symbol_n <= 16 || drop_no_symbol_n % 64 == 0) { // TOKEN-FIX2 MINOR-1: throttled log (first-16/every-64, in-file pattern) for null-symbol failures
											LOGF("[l3-shadow-token] stale-head-drop-no-symbol seq=%llu reason=%s after=16 drop_no_symbol=%llu stale_head=%llu matched=%llu\n",
											     static_cast<unsigned long long>(token_seq), reason,
											     static_cast<unsigned long long>(drop_no_symbol_n),
											     static_cast<unsigned long long>(n),
											     static_cast<unsigned long long>(
											         token_matched.load(std::memory_order_relaxed)));
										}
										token_stale_head_consec.store(0, std::memory_order_relaxed);
									}
								}
							} // TOKEN-FIX2
						}
					} else {
						const uint64_t n = token_empty.fetch_add(1, std::memory_order_relaxed) + 1;
						if (n <= 16 || n % 64 == 0) {
							LOGF("[l3-shadow-token] empty-queue cp_data=0x%016" PRIx64 " cp_ra=0x%" PRIx64
							     " hash=0x%016" PRIx64 " groups=%ux%ux%u tick=%llu empty=%llu matched=%llu mismatched=%llu stale_head=%llu\n",
							     cp_data, cp_ra, program.shader_hash, thread_group_x, thread_group_y,
							     thread_group_z,
							     static_cast<unsigned long long>(
							         m_context.GetCommandScheduler().CurrentTick()),
							     static_cast<unsigned long long>(n),
							     static_cast<unsigned long long>(
							         token_matched.load(std::memory_order_relaxed)),
							     static_cast<unsigned long long>(
							         token_mismatched.load(std::memory_order_relaxed)),
							     static_cast<unsigned long long>(
							         token_stale_head.load(std::memory_order_relaxed)));
						}
					}
				}
			}
		}
		bool prefixscan_replaced = false;
		NativeBackend::PrefixScanShadowSnapshot prefix_snapshot {}; // PREFIX-FIX2: filled on ShadowRecorded; recorded after the guest dispatch below
		uint64_t prefix_pre_try_tick = 0; // PREFIX-FIX5-REVIEW MINOR: segment-split detector (0 = Try block not entered)
		if (program.shader_hash == NativeBackend::kPrefixScanGuestShaderHash && rt_pass == 0 &&
		    !op_ts_suspect && NativeBackend::PrefixScanIntegrationEnabled()) {
			prefix_pre_try_tick = m_context.GetCommandScheduler().CurrentTick(); // PREFIX-FIX5-REVIEW MINOR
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
			// PREFIX-FIX7: static shader write property per descriptor
			// (the same PrefixScanSiteSegment::written field the two
			// thin-path callers already fill from bound.buffers /
			// resource.written). Read by the content-independent A twin
			// disambiguation in TryPrefixScanAtDispatchSite. One pass
			// over the shader resources, no allocation.
			for (const auto& resource: program.info.buffers) { // PREFIX-FIX7
				if (resource.descriptor_index < scan_segments.size() && resource.written) { // PREFIX-FIX7
					scan_segments[resource.descriptor_index].written = true; // PREFIX-FIX7
				} // PREFIX-FIX7
			} // PREFIX-FIX7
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
			scan_input.shadow_snapshot = &prefix_snapshot; // PREFIX-FIX2
			prefixscan_replaced = NativeBackend::TryPrefixScanAtDispatchSite(scan_input) ==
			                        NativeBackend::PrefixScanSiteOutcome::Replaced;
		}
		// PREFIX-FIX5: re-emit the guest binds before the dispatch below when the sampled-shadow arm filled the snapshot. Root cause (runs 6802/6803: snapshot==ident 39/39, native correct, FIX4 falsified): CommitBindings above (record lambda, :3989) binds guest descriptor sets/push in segment T; Try's ident DownloadMemorySync (renderCompute.cpp:2883, bufferCache.cpp main-queue path :992-1050 when the A producer is same-segment, needed>=CurrentTick at :4509) records its mirror copy and Wait(T) submits segment T mid-op. Deferred replay rebinds ONLY pipelines across that boundary (commandRecorder.h ReplayBindState/rebind :66-73,:176-180; RecordKind has no descriptor-bind special, :36) -- the guest dispatch recorded at :5325 in T+1 therefore ran descriptor-less (writes dropped to the null buffer), while the native arena op (own sets recorded in T+1) and the snapshot copies (explicit VkBuffer handles in T+1) executed correctly, so the snapshot read the ident pre-state. Re-committing here lands the binds in the dispatch's own segment. Sampled arm only (snapshot.valid); thin sites bind after Try in CommitThinDispatch and need no rebind. Compare tick needs no change: it is captured after the download (:3315), i.e. already the T+1 segment containing guest+copies. Residual: post-download Guest fallbacks (replace candidates failing later gates) have no snapshot gate and keep the bind loss -- needs a split signal out of Try to fix generally.
		if (prefix_snapshot.valid || // PREFIX-FIX5
		    (prefix_pre_try_tick != 0 && m_context.GetCommandScheduler().CurrentTick() != prefix_pre_try_tick)) { // PREFIX-FIX5-REVIEW MINOR: any Try-induced split (incl. post-download Guest fallbacks) rebinds
			CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline, std::span {&descriptor_stage, 1u}); // PREFIX-FIX5: guest sets/push re-emitted in the dispatch segment
			buffer.Handle().bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline); // PREFIX-FIX5-REVIEW MAJOR: fresh Handle() (vk_buffer stale in direct mode after split)
		}
		// KIND2-WIRE: kind=2 ack. TOKEN-FIX-6792 relabel: semantics are
		// "RecordRaw issued (native op enqueued); deferred replay execution
		// may still fail (B3 record-failed) — ack does not prove
		// recorded-success; contains no retraction path". Replaced is
		// returned only after the replace arm validated the combined desc
		// AND issued record_combined (RecordRaw into this buffer) for THIS
		// dispatch -- mere token match above does not ack. Every other
		// outcome (Guest fallbacks, ShadowRecorded sampled shadow,
		// op-ts suspect, integration off) leaves prefixscan_replaced
		// false and never acks. Args use the token's peeked stamped
		// identity (not cs_regs-derived) in EntryGpu signature order
		// (serial, ordinal, builderSeq, dataAddr). Ack never suppresses
		// anything (drain stays log-only, suppressed=0).
		if (l3_kind2_matched && prefixscan_replaced && l3_suppress_requested &&
		    l3_kind2_serial != 0) {
			if (&AgcDriverL3BuilderShadowAck_nid_no_patch != nullptr) {
				AgcDriverL3BuilderShadowAck_nid_no_patch(l3_kind2_serial, l3_kind2_ordinal, l3_kind2_seq,
				                                       l3_kind2_data);
				l3_kind2_ack_written = true;
			} else {
				token_ack_no_symbol.fetch_add(1, std::memory_order_relaxed); // DLL mode: skip silently
			}
		}
		// KIND2-WIRE: deferred ENC-M1 match log (moved from the consume
		// point above solely so ack_written is known); same first-N
		// throttle captured there, no new log line otherwise.
		if (l3_kind2_matched && l3_kind2_log_match) {
			LOGF("[l3-shadow-token] match seq=%llu serial=%llu ordinal=%u token_data=0x%016" PRIx64
			     " cp_data=0x%016" PRIx64 " token_ra=0x%" PRIx64 " cp_ra=0x%" PRIx64
			     " hash=0x%016" PRIx64 " groups=%ux%ux%u token_groups=%ux%ux%u tick=%llu matched=%llu mismatched=%llu stale_head=%llu ack_written=%u\n",
			     static_cast<unsigned long long>(l3_kind2_seq),
			     static_cast<unsigned long long>(l3_kind2_serial), l3_kind2_ordinal,
			     l3_kind2_data, l3_kind2_cp_data, l3_kind2_token_ra, l3_kind2_cp_ra,
			     program.shader_hash, thread_group_x, thread_group_y, thread_group_z,
			     l3_kind2_groups[0], l3_kind2_groups[1], l3_kind2_groups[2],
			     static_cast<unsigned long long>(
			         m_context.GetCommandScheduler().CurrentTick()),
			     static_cast<unsigned long long>(l3_kind2_matched_n),
			     static_cast<unsigned long long>(l3_kind2_mismatched_at_match),
			     static_cast<unsigned long long>(l3_kind2_stale_at_match),
			     l3_kind2_ack_written ? 1u : 0u);
		}
		// L3-ARGSGEN integration: native replacement for guest shader
		// d812658a (indirect-args finalizer: OUT_lo = halve(C[4]) gated by
		// flag word *(SRT_s2+4744)+136, OUT_hi = C[5] iff s6 != 0).
		// KYTY_ARGSGEN_SHADOW=1: every 64th dispatch records the native op
		// into a scratch arena (real counters/flag read-only), the guest
		// dispatch still runs, and a stream-ordered compare (COMPARE-RELOCATE) compares the OUT words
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
				// GATE-FIX B2/M2: shadow evidence counters hoisted from
				// the deferred compare lambda to site-function statics
				// so the replace gate can read them. Incremented ONLY
				// on ok compares; mismatched BEFORE compared.
				static std::atomic<uint64_t> argsgen_shadow_compared {0};
				static std::atomic<uint64_t> argsgen_shadow_mismatched {0};
				// ARGSGEN-ACT: split the ok-compare counter by whether the
				// observed match was value-bearing (a nonzero output word) or
				// zero-consistent. lo = halve ? C[4]>>1 : C[4] and hi = C[5]
				// (write_hi only), so {0,0} is also what a wrong counter word,
				// a 0/1 counter under halving, or an untouched zero output
				// produces: it proves the native op executed and wrote the
				// bound words, not that the copy/halve value path is wired.
				// Only argsgen_shadow_strong opens the replace gate.
				static std::atomic<uint64_t> argsgen_shadow_strong {0};
				static std::atomic<uint64_t> argsgen_shadow_zero_consistent {0};
				static std::atomic<uint64_t> argsgen_evidence_gate_logged {0};
				// ARGSGEN-ACT: hoisted out of the sampled/replace block so the
				// ident histogram can report the replaced count.
				static std::atomic<uint64_t> replaced_ops {0};
				static constexpr uint64_t    kArgsGenEvidenceStrongK = 1; // ARGSGEN-ACT
				// ARGSGEN-WARMUP: sample the first K dispatches regardless of
				// the every-64th stride. The stride alone samples only index 0
				// (dispatch_index % 64 == 0), i.e. the first finalizer dispatch
				// -- whose C[4]/C[5] counters are still zero-valued -- so a run
				// that dispatches the finalizer a handful of times never
				// compares a real counter value (ARGSGEN-ACT §4). K == the
				// arena-ring depth below, so a fully backed-up warm-up burst
				// (all K compares in flight) never suppresses a sample.
				static constexpr uint64_t kArgsGenWarmupSamples = 4; // ARGSGEN-WARMUP
				static constexpr uint32_t kArgsGenRingSlots     = 4; // ARGSGEN-WARMUP
				const uint64_t dispatch_index    = argsgen_seen.fetch_add(1, std::memory_order_relaxed);
				const bool     sampled_shadow    = shadow_enabled &&
				                               (dispatch_index < kArgsGenWarmupSamples || // ARGSGEN-WARMUP
				                                dispatch_index % 64 == 0);
				const bool     replace_candidate = replace_enabled && !sampled_shadow;
				if (sampled_shadow || replace_candidate) {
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
					// ARGSGEN-WIRE: evidence-carrying variant of note_fallback
					// for ValidateArgsGenDescEx failures. Same counter/throttle
					// as note_fallback; `reject` is the shared-core value, so
					// the gate decision is identical (caller checks !ok()).
					const auto note_fallback_evidence =
					    [&](const NativeBackend::ArgsGenValidationEvidence& evidence, const char* what) {
						    const NativeBackend::ArgsGenReject reason = evidence.reject;
						    const uint32_t index = static_cast<uint32_t>(reason) < 16
						                               ? static_cast<uint32_t>(reason)
						                               : 15u;
						    const uint64_t n =
						        replace_fallback[index].fetch_add(1, std::memory_order_relaxed) + 1;
						    if (replace_candidate && n <= 8) {
							    LOGF("[argsgen-replace] fallback reason=%s stage=%s role=%s (%s) "
							         "counter_cap=%u counter_req=%u tick=%llu n=%llu\n",
							         NativeBackend::ArgsGenRejectName(reason),
							         NativeBackend::ArgsGenValidationStageName(evidence.stage),
							         NativeBackend::ArgsGenRoleName(evidence.failing_role), what,
							         evidence.counter_capacity_words, evidence.counter_required_words,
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
							// ARGSGEN-ACT: hist fields appended (existing fields
							// unchanged): sampled ok compares, their value-bearing /
							// zero-consistent split, mismatches and replaced ops.
							LOGF("[argsgen] ident counters=0x%016" PRIx64 " lo=0x%016" PRIx64
							     " hi=0x%016" PRIx64 " flag=0x%016" PRIx64 " s6=0x%08" PRIx32
							     " write_hi=%d tick=%llu compared=%llu strong=%llu weak=%llu "
							     "mismatched=%llu replaced=%llu\n",
							     counters_base, lo_base, hi_base, flag_guest, s6, write_hi ? 1 : 0,
							     static_cast<unsigned long long>(
							         m_context.GetCommandScheduler().CurrentTick()),
							     static_cast<unsigned long long>(argsgen_shadow_compared.load()), // ARGSGEN-ACT
							     static_cast<unsigned long long>(argsgen_shadow_strong.load()),   // ARGSGEN-ACT
							     static_cast<unsigned long long>(argsgen_shadow_zero_consistent.load()), // ARGSGEN-ACT
							     static_cast<unsigned long long>(argsgen_shadow_mismatched.load()), // ARGSGEN-ACT
							     static_cast<unsigned long long>(replaced_ops.load()));           // ARGSGEN-ACT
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
							// ARGSGEN-WIRE/BUILD-FIX-3: evidence is a lambda-local
							// below, NOT a mutable capture: CommandStream::Record
							// (commandRecorder.h) invokes the stored callable as
							// const, so a mutable lambda is not viable; and a
							// std::shared_ptr<Evidence> capture would fail Record's
							// trivially-copyable/destructible static_asserts (and
							// leak: stream-stored callables are never destructed).
							// RecordArgsGenEx writes *evidence_out synchronously
							// during the call and retains nothing, and the failure
							// log reads it immediately after, inside this lambda,
							// so a local suffices and preserves the log exactly.
							vk_buffer.RecordRaw([dispatch_copy, pipeline_copy, set, desc](
							                        vk::CommandBuffer cmd) { // BUILD-FIX-3: const-callable
								NativeBackend::ArgsGenValidationEvidence evidence {}; // BUILD-FIX-3: lambda-local, filled via &evidence
								NativeBackend::ArgsGenReject reject = NativeBackend::ArgsGenReject::None;
								const bool recorded = NativeBackend::RecordArgsGenEx(
								    static_cast<VkCommandBuffer>(cmd), dispatch_copy, pipeline_copy,
								    static_cast<VkDescriptorSet>(set), desc, &reject, &evidence);
								if (!recorded) { // ARGSGEN-WIRE: was silently discarded
									static std::atomic<uint64_t> record_failed {0};
									const uint64_t n_failed =
									    record_failed.fetch_add(1, std::memory_order_relaxed) + 1;
									if (n_failed <= 64 || n_failed % 64 == 0) {
										LOGF("[argsgen] record-failed reason=%s stage=%s role=%s "
										     "counter_cap=%u counter_req=%u n=%llu\n",
										     NativeBackend::ArgsGenRejectName(evidence.reject),
										     NativeBackend::ArgsGenValidationStageName(evidence.stage),
										     NativeBackend::ArgsGenRoleName(evidence.failing_role),
										     evidence.counter_capacity_words,
										     evidence.counter_required_words,
										     static_cast<unsigned long long>(n_failed));
									}
								}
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
							// ARGSGEN-WARMUP: arena RING (kArgsGenRingSlots), not
							// one static arena. Each sample round-robins to a free
							// slot; the compare lambda captures its slot and reads
							// ONLY that slot, and the slot is released at the
							// compare tail (after the host read), so a later
							// shadow dispatch can never overwrite a sample before
							// its deferred compare drains (the single-arena race
							// this replaces). Lifecycle: alloc only when
							// in_flight[slot] CAS 0->1 succeeds; release is a
							// release-store of 0 at the compare tail; the alloc
							// CAS is acq_rel, so the arena contents read by the
							// old compare happen-before any reuse. No free slot ->
							// skip the sample (counted), never reuse early.
							// Depth: urgent compares drain between GpuOperations
							// (graphicsRun.cpp ExecutionThread), so steady state
							// is <=1 outstanding per op; N == the warm-up window
							// (4) absorbs a fully backed-up warm-up burst.
							static std::atomic<uint32_t> ring_in_flight[kArgsGenRingSlots] {}; // ARGSGEN-WARMUP
							static std::atomic<uint32_t> ring_cursor {0};                     // ARGSGEN-WARMUP
							static std::atomic<uint64_t> ring_suppressed {0};                 // ARGSGEN-WARMUP
							static Buffer*              argsgen_arena[kArgsGenRingSlots] {}; // ARGSGEN-WARMUP
							const auto release_slot = [](uint32_t ring_slot) { // ARGSGEN-WARMUP
								ring_in_flight[ring_slot].store(0, std::memory_order_release); // ARGSGEN-WARMUP
							}; // ARGSGEN-WARMUP
							uint32_t       slot  = kArgsGenRingSlots; // ARGSGEN-WARMUP: sentinel = none free
							const uint32_t start = ring_cursor.fetch_add(1, std::memory_order_relaxed); // ARGSGEN-WARMUP
							for (uint32_t i = 0; i < kArgsGenRingSlots; ++i) { // ARGSGEN-WARMUP
								const uint32_t candidate = (start + i) % kArgsGenRingSlots; // ARGSGEN-WARMUP
								uint32_t       expected  = 0; // ARGSGEN-WARMUP
								if (ring_in_flight[candidate].compare_exchange_strong( // ARGSGEN-WARMUP
								        expected, 1, std::memory_order_acq_rel,
								        std::memory_order_relaxed)) {
									slot = candidate; // ARGSGEN-WARMUP
									break;            // ARGSGEN-WARMUP
								}
							}
							if (slot == kArgsGenRingSlots) { // ARGSGEN-WARMUP: all slots in flight
								const uint64_t n_suppressed =
								    ring_suppressed.fetch_add(1, std::memory_order_relaxed) + 1;
								if (n_suppressed <= 8 || n_suppressed % 64 == 0) {
									LOGF("[argsgen-shadow] ring-suppressed n=%llu tick=%llu\n",
									     static_cast<unsigned long long>(n_suppressed),
									     static_cast<unsigned long long>(
									         m_context.GetCommandScheduler().CurrentTick()));
								}
								return; // ARGSGEN-WARMUP: skip sample, never reuse
							}
							Buffer*& arena = argsgen_arena[slot]; // ARGSGEN-WARMUP
							if (arena == nullptr || static_cast<VkBuffer>(arena->Handle()) == VK_NULL_HANDLE) {
								delete arena; // ARGSGEN-WARMUP: latched-failure retry (mirrors prefix arena)
								arena = new Buffer(graphics, m_context.GetCommandScheduler(),
								                   MemoryUsage::Download, 0,
								                   AllFlags | vk::BufferUsageFlagBits::eStorageBuffer,
								                   uint64_t {4096});
								if (arena->Handle() == nullptr) {
									note_fallback(NativeBackend::ArgsGenReject::NullBuffer, "arena");
									delete arena;              // ARGSGEN-WARMUP-REVIEW MINOR: un-latch like prefix arena
									arena = nullptr;           // ARGSGEN-WARMUP-REVIEW MINOR
									release_slot(slot); // ARGSGEN-WARMUP
									return;
								}
							}
							const vk::Buffer arena_handle = arena->Handle(); // ARGSGEN-WARMUP
							desc.dispatch_lo_buffer          = static_cast<VkBuffer>(arena_handle);
							desc.dispatch_lo_offset_bytes    = 0;
							desc.dispatch_lo_capacity_words  = 1;
							infos[2] = {arena_handle, 0, 4};
							if (write_hi) {
								desc.dispatch_hi_buffer         = static_cast<VkBuffer>(arena_handle);
								desc.dispatch_hi_offset_bytes   = 0;
								desc.dispatch_hi_capacity_words = 1;
								infos[3] = {arena_handle, 16, 4};
							} else {
								infos[3] = infos[4];
							}
							// ARGSGEN-WIRE: Ex shares the ValidateArgsGenDesc core,
							// so `validation.reject` gates exactly as before.
							const auto validation = NativeBackend::ValidateArgsGenDescEx(desc); // ARGSGEN-WIRE
							if (!validation.ok()) {
								note_fallback_evidence(validation, "shadow-desc"); // ARGSGEN-WIRE
								release_slot(slot); // ARGSGEN-WARMUP: nothing recorded/compared
								return;
							}
							vk::DescriptorSet set = alloc_argsgen_set(infos);
							if (set == nullptr) {
								note_fallback(NativeBackend::ArgsGenReject::InvalidArgument, "descriptor-set");
								release_slot(slot); // ARGSGEN-WARMUP
								return;
							}
							vk_buffer.fillBuffer(arena_handle, 0, 32, 0xdeadbeefu);
							record_native(desc, set);
							auto* const cache_ptr       = &cache;
							auto* const scheduler_ptr   = &m_context.GetCommandScheduler(); // COMPARE-FIX2
							Buffer* const arena_ptr     = arena; // ARGSGEN-WARMUP: this slot only
							const uint64_t tick         = m_context.GetCommandScheduler().CurrentTick();
							const vk::Device device     = graphics.device;
							const vk::DescriptorPool pool = argsgen_pool;
							PostShadowCompare(m_context.GetCommandScheduler(), // COMPARE-RELOCATE (was DeferHostOperation/RunOperation)
							    // ARGSGEN-WIRE: counters_base/flag_guest added for the
							    // mismatch-only stage test below (diagnostic only).
							    [cache_ptr, scheduler_ptr, arena_ptr, lo_base, hi_base, counters_base, flag_guest, // COMPARE-FIX2: +scheduler_ptr
							     write_hi, tick, device, pool, set, slot]() mutable { // ARGSGEN-WARMUP: +slot
								    // GATE-FIX B2/M2: counters are the hoisted
								    // site statics (argsgen_shadow_*).
								    uint32_t guest_lo = 0, guest_hi = 0;
								    bool ok = CompareSyncDownload(*cache_ptr, *scheduler_ptr, lo_base, 4, tick); // COMPARE-FIX2 (was DownloadMemorySync)
								    ok = LibKernel::Memory::TryReadBacking(lo_base, &guest_lo, 4) && ok;
								    if (write_hi) {
									    ok = CompareSyncDownload(*cache_ptr, *scheduler_ptr, hi_base, 4, tick) && ok; // COMPARE-FIX2 (was DownloadMemorySync)
									    ok = LibKernel::Memory::TryReadBacking(hi_base, &guest_hi, 4) && ok;
								    }
								    arena_ptr->Invalidate(0, 32);
								    std::array<uint32_t, 8> native {};
								    std::memcpy(native.data(), arena_ptr->Mapped().data(), 32);
								    const bool lo_match = native[0] == guest_lo;
								    const bool hi_match = !write_hi || native[4] == guest_hi;
								    // ARGSGEN-ACT: a match is value-bearing only when an
								    // observed output word is nonzero. lo/hi are the
								    // finalizer's OUT1[0]=halve?C[4]>>1:C[4] and
								    // OUT2[0]=C[5]; {0,0} is also produced by zero counters,
								    // C[4]==1 under halving, a wrong-but-zero counter word,
								    // or an unwritten zero output -- it proves the native op
								    // ran and wrote the bound words, not the value path.
								    const bool value_bearing = guest_lo != 0 || (write_hi && guest_hi != 0); // ARGSGEN-ACT
								    // ARGSGEN-ACT: for a zero-consistent match, snapshot the
								    // counter inputs (read-only diagnostic, same helper
								    // discipline as the mismatch stage test: allow_register
								    // = false) so the log documents WHY the outputs are zero.
								    uint32_t counter_lo = 0, counter_hi = 0; // ARGSGEN-ACT
								    bool     counter_ok = false;            // ARGSGEN-ACT
								    if (ok && !value_bearing) {              // ARGSGEN-ACT
									    std::array<uint32_t, 6> counter_words {}; // ARGSGEN-ACT
									    const uint64_t counter_bytes = write_hi ? 24u : 20u; // ARGSGEN-ACT
									    counter_ok = CompareSyncDownload(*cache_ptr, *scheduler_ptr, counters_base, // ARGSGEN-ACT
									                                     counter_bytes, tick, false);
									    counter_ok = LibKernel::Memory::TryReadBacking(counters_base, // ARGSGEN-ACT
									                                                  counter_words.data(),
									                                                  counter_bytes) &&
									                 counter_ok; // ARGSGEN-ACT
									    if (counter_ok) { // ARGSGEN-ACT
										    counter_lo = counter_words[4]; // ARGSGEN-ACT
										    if (write_hi) counter_hi = counter_words[5]; // ARGSGEN-ACT
									    } // ARGSGEN-ACT
								    } // ARGSGEN-ACT
								    // GATE-FIX B2/M2: count ONLY ok compares;
								    // mismatched increments BEFORE compared.
								    uint64_t n_compared =
								        argsgen_shadow_compared.load(std::memory_order_acquire);
								    uint64_t n_mismatch =
								        argsgen_shadow_mismatched.load(std::memory_order_acquire);
								    if (ok) {
									    if (!lo_match || !hi_match) {
										    n_mismatch = argsgen_shadow_mismatched.fetch_add(
										        1, std::memory_order_acq_rel) + 1;
									    } else if (value_bearing) { // ARGSGEN-ACT
										    argsgen_shadow_strong.fetch_add(1, std::memory_order_acq_rel);
									    } else { // ARGSGEN-ACT
										    argsgen_shadow_zero_consistent.fetch_add(1, std::memory_order_acq_rel);
									    }
									    n_compared = argsgen_shadow_compared.fetch_add(
									        1, std::memory_order_acq_rel) + 1;
								    } else {
									    static std::atomic<uint64_t> compare_failed {0}; // GATE-FIX B2
									    const uint64_t n_failed =
									        compare_failed.fetch_add(1, std::memory_order_relaxed) + 1;
									    if (n_failed <= 8 || n_failed % 64 == 0) {
										    LOGF("[argsgen-shadow] compare-failed tick=%llu "
										         "compared=%llu mismatched=%llu ok=0 n_failed=%llu\n",
										         static_cast<unsigned long long>(tick),
										         static_cast<unsigned long long>(n_compared),
										         static_cast<unsigned long long>(n_mismatch),
										         static_cast<unsigned long long>(n_failed));
									    }
								    }
								    if (ok && lo_match && hi_match) {
									    if (n_compared <= 8) {
										    // ARGSGEN-ACT: class + counter-input fields appended
										    // (existing fields unchanged).
										    LOGF("[argsgen-shadow] match lo=0x%08x hi=0x%08x write_hi=%d "
										         "tick=%llu compared=%llu mismatched=%llu ok=%d "
										         "class=%s counter_lo=0x%08x counter_hi=0x%08x "
										         "counter_ok=%d\n",
										         guest_lo, guest_hi, write_hi ? 1 : 0,
										         static_cast<unsigned long long>(tick),
										         static_cast<unsigned long long>(n_compared),
										         static_cast<unsigned long long>(n_mismatch), ok ? 1 : 0,
										         value_bearing ? "strong" : "zero-consistent", // ARGSGEN-ACT
										         counter_lo, counter_hi, counter_ok ? 1 : 0);   // ARGSGEN-ACT
									    }
								    } else if (ok) { // GATE-FIX2 MINOR-5: !ok counted nothing above but DID log compare-failed (not silent); this branch is ok-only mismatch
									    if (n_mismatch <= 64 || n_mismatch % 64 == 0) {
										    LOGF("[argsgen-shadow] MISMATCH lo guest=0x%08x native=0x%08x "
										         "hi guest=0x%08x native=0x%08x write_hi=%d tick=%llu "
										         "compared=%llu mismatched=%llu ok=%d\n",
										         guest_lo, native[0], guest_hi, native[4], write_hi ? 1 : 0,
										         static_cast<unsigned long long>(tick),
										         static_cast<unsigned long long>(n_compared),
										         static_cast<unsigned long long>(n_mismatch), ok ? 1 : 0);
										    // ARGSGEN-WIRE: mismatch-only host stage-test
										    // (inside the existing first-N throttle;
										    // diagnostic only, never gates). Snapshot
										    // counter words 0..4 (+5 when write_hi,
										    // 24B) and the flag word now; counters may
										    // have moved since dispatch, so attribution
										    // is approximate: expected==native!=guest
										    // points guest-side, expected==guest!=native
										    // points native-side, neither means the
										    // staged snapshot explains neither.
										    std::array<uint32_t, 6> staged_counters {};
										    uint32_t staged_flag = 0;
										    const uint64_t staged_bytes = write_hi ? 24u : 20u;
										    bool staged_ok =
										        CompareSyncDownload(*cache_ptr, *scheduler_ptr, counters_base, staged_bytes, tick, false); // COMPARE-FIX2 (was DownloadMemorySync) // COMPARE-FIX5: staged read-only diagnostic, never register
										    staged_ok = LibKernel::Memory::TryReadBacking(
										                    counters_base, staged_counters.data(),
										                    staged_bytes) &&
										                staged_ok;
										    staged_ok = CompareSyncDownload(*cache_ptr, *scheduler_ptr, flag_guest, 4, tick, false) && staged_ok; // COMPARE-FIX2 (was DownloadMemorySync) // COMPARE-FIX5: staged read-only diagnostic, never register
										    staged_ok = LibKernel::Memory::TryReadBacking(flag_guest, &staged_flag,
										                                                  4) &&
										                staged_ok;
										    NativeBackend::ArgsGenHostInputs host_in {};
										    host_in.counters       = staged_counters.data();
										    host_in.counter_words  = write_hi ? 6u : 5u;
										    host_in.flags          = staged_flag;
										    host_in.write_lo       = true;
										    host_in.write_hi       = write_hi;
										    host_in.write_draw     = false;
										    const auto expected  = NativeBackend::ArgsGenGuestReferenceEx(
										        host_in); // ARGSGEN-WIRE
										    const auto diff = NativeBackend::CheckArgsGenHostDifferential(
										        host_in); // ARGSGEN-WIRE
										    LOGF("[argsgen-shadow] stage-test staged_ok=%d "
										         "expected_lo=0x%08x expected_hi=0x%08x "
										         "native_lo=0x%08x native_hi=0x%08x "
										         "guest_lo=0x%08x guest_hi=0x%08x "
										         "c4=0x%08x c5=0x%08x flag=0x%08x halve=%u "
										         "ref_ok=%d ref_reject=%s diff_ok=%d diff_mask=0x%x\n",
										         staged_ok ? 1 : 0, expected.outputs.lo,
										         expected.outputs.hi, native[0], native[4], guest_lo,
										         guest_hi, staged_counters[4], staged_counters[5],
										         staged_flag, expected.halve_condition,
										         expected.ok() ? 1 : 0,
										         NativeBackend::ArgsGenRejectName(expected.reject),
										         diff.ok() ? 1 : 0, diff.mismatch_mask);
									    }
								    }
								    if (set != nullptr) {
									    const auto freed = device.freeDescriptorSets(pool, 1, &set);
									    (void)freed;
								    }
								    // ARGSGEN-WARMUP: the slot's arena was read above
								    // (memcpy into `native`); release last so the slot
								    // can only be reused after this compare has drained.
								    ring_in_flight[slot].store(0, std::memory_order_release); // ARGSGEN-WARMUP
							    });
							return;
						}
						// Replacement: native op into the REAL buffers.
						// GATE-FIX B2: evidence threshold BEFORE recording
						// (sampled dispatches above stay shadow+guest).
						// ARGSGEN-ACT: the old threshold (>=64 ok compares) is
						// unreachable for this finalizer: only every 64th
						// dispatch is sampled and d812 runs a handful of times
						// per run, so a run yields exactly ONE sampled compare
						// (6801/6805/6806: ident once, compared=1). Require K=1
						// STRONG (value-bearing, nonzero output) ok compare and
						// 0 mismatches instead. A zero-consistent match does not
						// count: it cannot distinguish the correct counter words
						// from wrong-but-zero ones, nor exercise the halve/copy
						// path, so it must not open a guest-suppressing replace.
						// Acquire loads, mismatched first (M2); mismatched is
						// re-loaded after the evidence loads and must still be 0.
						// Residual race (honest): a deferred compare whose
						// mismatched increment lands AFTER the final
						// re-load is not seen by this decision; the window
						// is narrowed to that post-final-load interval,
						// not eliminated.
						{
							const uint64_t evidence_mismatched_first = // GATE-FIX2 MAJOR-1
							    argsgen_shadow_mismatched.load(std::memory_order_acquire); // GATE-FIX B2/M2
							const uint64_t evidence_compared =
							    argsgen_shadow_compared.load(std::memory_order_acquire); // GATE-FIX B2/M2
							const uint64_t evidence_strong = // ARGSGEN-ACT
							    argsgen_shadow_strong.load(std::memory_order_acquire); // ARGSGEN-ACT
							const uint64_t evidence_mismatched = // GATE-FIX2 MAJOR-1: re-load
							    argsgen_shadow_mismatched.load(std::memory_order_acquire);
							if (evidence_strong < kArgsGenEvidenceStrongK || // ARGSGEN-ACT
							    evidence_mismatched_first != 0 ||            // GATE-FIX2
							    evidence_mismatched != 0) {                  // GATE-FIX2
								note_fallback(NativeBackend::ArgsGenReject::InvalidArgument,
								              "shadow-evidence-gate"); // GATE-FIX B2
								const uint64_t n_logged = argsgen_evidence_gate_logged.fetch_add(
								    1, std::memory_order_relaxed) + 1;
								if (n_logged <= 8 || n_logged % 64 == 0) {
									// ARGSGEN-ACT: strong/weak/K appended (existing fields kept).
									LOGF("[argsgen-replace] evidence-gate compared=%llu mismatched=%llu "
									     "tick=%llu n=%llu strong=%llu weak=%llu K=%llu\n",
									     static_cast<unsigned long long>(evidence_compared),
									     static_cast<unsigned long long>(evidence_mismatched),
									     static_cast<unsigned long long>(
									         m_context.GetCommandScheduler().CurrentTick()),
									     static_cast<unsigned long long>(n_logged),
									     static_cast<unsigned long long>(evidence_strong), // ARGSGEN-ACT
									     static_cast<unsigned long long>(argsgen_shadow_zero_consistent.load()), // ARGSGEN-ACT
									     static_cast<unsigned long long>(kArgsGenEvidenceStrongK)); // ARGSGEN-ACT
								}
								return;
							}
						}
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
						// ARGSGEN-WIRE: Ex shares the ValidateArgsGenDesc core,
						// so `validation.reject` gates exactly as before.
						const auto validation = NativeBackend::ValidateArgsGenDescEx(desc); // ARGSGEN-WIRE
						if (!validation.ok()) {
							note_fallback_evidence(validation, "replace-desc"); // ARGSGEN-WIRE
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
							// ARGSGEN-WIRE: append validation evidence summary
							// (stage will be "none" on this success path).
							LOGF("[argsgen-replace] replaced write_hi=%d tick=%llu total=%llu "
							     "stage=%s counter_cap=%u counter_req=%u flag_cap=%u flag_req=%u\n",
							     write_hi ? 1 : 0,
							     static_cast<unsigned long long>(
							         m_context.GetCommandScheduler().CurrentTick()),
							     static_cast<unsigned long long>(n_replaced),
							     NativeBackend::ArgsGenValidationStageName(validation.stage),
							     validation.counter_capacity_words, validation.counter_required_words,
							     validation.flag_capacity_words, validation.flag_required_words);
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
		} else if ((prefixscan_replaced || argsgen_replaced) && rt_pass == 0) { // PM4-D2B
			// L3-SCAN3/L3-ARGSGEN: guest suppressed; op-ts/breadcrumb/linked/counter
			// bookkeeping below still runs, via the native counter.
			// PM4-D2B: `rt_pass == 0` is belt-and-suspenders -- both replaced
			// flags are already rt0-gated today (see their set sites), so this
			// is behavior-identical now; it stops a future replace arm from
			// reintroducing counting on sampled/check dispatches.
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
		// PROVEN-BY-EXEC: SUCCESS tail -- stamp written bound buffers only
		// when the guest dispatch was actually recorded above (dispatch /
		// dispatchBase arms). The predicate mirrors NotePm4Dispatch
		// below: op_ts_suspect (dispatch withheld) and the
		// prefixscan/argsgen-replaced arms (guest suppressed, native op
		// recorded instead) stamp nothing; check passes (rt_pass != 0)
		// stamp nothing (live guest pass rt_pass==0 stamps when it runs).
		// No-pipeline/RuntimeTablesFit returns at the lambda head precede
		// this point entirely.
		if (rt_pass == 0 && !op_ts_suspect && !prefixscan_replaced && !argsgen_replaced) { // PROVEN-BY-EXEC
			NoteProvenWrittenBuffers(m_context.GetBufferCache(), bindings, program);         // PROVEN-BY-EXEC
		} // PROVEN-BY-EXEC
		// PREFIX-FIX2: post-dispatch snapshot copies, recorded AFTER the
		// guest dispatch above in the same record lambda/stream (valid
		// only on the sampled-shadow arm; guest-suppressed/suspect arms
		// never fill it). Wait(tick) in the compare covers this segment.
		NativeBackend::RecordPrefixScanShadowSnapshot(prefix_snapshot); // PREFIX-FIX2
		OpTimestamps::Stamp(vk_buffer, op_ts_pair, true);
		if (!op_ts_suspect && !prefixscan_replaced && !argsgen_replaced && rt_pass == 0) { // PM4-D2B (PM4-D2): check passes never count; sampled dispatches count 0 (PM4_COUNTERS §7.5 D2)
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
		// DEFER2-FIX (M3): thin-resolved success executes the guest dispatch
		// via thin, so it supersedes an identical retained record exactly
		// like the full-path live-match drop above (idempotent there; this
		// call guarantees the drop on the thin-success path itself, with
		// live cs_regs -- REPLAY-3 widened signature).
		if (DeferredReplayEnabled() && DeferredReplayBudget() > 0 && !m_retained_dispatches.empty()) {
			DeferredReplayLiveMatchDrop(RetainedDispatchKind::ProducerDirect, input_info, cs_regs, mode, 0, false,
			                            vk::DispatchIndirectCommand {},
			                            {input_info.workgroup_counts[0], input_info.workgroup_counts[1],
			                             input_info.workgroup_counts[2]});
		}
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
		// WEDGE-ATTR: bracket the clamp helper dispatch. It is recorded
		// before the guest dispatch's own op-ts pair, so a wedge here left
		// no pending pair and the sampler logged no wedge candidate (run
		// 6814 ring timeout, hanging op type=dispatch-indirect). The pair is
		// allocated only on this executed path -- the cpu_args refusal arm
		// returns before Record -- so blocked/skipped dispatches still
		// allocate nothing. xyz stays 0x0x0: the indirect grid lives in the
		// args buffer and is unresolved at this point (same convention as
		// the DispatchIndirect GPU-args arm).
		const uint32_t op_ts_pair =
		    OpTimestamps::Alloc(graphics, "dispatch-clamp", shader_hash, scheduler.CurrentTick(), 0, 0, 0);
		OpTimestamps::Stamp(CommandRecorder {vk_buffer}, op_ts_pair, false); // WEDGE-ATTR
		vk_buffer.dispatch(1, 1, 1);
		OpTimestamps::Stamp(CommandRecorder {vk_buffer}, op_ts_pair, true); // WEDGE-ATTR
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

// FB3C-P9: per-range evidence audit for the freshness gate. A dispatch may
// release only when execution-proven GPU-write evidence covers every range it
// actually READS, not just one range of the set (6809 e7a01e45: ONE fresh GPU
// range released the classic-indirect dispatch while another consumed range
// was still unwritten -> the dispatch wedged the ring -> device lost). The
// range classes come from ConsumerRangesOf (renderCompute.cpp:1633):
//   REQUIRED (1) bound buffer sources of BufferResources the shader reads
//            (ShaderIR.h BufferResource::read, descriptor_index ->
//            buffer_sources; ProducerRangesOf :1314 copies exactly these
//            address/size pairs),
//   REQUIRED (2) the guest args range (classic DispatchIndirect appends it at
//            the snapshot; it is read for the grid dims). FB3C-P11: EXCLUDED
//            when cpu_args -- the args words are host-read mirror data already
//            freshness-checked at entry (no pending guest ops / GPU-dirty /
//            GPU-modified, nonzero, DispatchGuard-bounded) and legitimately
//            carry no proven GPU-write tick, so requiring GPU ticks there
//            false-blocks. Every bound buffer range the shader reads stays
//            REQUIRED: the shader still reads SRT/record buffers through BDA
//            even when the args words are CPU-clean (6820 e7a01e45 wedge),
//   EXCLUDED - DMA reach-estimate windows (ConsumerRangesOf :1648 dma_windows
//            loop): a megabyte-scale reach, not a bound extent; no proven
//            feed can ever cover it, so requiring it would permanently block
//            every DMA-using dispatch,
//   EXCLUDED - AppendExtendedStageRanges entries (:1392: self-sized mapped
//            heads, dma table / record-table targets, indirect write-table
//            targets): real resources but not attributable to a read
//            BufferResource here; indirect write-table targets are this
//            dispatch's OUTPUTS, which by construction have no prior tick.
//            They are reported as ranges_total - ranges_required so a
//            residual wedge can be attributed to this class next run,
//   EXCLUDED - bound sources the shader only WRITES: their first use cannot
//            have a prior proven tick (this dispatch produces it), so
//            requiring them would deadlock.
// writer_tick = min over the required ranges, forced to 0 when any required
// range has no tick (the all-range requirement). An empty required set falls
// back to the pre-P9 max-over-ranges breadth so odd dispatches keep their old
// behaviour. include_uploads preserves the caller's FB3C-P8 provenance
// choice (GPU-only while armed).
struct Fb3cRangeEvidence { // FB3C-P9
	uint32_t total      = 0;
	uint32_t required   = 0;
	uint32_t with_tick  = 0;
	uint32_t missing    = 0;
	uint64_t min_tick   = 0; // min over required ranges WITH a tick
	uint64_t max_tick   = 0; // max over required ranges WITH a tick
	uint64_t writer_tick = 0; // min over required incl. missing (0 = blocked)
	uint64_t first_missing_addr = 0;
	uint64_t first_missing_size = 0;
	std::array<std::pair<uint64_t, uint64_t>, 4> missing_sample {}; // FB3C-P9: first K, for the throttled line
};

static Fb3cRangeEvidence Fb3cCollectRangeEvidence( // FB3C-P9
    BufferCache& cache, const ShaderRecompiler::IR::CompiledShaderInfo& program,
    const PreparedBindings& bindings, std::span<const std::pair<uint64_t, uint64_t>> ranges,
    bool include_uploads, uint64_t args_addr = 0, uint64_t args_size = 0,
    bool args_required = true) { // FB3C-P11: false for cpu_args (args excluded from required, still in total)
	Fb3cRangeEvidence out; // FB3C-P9
	out.total = static_cast<uint32_t>(ranges.size()); // FB3C-P9
	std::vector<std::pair<uint64_t, uint64_t>> required; // FB3C-P9
	const auto add_required = [&](uint64_t address, uint64_t size) { // FB3C-P9
		if (size == 0) return; // FB3C-P9
		const std::pair range {address, size}; // FB3C-P9
		if (std::ranges::find(required, range) == required.end()) required.push_back(range); // FB3C-P9
	}; // FB3C-P9
	for (const auto& resource: program.info.buffers) { // FB3C-P9: class (1)
		if (!resource.read || resource.descriptor_index == UINT32_MAX || // FB3C-P9
		    resource.descriptor_index >= bindings.buffer_sources.size()) { // FB3C-P9
			continue; // FB3C-P9
		} // FB3C-P9
		const auto& source = bindings.buffer_sources[resource.descriptor_index]; // FB3C-P9
		add_required(source.address, source.size); // FB3C-P9
	} // FB3C-P9
	if (args_required) add_required(args_addr, args_size); // FB3C-P9: class (2), classic indirect only; FB3C-P11: cpu_args excludes the host-written args range
	out.required = static_cast<uint32_t>(required.size()); // FB3C-P9
	if (out.required == 0) { // FB3C-P9: no attributable read range -> pre-P9 breadth
		for (const auto& [address, size]: ranges) { // FB3C-P9
			const auto tick = cache.LatestProvenGpuWriteTick(address, size, include_uploads); // FB3C-P9
			if (tick == 0) continue; // FB3C-P9
			++out.with_tick; // FB3C-P9
			out.max_tick = std::max(out.max_tick, tick); // FB3C-P9
			out.min_tick = out.min_tick == 0 ? tick : std::min(out.min_tick, tick); // FB3C-P9
		} // FB3C-P9
		out.writer_tick = out.max_tick; // FB3C-P9
		return out; // FB3C-P9
	} // FB3C-P9
	uint64_t min_all = UINT64_MAX; // FB3C-P9
	bool     have_tick = false; // FB3C-P9
	for (const auto& [address, size]: required) { // FB3C-P9
		const auto tick = cache.LatestProvenGpuWriteTick(address, size, include_uploads); // FB3C-P9
		if (tick == 0) { // FB3C-P9: an unwritten required range blocks the whole dispatch
			++out.missing; // FB3C-P9
			if (out.missing == 1) { // FB3C-P9
				out.first_missing_addr = address; // FB3C-P9
				out.first_missing_size = size; // FB3C-P9
			} // FB3C-P9
			if (out.missing <= out.missing_sample.size()) { // FB3C-P9: first K
				out.missing_sample[out.missing - 1] = std::pair<uint64_t, uint64_t> {address, size}; // FB3C-P9
			} // FB3C-P9
			continue; // FB3C-P9
		} // FB3C-P9
		++out.with_tick; // FB3C-P9
		have_tick    = true; // FB3C-P9
		min_all      = std::min(min_all, tick); // FB3C-P9
		out.min_tick = out.min_tick == 0 ? tick : std::min(out.min_tick, tick); // FB3C-P9
		out.max_tick = std::max(out.max_tick, tick); // FB3C-P9
	} // FB3C-P9
	out.writer_tick = (out.missing == 0 && have_tick) ? min_all : 0; // FB3C-P9: all-range min, 0 on any gap
	return out; // FB3C-P9
}

// FB3C-P9: compact single-line rendering of the per-range audit for the
// throttled blocked/released lines (next run must be attributable per range).
static std::string Fb3cRangeEvidenceText(const Fb3cRangeEvidence& evidence) { // FB3C-P9
	std::string missing; // FB3C-P9
	for (uint32_t index = 0; index < evidence.missing && index < evidence.missing_sample.size(); ++index) { // FB3C-P9
		if (!missing.empty()) missing += ','; // FB3C-P9
		missing += fmt::format("0x{:016x}/{}", evidence.missing_sample[index].first, // FB3C-P9
		                       evidence.missing_sample[index].second); // FB3C-P9
	} // FB3C-P9
	return fmt::format("ranges_total={} ranges_required={} ranges_with_tick={} ranges_missing={} " // FB3C-P9
	                   "min_tick={} max_tick={} first_missing=0x{:016x}/{} missing_sample={}", // FB3C-P9
	                   evidence.total, evidence.required, evidence.with_tick, evidence.missing, // FB3C-P9
	                   evidence.min_tick, evidence.max_tick, evidence.first_missing_addr, // FB3C-P9
	                   evidence.first_missing_size, missing); // FB3C-P9
} // FB3C-P9

// ACCEL-DEP (DEP-CONTRACT): snapshot-decoded proven-tick evidence for paths
// that execute WITHOUT PreparedBindings (deferred-replay tails, the
// thin-resolved decline check at the DispatchIndirect call site). Mirrors
// the FB3C-P9 required-range classes from Fb3cCollectRangeEvidence over a
// ResourceSnapshot: (1) bound buffers the shader READS, positional
// snapshot.buffers[i] <-> module buffers[i] (same pairing as thin-resolved
// at renderThin.cpp:867 and DeferredReplayValidateRecord at :10367; short
// descriptors carry no range, zero/invalid guest ranges are skipped --
// validation drops malformed records later), (2) the guest args range when
// include_args_range -- callers pass false for cpu_args (FB3C-P11:
// host-validated mirror words carry no proven tick by design; the
// total==1 snapshot rule stays at the live P11 site, unchanged).
// GPU-only domain (include_uploads=false, FB3C-P8): an upload stamp must
// not release replay/thin execution while the skipped-producer registry
// is live. missing counts ranges with no tick or a tick older than the
// FB3C freshness window.
struct AccelDepSnapshotEvidence { // ACCEL-DEP
	uint32_t required           = 0; // ACCEL-DEP
	uint32_t missing            = 0; // ACCEL-DEP
	uint64_t min_tick           = 0; // ACCEL-DEP
	uint64_t first_missing_addr = 0; // ACCEL-DEP
	uint64_t first_missing_size = 0; // ACCEL-DEP
}; // ACCEL-DEP

static AccelDepSnapshotEvidence AccelDepCollectSnapshotEvidence( // ACCEL-DEP
    BufferCache& cache, const ShaderRecompiler::IR::CompiledShaderInfo& program,
    const ShaderRecompiler::IR::ResourceSnapshot& snapshot, uint64_t now, bool include_read_ranges,
    bool include_args_range, uint64_t args_addr) { // ACCEL-DEP
	AccelDepSnapshotEvidence out; // ACCEL-DEP
	std::vector<std::pair<uint64_t, uint64_t>> required; // ACCEL-DEP
	const auto add_required = [&](uint64_t address, uint64_t size) { // ACCEL-DEP
		if (size == 0 || address == 0 || !GuestRange {address, size}.Valid()) return; // ACCEL-DEP
		const std::pair range {address, size}; // ACCEL-DEP
		if (std::ranges::find(required, range) == required.end()) required.push_back(range); // ACCEL-DEP
	}; // ACCEL-DEP
	if (include_read_ranges) { // ACCEL-DEP
		const auto count = std::min(program.info.buffers.size(), snapshot.buffers.size()); // ACCEL-DEP
		for (size_t index = 0; index < count; ++index) { // ACCEL-DEP
			if (!program.info.buffers[index].read) continue; // ACCEL-DEP
			const auto& value = snapshot.buffers[index]; // ACCEL-DEP
			if (value.dword_count < 4u) continue; // ACCEL-DEP: mirror DeferredReplayValidateRecord
			const auto descriptor = DecodeNativeDescriptor<ShaderBufferResource>(value); // ACCEL-DEP
			add_required(descriptor.Base48(), descriptor.GetSize()); // ACCEL-DEP
		} // ACCEL-DEP
	} // ACCEL-DEP
	if (include_args_range) // ACCEL-DEP
		add_required(args_addr, sizeof(vk::DispatchIndirectCommand)); // ACCEL-DEP
	out.required = static_cast<uint32_t>(required.size()); // ACCEL-DEP
	for (const auto& [address, size]: required) { // ACCEL-DEP
		const auto tick = cache.LatestProvenGpuWriteTick(address, size, false); // ACCEL-DEP: GPU-only (FB3C-P8)
		if (tick == 0 || tick > now || now - tick > Fb3cFreshnessWindowTicks()) { // ACCEL-DEP
			++out.missing; // ACCEL-DEP
			if (out.missing == 1) { // ACCEL-DEP
				out.first_missing_addr = address; // ACCEL-DEP
				out.first_missing_size = size; // ACCEL-DEP
			} // ACCEL-DEP
			continue; // ACCEL-DEP
		} // ACCEL-DEP
		out.min_tick = out.min_tick == 0 ? tick : std::min(out.min_tick, tick); // ACCEL-DEP
	} // ACCEL-DEP
	return out; // ACCEL-DEP
} // ACCEL-DEP

void RenderExecutor::DispatchIndirectThreads(CommandBuffer& buffer, uint64_t args_addr,
                                             uint32_t mode, bool async_compute) {
	EXIT_IF(args_addr == 0 || (args_addr & 3u) != 0 ||
	        (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) == 0);
	m_context.GetCommandScheduler().PopPendingOperations();
	Common::LockGuard lock(m_context.GetMutex());
	// DEFER-REPLAY2: producer replay pass (after PopPendingOperations +
	// mutex held, before live resolve; cheap env+empty gate here).
	if (DeferredReplayEnabled() && !m_retained_dispatches.empty()) {
		DeferredReplayProducerPass(buffer);
	}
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
	// DEFER-REPLAY2: live supersedes an identical retained producer
	// record (same kind/hash/module/sig; capture groups mirrored).
	// DEFER3-FIX (M1(iii)): groups is the capture literal
	// std::array<uint32_t,3>{} (the {0,0,0} grid-in-guest-args sentinel),
	// not a workgroup_counts expression -- closes the DEFER1-FIX2-REVIEW
	// MINOR-5 residual at this live site (values happened to both be
	// {0,0,0} today, but the form must mirror capture exactly).
	if (DeferredReplayEnabled() && DeferredReplayBudget() > 0 && !m_retained_dispatches.empty()) {
		DeferredReplayLiveMatchDrop(RetainedDispatchKind::ProducerIndirectThreads, input_info, cs_regs, mode, args_addr, // DEFER-REPLAY3
		                            false, vk::DispatchIndirectCommand {},
		                            std::array<uint32_t, 3> {}); // DEFER3-FIX (M1(iii))
	}
	const auto& program = input_info.stage.module->info;
	if (input_info.stage.resources->specialization_reads.empty()) {
		(void)TryConsumeComputeMetaClear(input_info, buffer);
	}
	buffer.EndRendering();
	Common::SkipLog::Request(0);
	auto* compiled = m_context.GetPipelineCache().GetComputePipeline(input_info);
	if (!compiled) {
		// DEFER-REPLAY: capture-only retention before the unchanged
		// producer registration below.
		// DEFER1-FIX (M3): thread_groups sentinel -- IndirectThreads grid
		// lives in the guest args buffer at args_addr.
		// DEFER1-FIX2 (MINOR-5): {0,0,0} sentinel: grid in guest args
		// buffer -- passed as a literal, not workgroup_counts (which the
		// indirect path leaves at its {0,0,0} default). Re-read at replay
		// (DeferredReplayRecordIndirectThreads ObtainRange + clamp pass),
		// never a real 0-group grid.
		if (DeferredReplayCaptureEnabledFor(RetainedDispatchKind::ProducerIndirectThreads)) {
			MaybeRetainDispatch(m_retained_dispatches, RetainedDispatchKind::ProducerIndirectThreads, input_info,
			                    cs_regs,
			                    std::array<uint32_t, 3> {}, // DEFER1-FIX2 (MINOR-5)
			                    mode, args_addr, false, vk::DispatchIndirectCommand {}, false,
			                    ProducerRangesOfStage(m_context, input_info.stage),
			                    std::span<const std::pair<uint64_t, uint64_t>> {},
			                    m_context.GetCommandScheduler().CurrentTick(),
			                    static_cast<uint64_t>(m_context.GetGpu().GetFrameNum()));
		}
		// Workstream B v2: see DispatchDirect site (producer registration).
		// DEFER3-FIX2 (MAJOR-2a): unconditional invalidation outside the
		// capture-enabled guard above (mirroring the unconditional
		// NoteProducerSkipped below, which registers even when capture is
		// off and the MaybeRetainDispatch attempt never ran; the erase is
		// a harmless no-op on an empty confirmed set when replay is off,
		// and idempotent with the capture invalidation when it is on).
		DeferredKeyInvalidate(DeferredReplayStats(), program.shader_hash,
		                      input_info.stage.module->id); // DEFER3-FIX2 (MAJOR-2a)
		m_context.GetPipelineCache().NoteProducerSkipped(
		    ProducerRangesOfStage(m_context, input_info.stage), program.shader_hash,
		    input_info.stage.module->id);
		Common::SkipLog::LostAfterLookup(Common::SkipLog::Kind::Dispatch, input_info.stage.module->info.shader_hash);
		return;
	}
	auto& pipeline = *compiled;
	// FB3C-P2: the P1 snapshot block that stood here is MOVED to just after
	// consumer_ranges is computed below (gate-range snapshot: ProducerRangesOfStage
	// ranges != the gate's ConsumerRangesOf ranges -- FB3C-P1-REVIEW MAJOR).
	// The proven tick domain (LatestProvenGpuWriteTick) additionally makes
	// the move safe against bind-manufacture even where bind noting precedes
	// the snapshot: binds never stamp proven ticks.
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
	// BDA-S4-FIX (M3): compute once; span stays valid (thread_local inside
	// ConsumerRangesOf, no intervening Consumer/ProducerRangesOfStage
	// call, NoteProducerSkipped copies synchronously).
	const auto consumer_ranges = ConsumerRangesOf(m_context, input_info.stage, *descriptor_stage);
	// FB3C-P2: freshness-positive writer-evidence snapshot, taken HERE --
	// immediately after consumer_ranges (the exact span the dep gate below
	// gates on; FB3C-P1 sampled ProducerRangesOfStage pre-bind, whose ranges
	// differ from the gate's -- REVIEW MAJOR, now fixed by iterating THAT
	// span). Still before every noting call in this function:
	// PrepareSelfSizedBuffers, PrepareShaderBda (NoteHeapShaderWrites ->
	// NoteGpuWrites bind windows), PrepareIndirectWriteTargets and
	// RebindBuffers all follow below. ConsumerRangesOf itself notes
	// nothing: ProducerRangesOf(bindings) reads prepared buffer_sources,
	// the DMA-window decode reads user_data, and AppendExtendedStageRanges
	// reads descriptors/MappedRanges + a read-only IsRegionGpuModified
	// query (verified: no ObtainRange/NoteGpuWrites/RegisterProven call in
	// either helper). The loop calls no Consumer/ProducerRangesOfStage, so
	// the thread_local span stays valid (BDA-S4-FIX M3 note above).
	// Evidence is the PROVEN domain (LatestProvenGpuWriteTick: bitmap-drain,
	// fence-proven, or PROVEN-BY-EXEC dispatch-success stamps only -- bind
	// registration at PrepareBindings/FindBuffers above never stamps, and
	// NoteProvenWrittenBuffers fires only after a recorded guest dispatch,
	// so it cannot manufacture evidence here; FB3C-P1-REVIEW BLOCKER).
	// Registry-active sampling moves with the
	// snapshot (now post-bind): same-frame prune is idempotent, so sampling
	// after PrepareBindings/FindBuffers observes the same live set the
	// pre-bind sample did (REVIEW item 6). Only the scalar max proven tick
	// and the registry-active flag survive; consumed at the dep gate below.
	// FB3C-P3 (MINOR-1): the max tick, the flag AND an owned copy of
	// consumer_ranges survive: consumer_ranges is a span over
	// ConsumerRangesOf's thread_local vector, refreshed by later calls
	// before the gate, so the gate dep-block test and the confirmed-arm
	// key query use the copy (no recompute at the gate); the tick loop
	// below iterates the copy (identical content at copy time). The
	// taint registration just below keeps its existing consumer_ranges
	// use (pre-existing, unchanged).
	// FB3C-P4 (MINOR-1): the copy is non-const solely so the gate below
	// can overwrite it with a fresh ConsumerRangesOf recompute when
	// freshness is NOT armed at the gate (legacy-mode exactness; see
	// the gate). When armed it is never written after this initialization.
	// FB3C-P6 (6807 redesign; snapshot/gate only, VIS hook below untouched):
	// (1) ARMED LATCH -- a function-static last-live tick, updated whenever
	// this snapshot samples the registry live on ANY indirect-threads
	// dispatch. Gate armed := env && (registry_active_now || latch fresh
	// within the same Fb3cFreshnessWindowTicks window), closing the
	// snapshot-instant hole (registry empty at sample, live later / pruned
	// between dispatches) where pre-P6 fell back to unconditional legacy.
	// (2) ARGS-SPECIFIC EVIDENCE for fb3c (kVisibilityGuestShaderHash):
	// fb3c_writer_tick is the GPU-ONLY proven tick (include_uploads=false,
	// feeds (a)/(b)/(c) only; FB3C-P7 separate upload tick domain, see
	// bufferCache) over ONE range -- the segment remainder
	// [candidate, src_end) of the first segment-resolvable candidate in
	// VIS generation order against descriptor_stage buffer_sources
	// (resolved here WITHOUT downloads: user-data/cs-sgpr decode +
	// segment containment only, exact-base source preferred over
	// first-containing). Run 6807 attempt2 (fresh directory VA
	// 0x10771b9800, no dep overlap) passed pre-P6 on a tick from an
	// UNRELATED consumer range / CPU-upload template; both now excluded.
	// FB3C-P7 M2 truth table (fb3c, latch/registry-armed): segment resolves
	// (>=176B segment, mirrored VIS tail span) -> GPU-only tick over the
	// segment remainder (ev_src=1), released iff writer_tick fresh AND --
	// FB3C-P10 -- the P9 all-range evidence is fresh (ranges_missing==0 and
	// min_tick within the same window); NO
	// candidate resolves -> ev_src=3 (unresolved-none), writer_tick stays
	// 0, NO args_addr fallback evidence (an args-range stamp must not
	// release: the args range is obtain/upload-adjacent, not SRT proof)
	// -> blocked (producer-unwritten) while armed, exactly as intended.
	// Disarmed (env0 / latch stale and registry inactive at snapshot) ->
	// legacy handling at the gate, evidence unused.
	// Non-fb3c shaders have no SRT decode (their s4:s5 pair is not an SRT; no
	// args/SRT decode is added), and FB3C-P8 makes their query GPU-only
	// (uploads excluded) while armed: under a
	// live registry a fresh upload cannot prove the GPU-visible data was
	// executed (6808 e7a0 upload-stamp release). FB3C-P9 then replaces the
	// max-over-ranges breadth with an ALL-RANGE requirement over the ranges
	// the dispatch
	// actually reads (bound read sources + args), so one fresh range can no
	// longer release a dispatch whose other consumed range is unwritten
	// (6809 e7a0 wedge). FB3C-P10 extends the same all-range conjunct to the
	// fb3c arm: 6819 had the SRT tick fresh while 3 of 5 required ranges were
	// missing and the dispatch wedged. Disarmed keeps the pre-P8
	// uploads-included result (unused).
	// Tradeoff: a CPU-only legit producer of the fb3c SRT range (or of a
	// non-fb3c consumer range) false-blocks while armed; env0 (FB3C_P6
	// escape) restores legacy.
	const bool     fb3c_freshness_armed = Fb3cFreshnessReleaseEnabled(); // FB3C-P2: env gate; registry/latch arming below (FB3C-P6)
	std::vector<std::pair<uint64_t, uint64_t>> fb3c_consumer_ranges_snapshot { // FB3C-P3 (MINOR-1); FB3C-P4 (MINOR-1): non-const, see above
	    consumer_ranges.begin(), consumer_ranges.end()}; // FB3C-P3 (MINOR-1)
	uint64_t       fb3c_writer_tick     = 0; // FB3C-P2: max proven tick over consumer_ranges; FB3C-P6: fb3c = GPU-only tick on the evidence range below
	bool           fb3c_registry_active = false; // FB3C-P2: snapshot-instant sample (FB3C-P6: latch below extends it)
	bool           fb3c_gate_armed_snapshot = false; // FB3C-P6: env && (registry now || latch fresh); consumed at the gate (P4 predicate)
	uint64_t       fb3c_last_live_tick_snapshot = 0; // FB3C-P6: latch value at snapshot (logs); 0 = never live
	uint64_t       fb3c_evidence_addr = 0; // FB3C-P6: fb3c evidence range (logs); 0 for non-fb3c
	uint64_t       fb3c_evidence_size = 0; // FB3C-P6
	uint32_t       fb3c_evidence_source = 0; // FB3C-P6: 0 consumer-max (non-fb3c), 1 srt-segment; FB3C-P7: 3 unresolved-none (2 args-fallback REMOVED, M2 fail-closed)
	Fb3cRangeEvidence fb3c_range_evidence {}; // FB3C-P9: per-range audit over the gate span (decision for non-fb3c, diagnostic for fb3c)
	static std::atomic<int64_t> fb3c_last_live_tick {-1}; // FB3C-P6: armed latch; -1 = never sampled live (tick 0 stays distinguishable)
	if (fb3c_freshness_armed) { // FB3C-P2
		fb3c_registry_active = m_context.GetPipelineCache().HasLiveSkippedProducers(); // FB3C-P2
		const auto fb3c_now_snapshot = m_context.GetCommandScheduler().CurrentTick(); // FB3C-P6
		if (fb3c_registry_active) { // FB3C-P6: latch update on ANY indirect-threads snapshot sampling live
			fb3c_last_live_tick.store(static_cast<int64_t>(fb3c_now_snapshot), std::memory_order_relaxed); // FB3C-P6
		} // FB3C-P6
		const auto fb3c_latch = fb3c_last_live_tick.load(std::memory_order_relaxed); // FB3C-P6
		fb3c_last_live_tick_snapshot = fb3c_latch < 0 ? 0 : static_cast<uint64_t>(fb3c_latch); // FB3C-P6
		const bool fb3c_latch_fresh = fb3c_latch >= 0 && fb3c_now_snapshot >= static_cast<uint64_t>(fb3c_latch) && // FB3C-P6
		                              fb3c_now_snapshot - static_cast<uint64_t>(fb3c_latch) <= Fb3cFreshnessWindowTicks(); // FB3C-P6: same reuse window as tick evidence
		fb3c_gate_armed_snapshot = fb3c_registry_active || fb3c_latch_fresh; // FB3C-P6
		// FB3C-P9: per-range evidence over the gate span, computed once here
		// (before the shader-specific branch). Required = bound sources the
		// shader READS + args (indirect only); DMA reach windows, extended
		// table targets and write-only bound sources are excluded -- see
		// Fb3cCollectRangeEvidence. The fb3c args/SRT path below keeps its
		// segment tick as writer_tick; FB3C-P10 also requires this summary
		// (missing==0 AND min_tick fresh) for fb3c, so it is no longer
		// diagnostic-only there -- the SRT range remains ev_addr.
		fb3c_range_evidence = Fb3cCollectRangeEvidence( // FB3C-P9
		    m_context.GetBufferCache(), program, *descriptor_stage, fb3c_consumer_ranges_snapshot, // FB3C-P9
		    !fb3c_gate_armed_snapshot); // FB3C-P9; FB3C-P8: GPU-only while armed
		if (program.shader_hash == NativeBackend::kVisibilityGuestShaderHash) { // FB3C-P6: fb3c args/SRT-specific evidence
			bool fb3c_evidence_resolved = false; // FB3C-P6
			{ // FB3C-P6: s4:s5 candidate decode -- same sources/order as VIS ident (resources masked/raw, then cs sgprs), segment-only
				std::array<uint64_t, 4> fb3c_candidates {}; // FB3C-P6
				uint32_t                fb3c_candidate_count = 0; // FB3C-P6
				const auto              fb3c_add_candidate = [&](uint64_t value) { // FB3C-P6
					if (value != 0 && (value & 3u) == 0 && fb3c_candidate_count < 4) { // FB3C-P6
						fb3c_candidates[fb3c_candidate_count++] = value; // FB3C-P6
					} // FB3C-P6
				}; // FB3C-P6
				const auto& fb3c_user_data = input_info.stage.resources->user_data; // FB3C-P6
				const auto  fb3c_user_word = [&](uint32_t reg, uint32_t& out) -> bool { // FB3C-P6
					if (reg < program.user_data_base) return false; // FB3C-P6
					const uint64_t index = uint64_t {reg} - program.user_data_base; // FB3C-P6
					if (index >= fb3c_user_data.size()) return false; // FB3C-P6
					out = fb3c_user_data[static_cast<size_t>(index)]; // FB3C-P6
					return true; // FB3C-P6
				}; // FB3C-P6
				uint32_t fb3c_s4_lo = 0, fb3c_s4_hi = 0; // FB3C-P6
				if (fb3c_user_word(4, fb3c_s4_lo) && fb3c_user_word(5, fb3c_s4_hi)) { // FB3C-P6
					fb3c_add_candidate(uint64_t {fb3c_s4_lo} | (uint64_t {fb3c_s4_hi & 0xffffu} << 32u)); // FB3C-P6: masked-48 form (VIS)
					fb3c_add_candidate(uint64_t {fb3c_s4_lo} | (uint64_t {fb3c_s4_hi} << 32u)); // FB3C-P6: raw form (VIS)
				} // FB3C-P6
				fb3c_add_candidate(uint64_t {cs_regs.cs_user_sgpr.value[4]} | // FB3C-P6
				                   (uint64_t {cs_regs.cs_user_sgpr.value[5] & 0xffffu} << 32u)); // FB3C-P6
				fb3c_add_candidate(uint64_t {cs_regs.cs_user_sgpr.value[4]} | // FB3C-P6
				                   (uint64_t {cs_regs.cs_user_sgpr.value[5]} << 32u)); // FB3C-P6
				for (uint32_t ci = 0; ci < fb3c_candidate_count && !fb3c_evidence_resolved; ++ci) { // FB3C-P6: first resolvable candidate wins (VIS order)
					bool fb3c_duplicate = false; // FB3C-P6
					for (uint32_t cj = 0; cj < ci; ++cj) { // FB3C-P6
						if (fb3c_candidates[cj] == fb3c_candidates[ci]) fb3c_duplicate = true; // FB3C-P6
					} // FB3C-P6
					if (fb3c_duplicate) continue; // FB3C-P6
					const uint64_t fb3c_guest = fb3c_candidates[ci]; // FB3C-P6
					// FB3C-P6: segment resolution mirroring vis_find_segment
					// (need within source) minus downloads/reads; exact-base
					// source preferred (twin ambiguity residual: multiple
					// exact-base sources, first wins, as in VIS). Need =
					// 176B tail span (VIS minimum). FB3C-P7 M1: no
					// buffers[si].buffer != nullptr conjunct -- buffer_sources
					// address/size containment alone decides (a default
					// {0,0} source naturally fails candidate > size);
					// exact-base preference + tiers unchanged.
					for (uint32_t fb3c_pass = 0; fb3c_pass < 2; ++fb3c_pass) { // FB3C-P6: pass 0 = exact-base only, pass 1 = any containing
						const bool fb3c_exact_only = fb3c_pass == 0; // FB3C-P6
						for (uint32_t si = 0; si < descriptor_stage->buffer_sources.size(); ++si) { // FB3C-P6
							// FB3C-P7-REVIEW MINOR-2: no buffers.size() guard -- buffers[] is
							// resized only in RebindBuffers (after this snapshot), so gating
							// on it falsely skips all sources on a fresh pooled slot;
							// containment below decides ({0,0} default fails candidate > size).
							const auto& fb3c_src = descriptor_stage->buffer_sources[si]; // FB3C-P6
							if (fb3c_guest < fb3c_src.address) continue; // FB3C-P6
							const auto fb3c_off = fb3c_guest - fb3c_src.address; // FB3C-P6
							if (fb3c_off > fb3c_src.size) continue; // FB3C-P6
							if (fb3c_exact_only && fb3c_off != 0) continue; // FB3C-P6
							const auto fb3c_remaining = fb3c_src.size - fb3c_off; // FB3C-P6
							if (fb3c_remaining < 176) continue; // FB3C-P6: VIS tail-span minimum
							fb3c_evidence_addr = fb3c_guest; // FB3C-P6: segment remainder [candidate, src_end)
							fb3c_evidence_size = fb3c_remaining; // FB3C-P6
							fb3c_evidence_source = 1; // FB3C-P6: srt-segment
							fb3c_evidence_resolved = true; // FB3C-P6
							break; // FB3C-P6
						} // FB3C-P6
						if (fb3c_evidence_resolved) break; // FB3C-P6
					} // FB3C-P6
				} // FB3C-P6
			} // FB3C-P6
			if (!fb3c_evidence_resolved) { // FB3C-P7 M2: fail-closed unresolved -- NO args_addr fallback evidence (args range stamp must not release)
				fb3c_evidence_addr = 0; // FB3C-P7 M2: no evidence range
				fb3c_evidence_size = 0; // FB3C-P7 M2
				fb3c_evidence_source = 3; // FB3C-P7 M2: unresolved-none (distinct from 0 consumer-max / 1 srt-segment)
				fb3c_writer_tick = 0; // FB3C-P7 M2: stays 0 -> fb3c_tick_evidence false -> blocked (producer-unwritten) while latch-armed
			} else { // FB3C-P6: resolved segment evidence only
				fb3c_writer_tick = m_context.GetBufferCache().LatestProvenGpuWriteTick( // FB3C-P6: GPU-only (excl. upload feed (d); FB3C-P7 separate upload domain)
				    fb3c_evidence_addr, fb3c_evidence_size, false); // FB3C-P6
			} // FB3C-P6
		} else { // FB3C-P6: non-fb3c -- P9 all-range requirement over read sources (no args/SRT decode)
			// FB3C-P8: while the gate is armed (registry live now or the
			// armed latch is fresh) a fresh UPLOAD stamp cannot prove the
			// GPU-visible args/buffers were executed -- 6808 e7a01e45
			// released on an age-0 upload stamp. Query the GPU-only domain
			// (include_uploads=false) over the same ranges; disarmed keeps
			// the pre-P8 uploads-included result (unused by the gate).
			// FB3C-P9: replace the max-over-ranges breadth with the
			// all-range requirement over the ranges this dispatch actually
			// reads (Fb3cCollectRangeEvidence; computed just above). ONE
			// fresh range must no longer release the whole dispatch while
			// another consumed range is unwritten (6809 e7a01e45 wedge).
			fb3c_writer_tick = fb3c_range_evidence.writer_tick; // FB3C-P9: min over required, 0 on any gap
		} // FB3C-P6
	} // FB3C-P2
	if (m_context.GetPipelineCache().SkippedProducerIntersects(consumer_ranges)) {
		// DEFER3-FIX2 (MAJOR-2b): own-key invalidation immediately before
		// the taint registration (this dispatch's outputs are now
		// skipped/tainted, so any prior confirmation of its key is stale).
		DeferredKeyInvalidate(DeferredReplayStats(), program.shader_hash,
		                      input_info.stage.module->id); // DEFER3-FIX2 (MAJOR-2b)
		m_context.GetPipelineCache().NoteProducerSkipped(
		    consumer_ranges, program.shader_hash, input_info.stage.module->id);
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
		// FB3C-P4 (MINOR-1): legacy-mode exactness. fb3c_gate_armed is the
		// same predicate the freshness gate below uses (env-armed AND
		// registry-active at snapshot; FB3C-P6: OR latch-fresh at snapshot).
		// When it is false (env0, or the
		// registry was inactive at snapshot) no freshness release can
		// fire and tick evidence is unused, so restore HEAD behavior:
		// recompute consumer ranges HERE at the gate instead of using
		// the snapshot for the dep-block test (and, by construction,
		// the keys query -- unreachable when disarmed, and snapshot-based
		// when armed, where overwrite is skipped). Rationale: between
		// snapshot and gate the bind/DMA preparation above (notably the
		// uses_dma CacheDmaBases/PrepareShaderBda path and the rebinds)
		// can change ConsumerRangesOf's result -- ProducerRangesOf over
		// the prepared bindings plus the extended ranges (dma_windows /
		// AppendExtendedStageRanges, incl. the IsRegionGpuModified
		// filter) -- the uses_dma extended-range delta HEAD's
		// gate-time recompute observed and the P3 snapshot-only dep
		// test missed. Lifetime: ConsumerRangesOf returns a span over
		// its thread_local vector, so the recomputed span is copied
		// straight into the owned snapshot vector (assign) before any
		// other ConsumerRangesOf call can refresh that thread_local;
		// both the recompute result and the snapshot stay valid
		// through the gate. When armed the snapshot is kept, so the
		// dep test + keys stay consistent with the snapshot ranges the
		// tick evidence was computed over (P3 behavior, unchanged).
		const bool fb3c_gate_armed = fb3c_freshness_armed && fb3c_gate_armed_snapshot; // FB3C-P4 (MINOR-1) predicate; FB3C-P6: snapshot-instant OR armed-latch freshness (see snapshot)
		if (!fb3c_gate_armed) { // FB3C-P4 (MINOR-1): legacy mode -> gate-time recompute (HEAD)
			const auto fb3c_recomputed_ranges = ConsumerRangesOf(m_context, input_info.stage, *descriptor_stage); // FB3C-P4 (MINOR-1)
			fb3c_consumer_ranges_snapshot.assign(fb3c_recomputed_ranges.begin(), // FB3C-P4 (MINOR-1): owned copy out of the thread_local span
			                                     fb3c_recomputed_ranges.end()); // FB3C-P4 (MINOR-1)
		} // FB3C-P4 (MINOR-1)
		const bool dep_blocked_threads = m_context.GetPipelineCache().SkippedProducerIntersects( // FB3C-P3 (MINOR-1): snapshot copy; FB3C-P4 (MINOR-1): overwritten by gate recompute when disarmed
		    fb3c_consumer_ranges_snapshot); // FB3C-P3 (MINOR-1); FB3C-P4 (MINOR-1)
		// FB3C-P1/P2: freshness-positive release. Non-intersection alone is
		// freshness-blind (run 6798: release at tick 56910 purely by VA
		// rotation away from skipped-producer ranges; no producer ever
		// wrote that allocation's interior -> sentinel-walk wedge ->
		// device lost). When the skipped-producer registry is live
		// (dep-starved regime; sampled at the snapshot above), evidence is
		// EXECUTION-PROVEN only (FB3C-P2): (a) non-intersecting dispatches
		// need a proven GPU-write tick (write-bitmap drain or fence-proven
		// registration -- bufferCache m_proven_write_ticks; NOT merely
		// "recorded": bind-time authoritative ticks/pending commits are
		// deliberately excluded, they manufacture evidence from binding)
		// over consumer_ranges within the freshness window, or (b)
		// dep-blocked dispatches release when every OTHER intersecting
		// skipped-producer key is replay-confirmed (DeferredKeyConfirmed)
		// AND the FB3C-P3/FB3C-P4 guards below hold (no producer-kind
		// retained record for any intersecting key incl. own; no
		// any-kind retained record for ANY intersecting key
		// (FB3C-P4); no any-kind retained record for the own key).
		// Arm (b) was DEAD in P1 (it sat inside the !dep_blocked branch,
		// where the intersecting-key set is empty by construction --
		// REVIEW MAJOR); P2 moves it to the dep-blocked case, which also
		// removes P1's effective one-attempt limitation: a freshness block
		// is not retained/latched, the guest re-issues next tick and the
		// proven tick (persisting in its domain) or a later confirmation
		// can still release that re-issue. PROVEN-BY-EXEC update: SSBO
		// producers that never arm the write bitmap now yield a proven
		// tick from their written bound buffers at dispatch-success
		// record (see bufferCache.h); the remaining gap is BDA-qword-only
		// producers (no written bound range), which still block under a
		// live registry until confirmation or the env0 escape
		// (KYTY_FB3C_FRESHNESS_RELEASE=0 -> legacy drift release).
		// Registry empty at snapshot -> legacy handling
		// below unchanged (healthy runs unaffected).
		// CONFIRMED-ARM SOUNDNESS (FB3C-P2, verified): a key's confirmation
		// cannot survive a re-skip of that key. Every NoteProducerSkipped
		// call site (all 7 in this file: the three !compiled sites and the
		// three taint sites, plus the replay-tail taint) is immediately
		// preceded by an unconditional DeferredKeyInvalidate for the same
		// key, MaybeRetainDispatch invalidates its own key on any capture
		// attempt, and m_skipped_producer_ranges is written only inside
		// PipelineCache::NoteProducerSkipped. Re-registration therefore
		// always erases confirmation first; DeferredKeyConfirmed can only
		// be true for a generation confirmed after its latest skip.
		// Residual (pre-existing, pass-documented): a producer executing
		// LIVE with no retained record cannot be ordered against -- the
		// arm inherits that gap, it does not widen it.
		// FB3C-P3 (MINOR-2): that residual also covers the non-registering
		// drop paths -- dispatches dropped before any skipped-producer
		// registration or retained capture (e.g. the RuntimeTablesFit
		// early return above in this function, graphics draws and other
		// producers skipped outside the three compute registration
		// sites): they leave no registry range and no retained record
		// for the guards below (or the pass) to order against. These are
		// pre-existing registry gaps the confirmed arm inherits; the
		// FB3C-P3/FB3C-P4 guards below do not widen them (they only narrow the
		// arm when a retained record IS present).
		bool fb3c_tick_evidence      = false; // FB3C-P1
		bool fb3c_confirmed_evidence = false; // FB3C-P2: dep-blocked confirmed arm (was dead in P1)
		bool fb3c_freshness_blocked  = false; // FB3C-P1
		bool fb3c_dep_confirmed_release = false; // FB3C-P2
		if (fb3c_gate_armed) { // FB3C-P2 (registry condition kept from P1); FB3C-P4 (MINOR-1): shared armed predicate (see gate recompute above)
			if (!dep_blocked_threads) { // FB3C-P2: tick-evidence arm (proven domain)
				const auto fb3c_now = m_context.GetCommandScheduler().CurrentTick(); // FB3C-P1
				fb3c_tick_evidence = fb3c_writer_tick != 0 && fb3c_writer_tick <= fb3c_now && // FB3C-P1
				                     fb3c_now - fb3c_writer_tick <= Fb3cFreshnessWindowTicks(); // FB3C-P1
				// FB3C-P10: the fb3c-specific arm above (SRT-segment remainder
				// tick, FB3C-P6/P7) is NOT sufficient alone. Run 6819 released
				// fb3ca6c7 at tick 34415 with the SRT tick fresh (writer_tick=
				// 34414) while 3 of 5 required read ranges had NO tick
				// (ranges_missing=3), and the dispatch wedged the ring
				// (pair16785). P9 deliberately kept the all-range computation
				// diagnostic-only for fb3c ("decision unchanged"); P10 makes it
				// part of the decision: require missing==0 AND min_tick fresh
				// within the same window. The SRT range stays the primary
				// evidence address (ev_addr/ev_size/ev_src) for attribution.
				if (program.shader_hash == NativeBackend::kVisibilityGuestShaderHash) { // FB3C-P10
					const bool fb3c_all_ranges_fresh = fb3c_range_evidence.missing == 0 && // FB3C-P10
					    (fb3c_range_evidence.required == 0 || // FB3C-P10-REVIEW MINOR: no required ranges = vacuously fresh (SRT tick still governs)
					     (fb3c_range_evidence.min_tick != 0 && // FB3C-P10
					      fb3c_range_evidence.min_tick <= fb3c_now && // FB3C-P10
					      fb3c_now - fb3c_range_evidence.min_tick <= Fb3cFreshnessWindowTicks())); // FB3C-P10
					fb3c_tick_evidence = fb3c_tick_evidence && fb3c_all_ranges_fresh; // FB3C-P10
				} // FB3C-P10
				fb3c_freshness_blocked = !fb3c_tick_evidence; // FB3C-P2
			} else { // FB3C-P2: confirmed arm -- dep-blocked but all other keys confirmed
				// Keys source mirrors the capture site below / the replay
				// pass: SkippedProducerKeysIntersecting over the gate ranges.
				// FB3C-P3 (MINOR-1): over fb3c_consumer_ranges_snapshot (the
				// copy taken at the snapshot), not a recompute -- the
				// thread_local span may have been refreshed since.
				// FB3C-P4 (MINOR-1): still snapshot here -- this arm is
				// reachable only when fb3c_gate_armed, in which case the
				// disarmed-gate overwrite above was skipped.
				// Own key EXCLUDED from the CONFIRMED test only (below),
				// mirroring the pass self-exclusion (latch_eval own-key
				// skip, producer readiness continue): this dispatch's own
				// taint registration above re-registered consumer_ranges
				// under its own key and invalidated it, so including it
				// in the confirmed test would make the arm vacuously
				// false in exactly the dep-blocked case.
				// FB3C-P3 (MAJOR-1) / FB3C-P4 (MAJOR-1): the confirmed
				// test alone does NOT mirror the pass -- the pass
				// consumer latch / execution re-check additionally
				// require, for EVERY blocked key including the
				// record's own key, (i) no retained PRODUCER record
				// (producer_record_exists) and (ii) no earlier
				// retained record of any kind
				// (earlier_record_for_key_exists). Those are
				// compensating guards the key-confirmation test cannot
				// subsume (a confirmed key with a producer record still
				// live in the store is mid-replay/re-skipped generation,
				// not settled data). The FB3C-P3 guards below add the
				// pass-equivalent conjuncts before release:
				//   (a) NO producer-kind retained record exists for ANY
				//       intersecting key INCLUDING the own key;
				//   (b) FB3C-P4: NO any-kind retained record exists for
				//       ANY intersecting key (not just the own key --
				//       P3 restricted the any-kind scan to the own key,
				//       so an other-key CONSUMER-kind record, which
				//       (a) ignores, passed the gate while the pass
				//       latch/re-check would block on it);
				//   (c) NO any-kind retained record exists for the own
				//       key (P3 (b), kept unconditional: the own key may
				//       not be in fb3c_keys, where (b) would not scan it.
				//       When own key IS in fb3c_keys, (b) subsumes (c)
				//       for it; the redundant scan is kept as prescribed.)
				// With (b) the guards are now pass-equivalent: the
				// latch/re-check any-kind condition (ii) is applied to
				// every blocked key, exactly as here over every
				// intersecting key. In producer-only mode (consumer
				// capture disabled, KYTY_DEFERRED_REPLAY_CONSUMERS off)
				// the store holds producer-kind records only, so
				// any-kind == producer-kind and (b) adds no blocking
				// beyond (a) -- no semantic cost there.
				// The gate dispatch is live (no retained seq of its
				// own); every record in the store predates it, so the
				// unconditional any-kind scans in (b)/(c) are the
				// seq-scoped pass check against this dispatch.
				// Producer-kind test is copied locally from the pass
				// is_producer (the 3 producer kinds); the pass is not
				// refactored. If any guard fails the arm does not
				// release: legacy dep-block + capture-retained
				// handling below applies.
				const auto fb3c_keys = m_context.GetPipelineCache().SkippedProducerKeysIntersecting( // FB3C-P2; FB3C-P3 (MINOR-1): snapshot copy
				    fb3c_consumer_ranges_snapshot); // FB3C-P3 (MINOR-1)
				const std::pair<uint64_t, uint64_t> fb3c_own_key {program.shader_hash, // FB3C-P2
				                                                  input_info.stage.module->id}; // FB3C-P2
				const bool fb3c_has_other_key = std::ranges::any_of(fb3c_keys, [&](const auto& key) { // FB3C-P2
					return key != fb3c_own_key; // FB3C-P2
				}); // FB3C-P2
				const bool fb3c_no_producer_record_for_keys = // FB3C-P3 (MAJOR-1a)
				    std::ranges::all_of(fb3c_keys, [&](const auto& key) { // FB3C-P3 (MAJOR-1a)
					    return std::ranges::none_of(m_retained_dispatches, [&](const auto& entry) { // FB3C-P3 (MAJOR-1a)
						    // FB3C-P3: local copy of the pass is_producer kind test (3 producer kinds)
						    const bool fb3c_is_producer =
						        entry.kind == RetainedDispatchKind::ProducerDirect || // FB3C-P3
						        entry.kind == RetainedDispatchKind::ProducerIndirectThreads || // FB3C-P3
						        entry.kind == RetainedDispatchKind::ProducerIndirect; // FB3C-P3
						    return fb3c_is_producer && entry.shader_hash == key.first && // FB3C-P3
						           entry.module_id == key.second; // FB3C-P3
					    }); // FB3C-P3 (MAJOR-1a)
				    }); // FB3C-P3 (MAJOR-1a)
				const bool fb3c_no_record_for_all_keys_any_kind = // FB3C-P4 (MAJOR-1): guard (b) extended to ALL intersecting keys, any kind
				    std::ranges::all_of(fb3c_keys, [&](const auto& key) { // FB3C-P4 (MAJOR-1)
					    return std::ranges::none_of(m_retained_dispatches, [&](const auto& entry) { // FB3C-P4 (MAJOR-1)
						    return entry.shader_hash == key.first && // FB3C-P4 (MAJOR-1): any kind (no kind test)
						           entry.module_id == key.second; // FB3C-P4 (MAJOR-1)
					    }); // FB3C-P4 (MAJOR-1)
				    }); // FB3C-P4 (MAJOR-1)
				const bool fb3c_no_record_for_own_key = // FB3C-P3 (MAJOR-1b); FB3C-P4 (MAJOR-1): kept unconditional (own key may not be in fb3c_keys)
				    std::ranges::none_of(m_retained_dispatches, [&](const auto& entry) { // FB3C-P3 (MAJOR-1b)
					    return entry.shader_hash == fb3c_own_key.first && // FB3C-P3 (MAJOR-1b): any kind
					           entry.module_id == fb3c_own_key.second; // FB3C-P3 (MAJOR-1b)
				    }); // FB3C-P3 (MAJOR-1b)
				fb3c_confirmed_evidence = fb3c_has_other_key && std::ranges::all_of(fb3c_keys, [&](const auto& key) { // FB3C-P2
					return key == fb3c_own_key || // FB3C-P2: self-exclusion (confirmed test only; FB3C-P3 guards above cover the own key)
					       DeferredKeyConfirmed(DeferredReplayStats(), key.first, key.second); // FB3C-P2
				}) && fb3c_no_producer_record_for_keys && fb3c_no_record_for_all_keys_any_kind && // FB3C-P3 (MAJOR-1); FB3C-P4 (MAJOR-1): any-kind for ALL keys
				    fb3c_no_record_for_own_key; // FB3C-P3 (MAJOR-1); FB3C-P4 (MAJOR-1): unconditional own-key scan kept
				fb3c_dep_confirmed_release = fb3c_confirmed_evidence; // FB3C-P2; FB3C-P3 (MAJOR-1): guards included via fb3c_confirmed_evidence; FB3C-P4 (MAJOR-1)
			} // FB3C-P2; FB3C-P3 (MAJOR-1)
		} // FB3C-P2
		const bool fb3c_blocked = dep_blocked_threads ? !fb3c_dep_confirmed_release // FB3C-P2
		                                              : fb3c_freshness_blocked; // FB3C-P2
		if (fb3c_blocked) { // FB3C-P2
			// DEFER-REPLAY: consumer capture at the dep-block drop site
			// (snapshot/input_info identical to producer captures; dep
			// ranges recomputed here, blocked_by from the new key query).
			// DEFER1-FIX (M3): same {0,0,0} thread_groups sentinel as the
			// ProducerIndirectThreads site -- grid in guest args at args_addr.
			// DEFER1-FIX2 (MINOR-5): {0,0,0} sentinel: grid in guest args
			// buffer (literal, not workgroup_counts).
			// FB3C-P1/P2: freshness-only blocks are NOT retained: blocked_by
			// would be empty, and the replay path
			// (DeferredReplayRecordIndirectThreads) executes without this
			// gate -- an empty blocked_by could read as vacuously ready
			// and bypass the freshness check. Guest re-issue next tick is
			// the retry (same deferral contract as dep-block above); not
			// retained != one-attempt: re-issues re-evaluate both arms
			// (proven tick persists, confirmations accumulate). A
			// dep-blocked dispatch released by the confirmed arm never
			// reaches this block (fb3c_blocked is false), so it is not
			// captured either -- it executes live below.
			if (dep_blocked_threads &&
			    DeferredReplayCaptureEnabledFor(RetainedDispatchKind::ConsumerIndirectThreads)) { // FB3C-P1
				const auto dep_ranges = ConsumerRangesOf(m_context, input_info.stage, *descriptor_stage);
				const auto blocked_by =
				    m_context.GetPipelineCache().SkippedProducerKeysIntersecting(dep_ranges);
				MaybeRetainDispatch(m_retained_dispatches, RetainedDispatchKind::ConsumerIndirectThreads,
				                    input_info, cs_regs,
				                    std::array<uint32_t, 3> {}, // DEFER1-FIX2 (MINOR-5)
				                    mode, args_addr, false, vk::DispatchIndirectCommand {}, false, dep_ranges,
				                    blocked_by, m_context.GetCommandScheduler().CurrentTick(),
				                    static_cast<uint64_t>(m_context.GetGpu().GetFrameNum()));
			}
			if (fb3c_freshness_blocked && !dep_blocked_threads) { // FB3C-P1
				static std::atomic<uint64_t> fb3c_blocked_logged {0}; // FB3C-P1
				const auto                   n = fb3c_blocked_logged.fetch_add(1, std::memory_order_relaxed) + 1; // FB3C-P1
				if (n <= 16) { // FB3C-P1
					LOGF("[fb3c-freshness] blocked shader=0x%016llx tick=%llu writer_tick=%llu window=%llu " // FB3C-P1; FB3C-P6: writer_tick=evidence-range tick
					     "reason=producer-unwritten (no execution-proven gpu-write evidence for this allocation) " // FB3C-P2
					     "latch_tick=%llu ev_addr=0x%016llx ev_size=%llu ev_src=%u %s\n", // FB3C-P6: appended latch/evidence fields; FB3C-P7: ev_src 0 consumer-max / 1 srt-segment / 3 unresolved-none; FB3C-P9: per-range audit
					     static_cast<unsigned long long>(program.shader_hash), // FB3C-P1
					     static_cast<unsigned long long>(m_context.GetCommandScheduler().CurrentTick()), // FB3C-P1
					     static_cast<unsigned long long>(fb3c_writer_tick), // FB3C-P1
					     static_cast<unsigned long long>(Fb3cFreshnessWindowTicks()), // FB3C-P1
					     static_cast<unsigned long long>(fb3c_last_live_tick_snapshot), // FB3C-P6
					     static_cast<unsigned long long>(fb3c_evidence_addr), // FB3C-P6
					     static_cast<unsigned long long>(fb3c_evidence_size), // FB3C-P6
					     fb3c_evidence_source, // FB3C-P6
					     Fb3cRangeEvidenceText(fb3c_range_evidence).c_str()); // FB3C-P9
				} // FB3C-P1
			} // FB3C-P1
			LOGF("GPU: skipped indirect-threads dispatch shader 0x%016llx (dependency-blocked: "
			     "producer skipped, stale/unwritten producer data?)\n",
			     static_cast<unsigned long long>(program.shader_hash));
			Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch, Common::SkipLog::Cause::NoPipeline,
			                      program.shader_hash);
		} else {
			// DEFER3-FIX (M1): guest-execute else-branch (this function is
			// single-body, no rt_pass): a live execution of this consumer
			// supersedes an identical retained ConsumerIndirectThreads
			// record, mirroring the producer live-match placement after
			// resolve and before/at the live dispatch (top of the
			// guest-execute branch; the vis-replaced sub-path below also
			// executes the equivalent dispatch natively, so the whole
			// else-branch is covered). Groups mirror the capture literal
			// std::array<uint32_t,3>{}; cpu words are {} as at capture.
			if (fb3c_freshness_armed && fb3c_gate_armed && (fb3c_tick_evidence || fb3c_confirmed_evidence)) { // FB3C-P1; FB3C-P2: confirmed=1 distinguishes the dep-blocked confirmed arm; FB3C-P6: latch-armed too
				static std::atomic<uint64_t> fb3c_released_logged {0}; // FB3C-P1
				const auto                   n = fb3c_released_logged.fetch_add(1, std::memory_order_relaxed) + 1; // FB3C-P1
				if (n <= 16) { // FB3C-P1
					LOGF("[fb3c-freshness] released-evidence shader=0x%016llx tick=%llu writer_tick=%llu " // FB3C-P1; FB3C-P6: writer_tick=evidence-range tick
					     "confirmed=%d (positive proven writer evidence under live skipped-producer registry) " // FB3C-P2
					     "latch_tick=%llu ev_addr=0x%016llx ev_size=%llu ev_src=%u %s\n", // FB3C-P6: appended latch/evidence fields; FB3C-P7: ev_src 0 consumer-max / 1 srt-segment / 3 unresolved-none; FB3C-P9: per-range audit
					     static_cast<unsigned long long>(program.shader_hash), // FB3C-P1
					     static_cast<unsigned long long>(m_context.GetCommandScheduler().CurrentTick()), // FB3C-P1
					     static_cast<unsigned long long>(fb3c_writer_tick), // FB3C-P1
					     fb3c_confirmed_evidence ? 1 : 0, // FB3C-P1
					     static_cast<unsigned long long>(fb3c_last_live_tick_snapshot), // FB3C-P6
					     static_cast<unsigned long long>(fb3c_evidence_addr), // FB3C-P6
					     static_cast<unsigned long long>(fb3c_evidence_size), // FB3C-P6
					     fb3c_evidence_source, // FB3C-P6
					     Fb3cRangeEvidenceText(fb3c_range_evidence).c_str()); // FB3C-P9
				} // FB3C-P1
			} // FB3C-P1
			if (DeferredReplayEnabled() && DeferredReplayBudget() > 0 && !m_retained_dispatches.empty()) {
				DeferredReplayLiveMatchDrop(RetainedDispatchKind::ConsumerIndirectThreads, input_info, cs_regs,
				                            mode, args_addr, false, vk::DispatchIndirectCommand {},
				                            std::array<uint32_t, 3> {}); // DEFER3-FIX (M1)
			}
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
			//     gates pass (host-downloaded SRT slot scan: VIS-REWORK
			//     best-scored layout candidate_count, sentinel live mask,
			//     live-NaN screen, capacities/alignment/
			//     disjointness via ValidateVisibilityDesc, subgroup 64), the
			//     builder RA present/nonzero (TOKEN-FIX7: was kVisBuilderRa
			//     == 0x9357eb9, stale across builds; via
			//     ComputeDispatchTrace when KYTY_COMPUTE_DISPATCH_ORIGINS=1;
			//     RA 0/unknown falls back), AND shadow evidence has
			//     accumulated >=64 deferred compares with zero mismatches.
			//     TOKEN-FIX8: token match is parallel telemetry/kind-2
			//     evidence only, NOT a conjunct here; the VIS chain is
			//     fb3c hash + nonzero RA + extended evidence gate +
			//     geometry/SRT ident + desc validation above.
			// Ordering (load-bearing): the host snapshot (SRT record words; q72 ident diag)
			// must precede the guest dispatchIndirect record, because
			// DownloadMemorySync appends its copy at the current record point
			// and waits the tick -- a post-guest download would read the
			// post-compaction S, not the staged candidates (same pattern as
			// the prefix-scan probe). The shadow native record itself is
			// still recorded after the guest dispatch in stream order.
			// Offset hypothesis (VISIBILITY.md §7 VIS-LAYOUT-RE, corrected §10):
			// SRT+56/+72 hold BYTE OFFSETS (ticket addr A+*(A+56), index
			// addr A+*(A+72) for per-lane v13 @0x50; VIS-FIX3 relative
			// dumps), +88=s48 NumRecords, +96=E (logged as actuals only).
			// ALL Loop B/C record traffic uses descriptor s48 = the SRT
			// buffer itself (S_MOV s48,s4 @0x60), indexed by v13: slot layout
			// sentinel word @+0w, record @+4..9w (bytes +16/+32).
			// Guest termination is ticket-driven (@0x500), NOT sentinel/inf:
			// the probe terminator heuristic has no guest counterpart, so
			// candidate layouts on the SRT words are scored log-only
			// (sentinel {30,-1} concentration + float plausibility) and the
			// TOP-scored layout feeds the shadow desc; sentinel_popcount==0
			// for every candidate falls back to the unproven-count bucket,
			// except a terminated-at-slot-0 probe (VIS-FIX2 MAJOR-3).
			// Any failed proof buckets below and falls back to the guest
			// dispatch unchanged. No gate is loosened by this rework.
			bool vis_replaced = false;
			struct VisShadowPlan {
				bool                        active = false;
				uint32_t                    count    = 0;
				uint32_t                    live     = 0;
				uint64_t                    s_guest  = 0;
				uint64_t                    srt_guest = 0;
				uint64_t                    arena_span = 0;
				uint64_t                    header_off = 0;
				// GATE-FIX B1: pre-guest snapshots + diversity inputs
				// for the deferred compare (ticket word at C =
				// *(q56&mask48), guest A+148 word, terminator slot).
				int64_t                     terminator_slot = -1;
				uint64_t                    c_guest         = 0;
				uint32_t                    pre_ticket      = 0;
				bool                        pre_ticket_ok   = false;
				uint32_t                    pre_a148        = 0;
				bool                        pre_a148_ok     = false;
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
			// GATE-FIX B1/M2: countword evidence (guest A+148 vs native
			// header count), ticket-delta observations, and the
			// diversity seen-mask (bit0 live==0, bit1 live==count,
			// bit2 count>64, bit3 terminator==0). Mismatched-before-
			// compared increments, ok compares only, acquire gate loads.
			static std::atomic<uint64_t>        vis_countword_compared {0};
			static std::atomic<uint64_t>        vis_countword_mismatched {0};
			static std::atomic<uint64_t>        vis_ticket_delta_seen {0};
			// GATE-FIX2 MAJOR-2: ticket compares actually performed (ok
			// compare with BOTH pre_ticket_ok && post_ticket_ok);
			// ticket_delta_seen increments BEFORE this counter. The
			// >=64 gate term on it forces systematic snapshot success
			// instead of vacuous "no delta seen". q56 is a byte offset
			// (VIS-FIX3, §10.2): ident screens OFFSET sanity on
			// *(A+56)/*(A+72) and the ticket snapshot reads A+off56
			// (4B, GuestRange+IsFullyMapped) -- absolute-pointer
			// plausibility of q56 is no longer used on the primary
			// path (scored control only, log-only). Gate logic below
			// is unchanged -- see deferred compare / gate below.
			static std::atomic<uint64_t>        vis_ticket_compared {0}; // GATE-FIX2 MAJOR-2
			static std::atomic<uint64_t>        vis_ticket_pre_failed {0}; // VIS-REWORK (GATE-FIX2-REVIEW MINOR-1): pre-guest ticket snapshot failures
			static std::atomic<uint64_t>        vis_ticket_post_failed {0}; // VIS-REWORK: post-guest ticket snapshot attempt failures (pre-failed attempts not double-counted)
			static std::atomic<uint64_t>        vis_diversity_seen_mask {0};
			static std::atomic<uint64_t>        vis_ticket_delta_logged {0};
			static std::atomic<uint64_t>        vis_evidence_gate_logged {0};
			static std::atomic<uint64_t>        vis_compare_failed_logged {0};
			static std::atomic<uint64_t>        vis_replaced_ops {0};
			static std::atomic<uint64_t>        vis_ident_logged {0};
			static std::atomic<uint64_t>        vis_srt_candidates_logged {0}; // VIS-REWORK (H2): throttled total srt-candidate log lines
			static NativeBackend::VisibilityPipeline vis_pipeline {};
			static NativeBackend::VulkanDispatch     vis_dispatch {};
			static vk::DescriptorPool                vis_pool = nullptr;
			static bool                                vis_tried = false;
			static bool                                vis_failed = false;
			static Buffer*                             vis_arena = nullptr;
			// TOKEN-FIX7: the stale fb3c builder-RA constant (0x9357eb9,
			// run-6768-era attribution) is retired -- evidence run 6793:
			// fb3c caller_return=0x2c705ca. Replacement now requires only a
			// nonzero caller_return (see the RA gate below); shadow needs
			// none. No remaining use of the constant (gate + its log line
			// removed), so the local definition is deleted.
			constexpr uint64_t                                  kVisEvidenceMin = 64;
			constexpr uint64_t                                  kVisDiversityAll = 0xfull; // GATE-FIX B1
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
					     "replaced=%llu fallbacks=%llu tick=%llu "
					     "cw_compared=%llu cw_mismatched=%llu ticket_delta_seen=%llu diversity_mask=0x%llx "
					     "ticket_compared=%llu ticket_pre_failed=%llu ticket_post_failed=%llu\n", // VIS-REWORK: appended-only fields
					     static_cast<unsigned long long>(vis_index + 1),
					     static_cast<unsigned long long>(vis_shadow_compared.load(std::memory_order_relaxed)),
					     static_cast<unsigned long long>(vis_shadow_mismatched.load(std::memory_order_relaxed)),
					     static_cast<unsigned long long>(vis_replaced_ops.load(std::memory_order_relaxed)),
					     static_cast<unsigned long long>(fallback_total),
					     static_cast<unsigned long long>(vis_scheduler.CurrentTick()),
					     // GATE-FIX B1: appended fields only (above unchanged).
					     static_cast<unsigned long long>(
					         vis_countword_compared.load(std::memory_order_relaxed)),
					     static_cast<unsigned long long>(
					         vis_countword_mismatched.load(std::memory_order_relaxed)),
					     static_cast<unsigned long long>(
					         vis_ticket_delta_seen.load(std::memory_order_relaxed)),
					     static_cast<unsigned long long>(
					         vis_diversity_seen_mask.load(std::memory_order_relaxed)),
					     // VIS-REWORK: appended args for the appended fields above.
					     static_cast<unsigned long long>(
					         vis_ticket_compared.load(std::memory_order_relaxed)),
					     static_cast<unsigned long long>(
					         vis_ticket_pre_failed.load(std::memory_order_relaxed)),
					     static_cast<unsigned long long>(
					         vis_ticket_post_failed.load(std::memory_order_relaxed)));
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
							uint32_t    source_index  = 0; // VIS-FIX3: buffer_sources idx (ident logging)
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
									seg.source_index = i; // VIS-FIX3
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
						// TOKEN-FIX7: RA gate ungated to nonzero (replacement only;
						// shadow needs none). caller_return != 0 (origins captured)
						// suffices -- the stale kVisBuilderRa == 0x9357eb9 conjunct
						// is retired (evidence run 6793: fb3c caller_return=
						// 0x2c705ca). All other VIS gates below (evidence incl.
						// ticket_compared, diversity, dep-block-first) unchanged.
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
							// TOKEN-FIX7: stale-RA mismatch arm removed -- nonzero
							// caller_return (checked above) now passes this gate;
							// VisRaMismatch bucket retained and stays 0.
							// GATE-FIX B1/M2: extended evidence gate.
							// Acquire loads, mismatched first per pair.
							// Requires shadow + countword evidence >=64
							// with zero mismatches, zero observed ticket
							// deltas, and all diversity buckets seen.
							// This gate precedes (and therefore guards)
							// the count_offset_bytes=148 assignment in
							// the replacement arm below.
							// GATE-FIX2 MAJOR-1: double-check per pair --
							// mismatched re-loaded after compared and must
							// still be 0 (ticket pair: ticket_delta_seen
							// re-checked after vis_ticket_compared load).
							// GATE-FIX2 MAJOR-2: ticket pair also requires
							// vis_ticket_compared >= 64 (both-ok ticket
							// compares actually performed), so "no delta"
							// cannot pass vacuously on failed snapshots.
							// Residual race (honest): a deferred compare
							// whose mismatched/delta increment lands AFTER
							// its pair's final re-load (for shadow/cw, also
							// during the later pairs' loads) is not seen by
							// this decision; the window is narrowed to
							// that post-final-load interval, not eliminated.
							const uint64_t ev_mismatched_first = // GATE-FIX2 MAJOR-1
							    vis_shadow_mismatched.load(std::memory_order_acquire);
							const uint64_t ev_compared =
							    vis_shadow_compared.load(std::memory_order_acquire);
							const uint64_t ev_mismatched = // GATE-FIX2 MAJOR-1: re-load
							    vis_shadow_mismatched.load(std::memory_order_acquire);
							const uint64_t ev_cw_mismatched_first = // GATE-FIX2 MAJOR-1
							    vis_countword_mismatched.load(std::memory_order_acquire);
							const uint64_t ev_cw_compared =
							    vis_countword_compared.load(std::memory_order_acquire);
							const uint64_t ev_cw_mismatched = // GATE-FIX2 MAJOR-1: re-load
							    vis_countword_mismatched.load(std::memory_order_acquire);
							const uint64_t ev_ticket_seen_first = // GATE-FIX2 MAJOR-1
							    vis_ticket_delta_seen.load(std::memory_order_acquire);
							const uint64_t ev_ticket_compared = // GATE-FIX2 MAJOR-2
							    vis_ticket_compared.load(std::memory_order_acquire);
							const uint64_t ev_ticket_seen = // GATE-FIX2 MAJOR-1: re-check
							    vis_ticket_delta_seen.load(std::memory_order_acquire);
							const uint64_t ev_diversity =
							    vis_diversity_seen_mask.load(std::memory_order_acquire);
							if (ev_compared < kVisEvidenceMin || ev_mismatched_first != 0 || // GATE-FIX2
							    ev_mismatched != 0 ||                                          // GATE-FIX2
							    ev_cw_compared < kVisEvidenceMin || ev_cw_mismatched_first != 0 || // GATE-FIX2
							    ev_cw_mismatched != 0 ||                                       // GATE-FIX2
							    ev_ticket_compared < kVisEvidenceMin || // GATE-FIX2 MAJOR-2
							    ev_ticket_seen_first != 0 || ev_ticket_seen != 0 || // GATE-FIX2
							    ev_diversity != kVisDiversityAll) {
								vis_note_fallback(VisShadowEvidence, "shadow-evidence-gate");
								const uint64_t n_logged = vis_evidence_gate_logged.fetch_add(
								    1, std::memory_order_relaxed) + 1;
								if (n_logged <= 8 || n_logged % 64 == 0) {
									LOGF("[visibility-replace] evidence-gate compared=%llu mismatched=%llu "
									     "cw_compared=%llu cw_mismatched=%llu ticket_delta_seen=%llu "
									     "diversity_mask=0x%llx tick=%llu n=%llu "
									     "ticket_compared=%llu\n", // GATE-FIX2 MAJOR-2: appended field
									     static_cast<unsigned long long>(ev_compared),
									     static_cast<unsigned long long>(ev_mismatched),
									     static_cast<unsigned long long>(ev_cw_compared),
									     static_cast<unsigned long long>(ev_cw_mismatched),
									     static_cast<unsigned long long>(ev_ticket_seen),
									     static_cast<unsigned long long>(ev_diversity),
									     static_cast<unsigned long long>(
									         vis_scheduler.CurrentTick()),
									     static_cast<unsigned long long>(n_logged),
									     static_cast<unsigned long long>(ev_ticket_compared)); // GATE-FIX2
								}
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
						// VIS-FIX3 SRT A identification (§10.4): primary ONLY the guest
						// s4:s5 Base48 pair (masked-48 and raw forms, resources first
						// then cs sgprs; first passing candidate wins). Acceptance is
						// OFFSET sanity on *(A+56)/*(A+72) + *(A+88) range (below);
						// the scored buffer_sources scan is log-only control, never A.
						uint64_t       srt_guest = 0;
						VisSeg         srt_seg {};
						VisSeg         srt_off56_seg {}; // VIS-IDENT2: resolved segment of A+off56 (accepted candidate only)
						VisSeg         srt_off72_seg {}; // VIS-IDENT2: resolved segment of A+off72 (accepted candidate only)
						bool           srt_vblh = false; // VIS-IDENT4: accepted candidate was a VBLH segment directory (SRT base)
						const uint64_t kMask48 = UINT64_C(0x0000ffffffffffff);
						const uint64_t kVisSrtTailSpan = 176; // VIS-FIX3 (§10.4: merged tail A+152..175 => offsets >=176)
						const uint64_t kVisCount88Max  = 65536; // VIS-FIX3 (§10.4: *(A+88) NumRecords in [1,65536])
						// VIS-IDENT4 (VIS-MAGIC-ARBITRATE, high confidence, SASS/IR-proven):
						// the PS5_VBLH segment directory IS the SRT base. Header =
						// slots 0-3 at the 64 B descriptor stride = 0x100 bytes; the
						// guest tail output region starts at index 4 (byte 0x100) and
						// per-lane staging indices v13 are bounded by *(A+88). Header
						// words (M1-DIAG dumps): +0 'PS5_', +4 0x4c485642 (shared with
						// the ray-tracing PS5 headers), +8 0x3cd39e36 = VBLH id, +12 0.
						const uint64_t kVisVblhSlotBytes   = 64;    // VIS-IDENT4: descriptor s48 stride (guest 0x400000)
						const uint64_t kVisVblhHeaderBytes = 4 * kVisVblhSlotBytes; // VIS-IDENT4: header slots 0-3 = 0x100
						const uint32_t kVisVblhMagic0      = 0x5f525350u; // VIS-IDENT4: 'PS5_'
						const uint32_t kVisVblhId         = 0x3cd39e36u; // VIS-IDENT4: id at +8 (dword2)
						// VIS-IDENT2: guest offsets index the SAME allocation A, past the
						// host-declared SRT descriptor extent. Cap 64MiB >> max legit span
						// (65536*64=4MiB) + ticket/index regions; with the containing-source
						// bound on A (seg.ok => A <= src.address+src.size, sizes <2^48
						// aperture) A+off cannot wrap uint64 for off<=cap.
						// VIS-IDENT3 (corrects VIS-IDENT2 rationale): run 6798's candidate
						// (A=0x107dd4f200, span64==seg_remain==147712, off56/off72 22756/
						// 32756 B past seg_remain) was NOT a real SRT -- EVIDENCE-6798 §6f:
						// it is a 'PS5_' shader-segment descriptor and both targets are the
						// exact starts of OTHER buffer_sources (different VkBuffers at
						// host_offset 0), so HEAD's reject was correct for that candidate.
						// Resolution past own segment is therefore continuity-gated below
						// (same VkBuffer AND host_offset == seg.host_offset+off), and the
						// 'PS5_' magic is rejected outright; inside-segment behavior and the
						// 64MiB cap are unchanged.
						// VIS-IDENT4 SUPERSEDES the last two points for the VBLH header
						// class ONLY: the PS5_VBLH segment directory is the SRT base, so it
						// is accepted on header+relation evidence with any-segment
						// resolution (read safety), not same-VkBuffer continuity. A 'PS5_'
						// object with any other id keeps the VIS-IDENT3 reject.
						const uint64_t kVisOffMax = uint64_t {64} << 20u; // VIS-IDENT2/VIS-IDENT3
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
							// VIS-FIX3: log EVERY s4:s5 candidate (accepted or rejected, throttled
							// to the shared first-16 srt-candidate budget) with reject reason.
							const auto vis_log_srt_candidate =
							    [&](uint32_t idx, uint64_t addr, bool accepted, bool pass, const char* reject,
							        uint64_t seg_remain, uint32_t src_idx, uint64_t off56, uint64_t off72,
							        uint64_t count88, uint64_t span64, uint64_t q96, uint32_t w116,
							        uint32_t w128, uint32_t off56_seg_idx, uint64_t off56_seg_remain, // VIS-IDENT2
							        uint32_t off72_seg_idx, uint64_t off72_seg_remain,               // VIS-IDENT2
							        const char* klass) {                                             // VIS-IDENT4
								if (vis_srt_candidates_logged.fetch_add(1, std::memory_order_relaxed) >= 16) return;
								// VIS-IDENT2: span64-relative deltas (off-span), clamped for garbage offs.
								const int64_t d56_span = off56 >= span64
								    ? static_cast<int64_t>(std::min<uint64_t>(off56 - span64, UINT64_C(0x7fffffffffffffff)))
								    : -static_cast<int64_t>(std::min<uint64_t>(span64 - off56, UINT64_C(0x7fffffffffffffff)));
								const int64_t d72_span = off72 >= span64
								    ? static_cast<int64_t>(std::min<uint64_t>(off72 - span64, UINT64_C(0x7fffffffffffffff)))
								    : -static_cast<int64_t>(std::min<uint64_t>(span64 - off72, UINT64_C(0x7fffffffffffffff)));
								// VIS-IDENT4: ticket-table span relation off72-off56 == count88*4 (logged,
								// not gated -- the VIS-IDENT4 acceptance set is the header/relations set).
								const int64_t  d_ticket     = off72 >= off56
								    ? static_cast<int64_t>(std::min<uint64_t>(off72 - off56, UINT64_C(0x7fffffffffffffff)))
								    : -static_cast<int64_t>(std::min<uint64_t>(off56 - off72, UINT64_C(0x7fffffffffffffff)));
								const uint64_t d_ticket_exp = count88 <= (UINT64_MAX / 4) ? count88 * 4 : UINT64_MAX;
								LOGF("[visibility] srt-candidate src=s4s5 idx=%u addr=0x%016" PRIx64
								     " accepted=%d pass=%d reject=%s seg_remain=%llu src_idx=%u"
								     " off56=0x%016" PRIx64 " off72=0x%016" PRIx64 " count88=0x%016" PRIx64
								     " span64=%llu q56=0x%016" PRIx64 "/0x%016" PRIx64 " q72=0x%016" PRIx64
								     "/0x%016" PRIx64 " q88=0x%016" PRIx64 "/0x%016" PRIx64 " q96=0x%016" PRIx64
								     "/0x%016" PRIx64 " w116=0x%08" PRIx32 " w128=0x%08" PRIx32 " tick=%llu"
								     " off56_seg=%u/%llu off72_seg=%u/%llu d56_span=%lld d72_span=%lld"
								     " class=%s d_ticket=%lld d_ticket_exp=%llu\n", // VIS-IDENT2 appended + VIS-IDENT4
								     idx, addr, accepted ? 1 : 0, pass ? 1 : 0, reject,
								     static_cast<unsigned long long>(seg_remain), src_idx, off56, off72, count88,
								     static_cast<unsigned long long>(span64), off56, off56 & kMask48, off72,
								     off72 & kMask48, count88, count88 & kMask48, q96, q96 & kMask48, w116, w128,
								     static_cast<unsigned long long>(vis_scheduler.CurrentTick()),
								     off56_seg_idx, static_cast<unsigned long long>(off56_seg_remain), // VIS-IDENT2
								     off72_seg_idx, static_cast<unsigned long long>(off72_seg_remain), // VIS-IDENT2
								     static_cast<long long>(d56_span), static_cast<long long>(d72_span), // VIS-IDENT2
								     klass, static_cast<long long>(d_ticket),                           // VIS-IDENT4
								     static_cast<unsigned long long>(d_ticket_exp));                   // VIS-IDENT4
							};
							for (uint32_t i = 0; i < candidate_count; ++i) { // VIS-FIX3: first passing candidate wins; all distinct forms examined/logged
								bool duplicate = false; // VIS-REWORK retained
								for (uint32_t j = 0; j < i; ++j) {
									if (candidates[j] == candidates[i]) duplicate = true;
								}
								if (duplicate) { // VIS-FIX3: logged (was silent continue); no read needed
									vis_log_srt_candidate(i, candidates[i], false, false, "duplicate", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, "unknown"); // VIS-IDENT2: +4 zero args (+VIS-IDENT4 class)
									continue;
								}
								const VisSeg seg = vis_find_segment(candidates[i], 4); // VIS-FIX3: any-segment probe (acceptance needs >=176 remaining below)
								if (srt_guest != 0 &&
								    vis_srt_candidates_logged.load(std::memory_order_relaxed) >= 16) {
									break; // VIS-FIX2 MINOR-2 retained: logging-only reads over budget skipped
								}
								if (!seg.ok) {
									vis_log_srt_candidate(i, candidates[i], false, false, "no-segment", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, "unknown"); // VIS-IDENT2: +4 zero args (+VIS-IDENT4 class)
									continue;
								}
								// VIS-FIX3: acceptance-required head read (unconditional while no
								// candidate accepted yet, MINOR-2 retained); a candidate not yet
								// resident/readable rejects fail-closed here, never garbage.
								const uint64_t head_bytes = std::min<uint64_t>(seg.remaining, 136);
								(void)vis_cache.DownloadMemorySync(candidates[i], head_bytes);
								std::vector<uint8_t> head(static_cast<size_t>(head_bytes));
								if (!LibKernel::Memory::TryReadBacking(candidates[i], head.data(), static_cast<size_t>(head_bytes))) {
									vis_log_srt_candidate(i, candidates[i], false, false, "unreadable", seg.remaining, seg.source_index, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, "unknown"); // VIS-IDENT2: +4 zero args (+VIS-IDENT4 class)
									continue;
								}
								// VIS-IDENT4 (VIS-MAGIC-ARBITRATE): classify the PS5 header
								// BEFORE the reject chain. A VBLH segment directory (the
								// SRT base) is dword0='PS5_' and dword2=id 0x3cd39e36
								// (dword1 0x4c485642 is shared with the ray-tracing PS5
								// headers, so the id at +8 -- not dword1 -- is the class
								// discriminator; M1-DIAG: 5f525350 4c485642 3cd39e36
								// 00000000). VIS-IDENT3's blanket 'PS5_' reject was wrong
								// for this class: it rejected the real SRT. 'PS5_' with any
								// OTHER id stays a foreign PS5 object (e.g. RT BLAS/header)
								// and keeps the VIS-IDENT3 shader-magic reject below.
								// Resolutions are computed before the chain so off*_seg/
								// d*_span log for every class (host-side scan only).
								uint32_t       head_dword0 = 0; // VIS-IDENT4
								uint32_t       head_dword1 = 0; // VIS-IDENT4 (logged only)
								uint32_t       head_dword2 = 0; // VIS-IDENT4: id word
								if (head.size() >= 4) std::memcpy(&head_dword0, head.data(), sizeof(head_dword0));
								if (head.size() >= 8) std::memcpy(&head_dword1, head.data() + 4, sizeof(head_dword1));
								if (head.size() >= 12) std::memcpy(&head_dword2, head.data() + 8, sizeof(head_dword2));
								const bool ps5_magic   = head_dword0 == kVisVblhMagic0;         // VIS-IDENT4: 'PS5_'
								const bool vblh_header = ps5_magic && head_dword2 == kVisVblhId; // VIS-IDENT4: VBLH class
								(void)head_dword1; // VIS-IDENT4: diagnostics only (constant across PS5 header classes)
								const uint64_t off56 = vis_get_qword(head, 56); // VIS-FIX3: BYTE OFFSET (§10.2 s8=A+off56)
								const uint64_t off72 = vis_get_qword(head, 72); // VIS-FIX3: BYTE OFFSET (§10.2 s12=A+off72)
								const uint64_t count88 = vis_get_qword(head, 88); // VIS-FIX3: s48 NumRecords (§10.2)
								const uint64_t cq96 = vis_get_qword(head, 96);
								uint32_t cw116 = 0, cw128 = 0; // VIS-FIX3: w116 echoed (unread before)
								if (head.size() >= 120) std::memcpy(&cw116, head.data() + 116, sizeof(cw116));
								if (head.size() >= 132) std::memcpy(&cw128, head.data() + 128, sizeof(cw128));
								const uint64_t span64 = (count88 >= 1 && count88 <= kVisCount88Max) ? count88 * 64 : 0; // VIS-FIX3 stride-model span (log cross-check only)
								// VIS-IDENT2: resolve A+off56/A+off72 against ANY buffer_source
								// (host-side only; first-containing source, need=8) BEFORE the
								// reject chain so both resolutions log even when the other fails.
								// Only attempted for aligned, >=tail-span, <=cap offsets (see
								// kVisOffMax: no uint64 wrap of A+off given seg.ok bounds A).
								// VIS-IDENT3: any-source resolution is now LOGGING + unresolved
								// detection only; ACCEPTANCE past own segment additionally needs
								// the continuity predicate in the chain (same allocation).
								VisSeg off56_seg {}; // VIS-IDENT2
								VisSeg off72_seg {}; // VIS-IDENT2
								if ((off56 & 3u) == 0 && off56 >= kVisSrtTailSpan && off56 <= kVisOffMax) {
									off56_seg = vis_find_segment(candidates[i] + off56, 8); // VIS-IDENT2
								}
								if ((off72 & 3u) == 0 && off72 >= kVisSrtTailSpan && off72 <= kVisOffMax) {
									off72_seg = vis_find_segment(candidates[i] + off72, 8); // VIS-IDENT2
								}
								const char* reject = nullptr;
								const char* klass  = vblh_header ? "vblh" : (ps5_magic ? "ps5-other" : "generic"); // VIS-IDENT4
								if (vblh_header) { // VIS-IDENT4: header class + SRT relations (VIS-MAGIC-ARBITRATE)
									// Accepted on header evidence: the VBLH directory IS the SRT
									// base. Relations (SASS/IR-proven, cross-checked in run logs:
									// count88*64 == seg.remaining, off72-off56 == count88*4,
									// w116 == count88). Offsets resolve to SOME segment (read
									// safety) -- NOT the same VkBuffer as A: the header and the
									// 64B slot array are separate descriptors over one guest
									// allocation (M1-DIAG buf[0] stride 256 / buf[1] stride 64),
									// so a same-VkBuffer continuity requirement is wrong here.
									if (seg.remaining < kVisVblhHeaderBytes) {
										reject = "vblh-header-too-small"; // slots 0-3 must be mapped
									} else if (count88 == 0) {
										reject = "guest-size-zero";
									} else if (count88 > kVisCount88Max) {
										reject = "guest-size-implausible";
									} else if (count88 * kVisVblhSlotBytes > seg.remaining) { // exact == observed; <= keeps subrange SRTs
										reject = "vblh-span-exceeds-segment";
									} else if (cw116 != count88) { // ticket NumRecords (s10) == s48 NumRecords
										reject = "vblh-w116-mismatch";
									} else if (off56 >= off72) { // d4 packed ticket table precedes d1 index list
										reject = "vblh-offset-order";
									} else if ((off56 & 3u) != 0 || off56 < kVisSrtTailSpan || off56 > kVisOffMax) {
										reject = "offset56-implausible";
									} else if (!off56_seg.ok) {
										reject = "offset56-unresolved"; // read-safety: A+off56 mapped
									} else if ((off72 & 3u) != 0 || off72 < kVisSrtTailSpan || off72 > kVisOffMax) {
										reject = "offset72-implausible";
									} else if (!off72_seg.ok) {
										reject = "offset72-unresolved"; // read-safety: A+off72 mapped
									}
								} else if (ps5_magic) { // VIS-IDENT3 retained for NON-VBLH PS5 objects (unproven identity)
									reject = "shader-magic";
								} else if (seg.remaining < kVisSrtTailSpan) {
									reject = "too-small";
								} else if (count88 == 0) {
									reject = "guest-size-zero"; // VIS-FIX3: *(A+88)==0 fails closed
								} else if (count88 > kVisCount88Max) {
									reject = "guest-size-implausible";
								} else if ((off56 & 3u) != 0 || off56 < kVisSrtTailSpan || off56 > kVisOffMax) {
									reject = "offset56-implausible"; // VIS-IDENT2: 4-aligned, >=176, <=64MiB cap (was: <=seg.remaining-4)
								} else if (!off56_seg.ok) {
									reject = "offset56-unresolved"; // VIS-IDENT2: A+off56 in no buffer_source (fail-closed)
								} else if (off56 + 4 > seg.remaining && // VIS-IDENT3: off56 > seg.remaining-4 (beyond own segment;
								           !(off56_seg.buffer == seg.buffer && // VIS-IDENT3: +4 form avoids underflow; reaching here
								             off56_seg.host_offset == seg.host_offset + off56)) { // host_offset is within a real VkBuffer and off<=cap, so the sum cannot wrap)
									reject = "offset56-foreign"; // VIS-IDENT3: resolved, but a DIFFERENT allocation (6798 pattern)
								} else if ((off72 & 3u) != 0 || off72 < kVisSrtTailSpan || off72 > kVisOffMax) {
									reject = "offset72-implausible"; // VIS-IDENT2: 4-aligned, >=176, <=64MiB cap (was: <=seg.remaining-4)
								} else if (!off72_seg.ok) {
									reject = "offset72-unresolved"; // VIS-IDENT2: A+off72 in no buffer_source (fail-closed)
								} else if (off72 + 4 > seg.remaining && // VIS-IDENT3: symmetric to off56 above
								           !(off72_seg.buffer == seg.buffer &&
								             off72_seg.host_offset == seg.host_offset + off72)) {
									reject = "offset72-foreign"; // VIS-IDENT3: resolved, but a DIFFERENT allocation
								}
								// VIS-IDENT3 (corrects VIS-IDENT2): seg.remaining is this host
								// descriptor's DECLARED extent (FindBuffers {Base48, GetSize()}),
								// not necessarily the guest allocation bound, so a genuine SRT's
								// ticket/index regions (§10.2: s8=A+*(A+56), s12=A+*(A+72)) may sit
								// past it -- BUT only within the SAME host allocation: continuity
								// requires resolved.buffer==seg.buffer AND resolved.host_offset==
								// seg.host_offset+off (VisSeg fields from vis_find_segment:
								// buffers[i].offset + guest-src.address). Inside-segment offsets
								// (off <= seg.remaining-4) keep VIS-IDENT2 behavior unchanged
								// (resolution must succeed; first-containing may return an
								// overlapping foreign source -- dumps stay bounded by the resolved
								// segment, fail-closed reads). Run 6798's candidate fails BOTH new
								// gates: 'PS5_' magic (shader-magic, first) and, absent magic,
								// targets at other sources' starts/host_offset 0 (offset*-foreign);
								// HEAD's reject of it was correct (EVIDENCE-6798 §6f). >=176
								// retained (header+tail occupy A+0..175, §10.4); span64 stays a
								// logged cross-check only (d*_span appended), NOT a hard gate --
								// byte-step scaling model unproven (§10.2 caveat).
								// VIS-IDENT4: for the VBLH class the foreign-continuity terms above
								// are intentionally absent (resolution to any mapped segment is the
								// read-safety bound); they remain in force for every non-VBLH
								// candidate, whose identity is still unproven.
								const bool accepted_here = (reject == nullptr && srt_guest == 0); // VIS-FIX3 first-wins retained
								if (accepted_here) {
									srt_guest = candidates[i];
									srt_seg = seg;
									srt_off56_seg = off56_seg; // VIS-IDENT2: persist for dumps/snap_c
									srt_off72_seg = off72_seg; // VIS-IDENT2: persist for dumps
									srt_vblh = vblh_header;    // VIS-IDENT4: probe base/count semantics below
								}
								vis_log_srt_candidate(i, candidates[i], accepted_here, reject == nullptr,
								                       reject != nullptr ? reject : (accepted_here ? "none" : "not-first"),
								                       seg.remaining, seg.source_index, off56, off72, count88, span64, cq96, cw116, cw128,
								                       off56_seg.ok ? off56_seg.source_index : 0, // VIS-IDENT2
								                       off56_seg.ok ? off56_seg.remaining : 0,    // VIS-IDENT2
								                       off72_seg.ok ? off72_seg.source_index : 0, // VIS-IDENT2
								                       off72_seg.ok ? off72_seg.remaining : 0,    // VIS-IDENT2
								                       klass);                                   // VIS-IDENT4
							} // VIS-FIX3 end s4:s5 candidate loop
							// VIS-FIX3: scored buffer_sources scan DEMOTED to log-only side-by-side
							// control (§10.4.2): computes exactly the old winner (+2 q72 plausible-
							// pointer, +1 q56, threshold >=2) and logs would_pick, but NEVER assigns
							// srt_guest/srt_seg -- primary ident is the s4:s5 pair ONLY. Runs only
							// while the shared 16-line log budget remains (head reads now logging-only).
							if (vis_srt_candidates_logged.load(std::memory_order_relaxed) < 16) {
								int32_t best_index = -1;
								int     best_score = 0;
								struct VisScoredPlausible { // VIS-REWORK retained + VIS-FIX3 score echo
									uint32_t index = 0;
									uint64_t address = 0, q56 = 0, q72 = 0, q88 = 0, q96 = 0;
									uint32_t w128 = 0;
									int      score = 0; // VIS-FIX3
									bool     q56_plausible = false; // VIS-FIX3
								};
								std::vector<VisScoredPlausible> scored_plausible;
								for (uint32_t i = 0; i < descriptor_stage->buffer_sources.size(); ++i) {
									const auto& src = descriptor_stage->buffer_sources[i];
									if (src.size < 136 || src.address == 0) continue;
									const uint64_t bytes = std::min<uint64_t>(src.size, 256);
									(void)vis_cache.DownloadMemorySync(src.address, bytes);
									std::vector<uint8_t> head(static_cast<size_t>(bytes));
									if (!LibKernel::Memory::TryReadBacking(src.address, head.data(), static_cast<size_t>(bytes))) {
										continue;
									}
									const uint64_t scored_q72 = vis_get_qword(head, 72);
									const uint64_t scored_q56 = vis_get_qword(head, 56); // VIS-FIX3 (was inline in score term)
									const bool scored_q72_plausible = vis_plausible_ptr(scored_q72 & kMask48);
									const bool scored_q56_plausible = vis_plausible_ptr(scored_q56 & kMask48); // VIS-FIX3
									int score = 0;
									if (scored_q72_plausible) score += 2; // VIS-REWORK score values unchanged
									if (scored_q56_plausible) score += 1;
									if (scored_q72_plausible) {
										VisScoredPlausible entry {};
										entry.index = i;
										entry.address = src.address;
										entry.q56 = scored_q56;
										entry.q72 = scored_q72;
										entry.q88 = vis_get_qword(head, 88);
										entry.q96 = vis_get_qword(head, 96);
										if (head.size() >= 132) std::memcpy(&entry.w128, head.data() + 128, sizeof(entry.w128));
										entry.score = score; // VIS-FIX3
										entry.q56_plausible = scored_q56_plausible; // VIS-FIX3
										scored_plausible.push_back(entry);
									}
									if (score > best_score) {
										best_score = score;
										best_index = static_cast<int32_t>(i);
									}
								}
								for (const auto& entry : scored_plausible) { // VIS-FIX3: log-only; never feeds ident/plan
									if (vis_srt_candidates_logged.fetch_add(1, std::memory_order_relaxed) >= 16) continue;
									LOGF("[visibility] srt-candidate src=scored idx=%u addr=0x%016" PRIx64
									     " would_pick=%d score=%d q56_plaus=%d accepted=0 q56=0x%016" PRIx64
									     "/0x%016" PRIx64 " q72=0x%016" PRIx64 "/0x%016" PRIx64 " q88=0x%016" PRIx64
									     "/0x%016" PRIx64 " q96=0x%016" PRIx64 "/0x%016" PRIx64 " w128=0x%08" PRIx32
									     " tick=%llu\n",
									     entry.index, entry.address,
									     (static_cast<int32_t>(entry.index) == best_index && best_score >= 2) ? 1 : 0, entry.score,
									     entry.q56_plausible ? 1 : 0, entry.q56, entry.q56 & kMask48, entry.q72,
									     entry.q72 & kMask48, entry.q88, entry.q88 & kMask48, entry.q96, entry.q96 & kMask48,
									     entry.w128, static_cast<unsigned long long>(vis_scheduler.CurrentTick()));
								}
							} // VIS-FIX3 end scored log-only control
						} // VIS-FIX3 end SRT candidate block (primary s4:s5 only; scored never assigns)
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
						const uint64_t q72_masked = q72_raw & kMask48; // VIS-FIX3: ident-log echo only (was diag deref base)
						const uint64_t vis_off56 = q56_raw; // VIS-FIX3: BYTE OFFSET, ticket addr = A+off56 (§10.2)
						const uint64_t vis_off72 = q72_raw; // VIS-FIX3: BYTE OFFSET, index addr = A+off72 (§10.2)
						const uint64_t vis_count88 = q88_raw; // VIS-FIX3: s48 NumRecords (§10.2)
						const uint64_t vis_span64 = vis_count88 <= kVisCount88Max ? vis_count88 * 64 : 0; // VIS-FIX3 stride-model span (cross-check log only)
						{
							uint32_t w128 = 0;
							if (srt_bytes >= 132) std::memcpy(&w128, srt_head.data() + 128, sizeof(w128));
							// VIS-IDENT4: class + SRT relation fields on the ident line.
							uint32_t w116 = 0;
							if (srt_bytes >= 120) std::memcpy(&w116, srt_head.data() + 116, sizeof(w116));
							const int64_t ident_d_ticket = static_cast<int64_t>(vis_off72) - static_cast<int64_t>(vis_off56); // VIS-IDENT4
							const uint64_t ident_d_ticket_exp = vis_count88 <= (UINT64_MAX / 4) ? vis_count88 * 4 : UINT64_MAX; // VIS-IDENT4
							const uint64_t ident_idx_end = vis_off72 + w128; // VIS-IDENT4: q2 relation LHS (q2 source offset not defined in available evidence)
							const int      ident_span_exact = vis_span64 != 0 && vis_span64 == srt_seg.remaining ? 1 : 0; // VIS-IDENT4: count88*64 == seg.remaining
							if (vis_ident_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
								LOGF("[visibility] ident srt=0x%016" PRIx64 " remain=%llu q56=0x%016" PRIx64
								     "/0x%016" PRIx64 " q72=0x%016" PRIx64 "/0x%016" PRIx64
								     " q88=0x%016" PRIx64 "/0x%016" PRIx64 " q96=0x%016" PRIx64
								     "/0x%016" PRIx64 " w128=0x%08" PRIx32 " alt_d88zero=%d tick=%llu off56=%llu off72=%llu count88=%llu span64=%llu off56_in_span64=%d off72_in_span64=%d"
								     " off56_seg=%u/%llu off72_seg=%u/%llu d56_span=%lld d72_span=%lld"
								     " class=%s w116=0x%08" PRIx32 " d_ticket=%lld d_ticket_exp=%llu idx_end=%llu span_exact=%d\n", // VIS-IDENT2 appended + VIS-IDENT4
								     srt_guest, static_cast<unsigned long long>(srt_seg.remaining), q56_raw,
								     q56_raw & kMask48, q72_raw, q72_masked, q88_raw, q88_raw & kMask48, q96_raw,
								     q96_raw & kMask48, w128, (q88_raw & kMask48) == 0 ? 1 : 0,
								     static_cast<unsigned long long>(vis_scheduler.CurrentTick()),
								     // VIS-FIX3 appended ident fields (args for appended format tokens above).
								     static_cast<unsigned long long>(vis_off56), static_cast<unsigned long long>(vis_off72),
								     static_cast<unsigned long long>(vis_count88), static_cast<unsigned long long>(vis_span64),
								     (vis_span64 != 0 && vis_off56 < vis_span64) ? 1 : 0, (vis_span64 != 0 && vis_off72 < vis_span64) ? 1 : 0,
								     srt_off56_seg.ok ? srt_off56_seg.source_index : 0, // VIS-IDENT2
								     static_cast<unsigned long long>(srt_off56_seg.ok ? srt_off56_seg.remaining : 0), // VIS-IDENT2
								     srt_off72_seg.ok ? srt_off72_seg.source_index : 0, // VIS-IDENT2
								     static_cast<unsigned long long>(srt_off72_seg.ok ? srt_off72_seg.remaining : 0), // VIS-IDENT2
								     static_cast<long long>(static_cast<int64_t>(vis_off56) - // VIS-IDENT2: off-span (off<=64MiB cap at acceptance, span<=4MiB: fits int64)
								                      static_cast<int64_t>(vis_span64)),
								     static_cast<long long>(static_cast<int64_t>(vis_off72) - // VIS-IDENT2
								                      static_cast<int64_t>(vis_span64)),
								     // VIS-IDENT4 appended args.
								     srt_vblh ? "vblh" : "generic", w116,
								     static_cast<long long>(ident_d_ticket),
								     static_cast<unsigned long long>(ident_d_ticket_exp),
								     static_cast<unsigned long long>(ident_idx_end), ident_span_exact);
							}
						}
						// CONTENT-CHECK1 (O1/O2, LOG-ONLY): after the VBLH accept and the
						// ident line, (O1) classify the immutable header against the E119
						// contract and (O2) sample per-slot proven-write ticks. This block
						// NEVER alters the ident/plan/gate outcome: no return, no accept/
						// reject, no assignment to srt_*/vis_*; it only reads the already
						// downloaded host words and queries the BufferCache proven-tick
						// domain. E119 (findings/E119/REPORT.md): e119 is a pure copy
						// SRC+0x100 -> A+0x100; the header [A,A+0x100) is immutable and no
						// generation word exists, so content-equality is a completeness
						// signal only, never write attribution.
						//
						// Why log-only first (CONTENT §7 promotion criteria): promote to a
						// gate only once (a) >=64 armed release candidates pass on
						// non-wedge runs, (b) every wedge allocation is a non-pass or a
						// documented miss, and (c) a post-dispatch re-dump confirms the
						// sampled slots are the slots actually read. O2 samples uniformly
						// over 4..count-1, NOT the v13-indexed read set, so (c) is not yet
						// established: misattribution (sampled != read) is the known risk
						// and v13-targeted sampling is the future upgrade. Until then the
						// verdict is observational only and never gates.
						if (srt_vblh) { // CONTENT-CHECK1: VBLH class only (header contract is E119's)
							// Append-style counter: same throttle discipline as the ident/
							// probe lines (<=16). The whole block including O2 is throttled,
							// bounding the cost at 16 proven-tick lock queries per logged
							// dispatch (each LatestProvenGpuWriteTick takes the readback
							// mutex once; 64 B per slot).
							static std::atomic<uint64_t> vis_content_logged {0}; // CONTENT-CHECK1
							if (vis_content_logged.fetch_add(1, std::memory_order_relaxed) < 16) { // CONTENT-CHECK1
								// --- O1: immutable-header invariants (E119 contract) ---
								uint32_t h_magic = 0, h_id = 0, h_q2 = 0, h_w116 = 0, h_w128 = 0; // CONTENT-CHECK1
								if (srt_bytes >= 4) std::memcpy(&h_magic, srt_head.data(), sizeof(h_magic)); // +0 'PS5_'
								if (srt_bytes >= 12) std::memcpy(&h_id, srt_head.data() + 8, sizeof(h_id)); // +8 VBLH id
								if (srt_bytes >= 20) std::memcpy(&h_q2, srt_head.data() + 16, sizeof(h_q2)); // +0x10 q2: the ONLY A word e119 reads
								if (srt_bytes >= 120) std::memcpy(&h_w116, srt_head.data() + 116, sizeof(h_w116)); // s10 ticket NumRecords
								if (srt_bytes >= 132) std::memcpy(&h_w128, srt_head.data() + 128, sizeof(h_w128)); // +128 d1 size lo32
								const bool h_magic_ok = h_magic == kVisVblhMagic0; // CONTENT-CHECK1
								const bool h_id_ok    = h_id == kVisVblhId;        // CONTENT-CHECK1
								// e119 derives n = q2-0x100, so q2 >= header size is required.
								const bool h_q2_min = h_q2 >= static_cast<uint32_t>(kVisVblhHeaderBytes); // CONTENT-CHECK1
								// q2 relation LHS: index region end = off72 + w128 (run-6798:
								// 0x2d48c == 0x2c0f4 + 0x1398). Overflow-guarded.
								const uint64_t h_idx_end = vis_off72 <= UINT64_MAX - h_w128
								    ? vis_off72 + h_w128 : UINT64_MAX; // CONTENT-CHECK1
								const bool h_q2_rel = static_cast<uint64_t>(h_q2) == h_idx_end; // CONTENT-CHECK1
								const bool h_count_ok = vis_count88 >= 1 && vis_count88 <= kVisCount88Max; // CONTENT-CHECK1
								const bool h_w116_eq = h_w116 == vis_count88; // ticket NumRecords == slot NumRecords
								const bool h_off_order = vis_off56 < vis_off72; // packed ticket table precedes index list
								// d_ticket/d_ticket_exp recorded (ticket-table span relation).
								const int64_t h_d_ticket = vis_off72 >= vis_off56 // CONTENT-CHECK1
								    ? static_cast<int64_t>(std::min<uint64_t>(vis_off72 - vis_off56, UINT64_C(0x7fffffffffffffff)))
								    : -static_cast<int64_t>(std::min<uint64_t>(vis_off56 - vis_off72, UINT64_C(0x7fffffffffffffff)));
								const uint64_t h_d_ticket_exp = vis_count88 <= (UINT64_MAX / 4) // CONTENT-CHECK1
								    ? vis_count88 * 4 : UINT64_MAX;
								const bool h_ticket_ok = h_d_ticket >= 0 &&
								    static_cast<uint64_t>(h_d_ticket) == h_d_ticket_exp; // CONTENT-CHECK1
								const bool h_span_exact = vis_span64 != 0 && vis_span64 == srt_seg.remaining; // count88*64 == seg
								const bool h_ok = h_magic_ok && h_id_ok && h_q2_min && h_q2_rel && h_count_ok &&
								    h_w116_eq && h_off_order && h_ticket_ok && h_span_exact; // CONTENT-CHECK1
								// --- O2: per-slot proven-tick coverage ---
								// Valid record slots are 4..count88-1 (slots 0-3 are the header).
								// Sample min(16, span) slots, rotating the start by the current
								// tick so successive logged dispatches cover different slots.
								// Query the GPU-only proven domain (include_uploads=false): an
								// upload stamp is not execution evidence for the e119 copy. If
								// e119 ran, its success tail stamps the A range it wrote; if e119
								// was skipped, no stamp appears -- O2 is a completeness signal for
								// "e119 ran for this allocation recently".
								// Bounds: a slot is sampled only if e119 could have written it --
								// slot < count88 (segment-bound header relation) AND (slot+1)*64
								// <= q2 (e119 copies [A+0x100, A+q2) dword-granular; a slot past
								// q2 is legitimately unstamped even when e119 ran, so sampling it
								// would be a false miss). q2/64 == floor(q2/64).
								const uint64_t c_now      = vis_scheduler.CurrentTick(); // CONTENT-CHECK1
								const uint64_t c_window   = Fb3cFreshnessWindowTicks();  // CONTENT-CHECK1
								const uint64_t c_upper    = std::min<uint64_t>(vis_count88, static_cast<uint64_t>(h_q2) / kVisVblhSlotBytes); // CONTENT-CHECK1
								const uint64_t c_slot_span = c_upper > 4 ? c_upper - 4 : 0; // CONTENT-CHECK1
								const uint32_t c_sampled  = static_cast<uint32_t>(std::min<uint64_t>(c_slot_span, 16)); // CONTENT-CHECK1
								uint32_t c_tracked = 0, c_fresh = 0; // CONTENT-CHECK1
								int64_t  c_first_untracked = -1;     // CONTENT-CHECK1
								if (c_sampled != 0) { // CONTENT-CHECK1
									const uint64_t c_rotate = c_now % c_slot_span; // tick rotation
									for (uint32_t k = 0; k < c_sampled; ++k) { // CONTENT-CHECK1: <=16 lock queries
										const uint64_t slot = 4 + ((c_rotate + k) % c_slot_span); // CONTENT-CHECK1
										const uint64_t addr = srt_guest + slot * kVisVblhSlotBytes; // CONTENT-CHECK1
										const uint64_t t = vis_cache.LatestProvenGpuWriteTick(addr, kVisVblhSlotBytes, false); // CONTENT-CHECK1: GPU-only proven domain
										if (t != 0) { // CONTENT-CHECK1
											++c_tracked;
											if (c_now >= t && c_now - t <= c_window) ++c_fresh; // fresh within window (underflow-guarded)
										} else if (c_first_untracked < 0) { // CONTENT-CHECK1
											c_first_untracked = static_cast<int64_t>(slot);
										}
									}
								}
								// --- Combined log-only verdict (precedence, NEVER gates) ---
								// header-bad: an immutable-header invariant failed.
								// slots-missing: header ok but a sampled slot is untracked or stale.
								// slots-fresh: header ok and every sampled slot tracked+fresh.
								// header-ok: header ok, no record slots to sample (count88 <= 4).
								const char* content_verdict = "header-ok"; // CONTENT-CHECK1
								if (!h_ok) {
									content_verdict = "header-bad";
								} else if (c_sampled != 0 && (c_tracked != c_sampled || c_fresh != c_sampled)) {
									content_verdict = "slots-missing";
								} else if (c_sampled != 0) {
									content_verdict = "slots-fresh";
								}
								LOGF("[visibility] content-check srt=0x%016" PRIx64 " header_class=vblh header_ok=%d"
								     " magic_ok=%d id_ok=%d q2=0x%08" PRIx32 " q2_min=%d q2_rel=%d idx_end=%llu"
								     " count88=%llu count_ok=%d w116=0x%08" PRIx32 " w116_eq=%d w128=0x%08" PRIx32
								     " off_order=%d d_ticket=%lld d_ticket_exp=%llu ticket_ok=%d span_exact=%d"
								     " slots_sampled=%u slots_tracked=%u slots_fresh=%u first_untracked_slot=%lld"
								     " window=%llu verdict=%s tick=%llu\n", // CONTENT-CHECK1
								     srt_guest, h_ok ? 1 : 0, h_magic_ok ? 1 : 0, h_id_ok ? 1 : 0, h_q2,
								     h_q2_min ? 1 : 0, h_q2_rel ? 1 : 0, static_cast<unsigned long long>(h_idx_end),
								     static_cast<unsigned long long>(vis_count88), h_count_ok ? 1 : 0, h_w116,
								     h_w116_eq ? 1 : 0, h_w128, h_off_order ? 1 : 0,
								     static_cast<long long>(h_d_ticket),
								     static_cast<unsigned long long>(h_d_ticket_exp), h_ticket_ok ? 1 : 0,
								     h_span_exact ? 1 : 0, c_sampled, c_tracked, c_fresh,
								     static_cast<long long>(c_first_untracked),
								     static_cast<unsigned long long>(c_window), content_verdict,
								     static_cast<unsigned long long>(c_now));
							}
						}
						// VIS-FIX3: q72 diagnostic via RELATIVE addressing -- index region at
						// A+off72 (guest s12 = A+*(A+72), §10.2), NOT absolute q72 pointer value.
						// Best-effort only: <=64B / first 16 words, throttled; failure here
						// never falls back. (Was: absolute-pointer deref of q72_masked.)
						{
							static std::atomic<uint32_t> q72_dump_logged {0};
							if (q72_dump_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
								const uint64_t q72_rel_guest = srt_guest + vis_off72; // VIS-FIX3 (was q72_masked)
								uint64_t q72_seg_remain = 0;
								uint64_t q72_diag_bytes = 0;
								uint64_t q72_downloaded_bytes = 0; // VIS-FIX2 MINOR-3 retained
								bool     q72_seg_found = false;    // VIS-FIX2 MINOR-3 retained
								std::array<uint32_t, 16> q72_diag_words {};
								uint32_t q72_diag_words_n = 0;
								if ((q72_rel_guest & 3u) == 0) {
									const VisSeg q72_seg = srt_off72_seg; // VIS-IDENT2: resolved target segment (was vis_find_segment; may differ from srt_seg)
									if (q72_seg.ok) {
										q72_seg_found = true; // VIS-FIX2 MINOR-3 retained
										q72_seg_remain = q72_seg.remaining;
										q72_diag_bytes = std::min<uint64_t>(q72_seg.remaining, 64);
									}
									// VIS-IDENT2: absolute-pointer fallback download removed (VIS-FIX3
									// retained); the relative address is inside the RESOLVED segment
									// by construction (off72-unresolved rejected at ident).
									if (q72_diag_bytes >= 4 && GuestRange {q72_rel_guest, q72_diag_bytes}.Valid() &&
												LibKernel::Memory::IsFullyMapped(q72_rel_guest, q72_diag_bytes)) {
										if (vis_cache.DownloadMemorySync(q72_rel_guest, q72_diag_bytes)) {
											q72_downloaded_bytes = q72_diag_bytes; // VIS-FIX2 MINOR-3 retained
										}
										q72_diag_words_n = static_cast<uint32_t>(std::min<uint64_t>(q72_diag_bytes / sizeof(uint32_t), 16));
										if (!LibKernel::Memory::TryReadBacking(q72_rel_guest, q72_diag_words.data(),
													q72_diag_words_n * sizeof(uint32_t))) {
											q72_diag_words_n = 0;
										}
									}
								}
								// VIS-FIX2 MINOR-3 retained: no-segment seg_remain = downloaded bytes.
								if (!q72_seg_found) q72_seg_remain = q72_downloaded_bytes;
								std::string q72_words_str; // VIS-REWORK exact-count construction retained
								for (uint32_t i = 0; i < q72_diag_words_n; ++i) {
									if (i != 0) q72_words_str += ' ';
									q72_words_str += fmt::format("{:08x}", q72_diag_words[i]);
								}
								LOGF("[visibility] q72-ident q72=0x%016" PRIx64 " seg_remain=%llu words_dumped=%u words=%s tick=%llu off72=%llu\n",
								     q72_rel_guest, static_cast<unsigned long long>(q72_seg_remain), q72_diag_words_n,
								     q72_words_str.c_str(), static_cast<unsigned long long>(vis_scheduler.CurrentTick()),
								     static_cast<unsigned long long>(vis_off72)); // VIS-FIX3 appended off72 (log token q72= now A+off72)
							}
						}
						// VIS-REWORK: record source switch -- staged candidates are scanned in
						// the SRT buffer (descriptor s48 = s4 struct itself @0x60), NOT the q72
						// buffer. Scan bounds come from the SRT segment remaining (360B in the
						// 6791 ident), capped at 64KiB as before.
						const uint64_t probe_bytes = std::min<uint64_t>(srt_seg.remaining, uint64_t {64} << 10u); // VIS-REWORK
						if (probe_bytes < 48 || !GuestRange {srt_guest, probe_bytes}.Valid() ||
							!LibKernel::Memory::IsFullyMapped(srt_guest, probe_bytes)) {
							vis_note_fallback(VisSReadback, "srt-range"); // VIS-REWORK
							return;
						}
						(void)vis_cache.DownloadMemorySync(srt_guest, probe_bytes);
						std::vector<uint32_t> srt_words(static_cast<size_t>(probe_bytes / sizeof(uint32_t))); // VIS-REWORK
						if (!LibKernel::Memory::TryReadBacking(srt_guest, srt_words.data(),
							srt_words.size() * sizeof(uint32_t))) {
							vis_note_fallback(VisSReadback, "srt-readback"); // VIS-REWORK
							return;
						}
						const uint64_t s_guest = srt_guest; // VIS-REWORK: name retained for plan/compare/replace uses below; guest record outputs are SRT+16, merged SRT+152
						const VisSeg   s_seg   = srt_seg;   // VIS-REWORK: same buffer (replace desc output range vs header range disjointness is checked by ValidateVisibilityDesc)
						{ // VIS-REWORK: s-dump now dumps the SRT record-source head words.
							// Exact-count construction: words are joined into one string arg, so
							// placeholder count can never diverge from dumped word count (the old
							// 46-placeholders/48-args bug silently dropped words 46-47).
							static std::atomic<uint32_t> s_dump_logged {0};
							if (s_dump_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
								const uint32_t dump_words = std::min<uint32_t>(1024, static_cast<uint32_t>(srt_words.size())); // VIS-FIX3: full remain up to 1024-word (4KiB) log cap (360B dumps all 90w), bounded by probe_bytes
								std::string    words_str;
								for (uint32_t i = 0; i < dump_words; ++i) {
									if (i != 0) words_str += ' ';
									words_str += fmt::format("{:08x}", srt_words[i]);
								}
								LOGF("[visibility] s-dump srt=0x%016" PRIx64 " probe_bytes=%llu seg_remain=%llu words_dumped=%u words=%s\n",
									srt_guest, static_cast<unsigned long long>(probe_bytes),
									static_cast<unsigned long long>(srt_seg.remaining), dump_words, words_str.c_str());
							}
						}
						// VIS-FIX3: C ticket words via RELATIVE addressing A+off56 (guest
						// s8 = A+*(A+56), §10.2; was first 8 qwords at absolute q56&mask48),
						// bounded by head of the ticket region (64B needed for the fixed
						// 8-qword line; log-only, never gates).
						{
							static std::atomic<uint32_t> c_ticket_logged {0};
							if (c_ticket_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
								const uint64_t c_guest_diag = srt_guest + vis_off56; // VIS-FIX3 relative (was q56_raw & kMask48)
								const uint64_t c_diag_bytes = srt_off56_seg.ok // VIS-IDENT2: resolved-segment bound (was srt_seg.remaining-vis_off56)
								    ? std::min<uint64_t>(64, srt_off56_seg.remaining) : 0; // VIS-IDENT2
								std::array<uint64_t, 8> c_qwords {};
								bool c_ok = false;
								if (c_diag_bytes == 64 && (c_guest_diag & 3u) == 0 && GuestRange {c_guest_diag, 64}.Valid() &&
								    LibKernel::Memory::IsFullyMapped(c_guest_diag, 64)) {
									(void)vis_cache.DownloadMemorySync(c_guest_diag, 64);
									c_ok = LibKernel::Memory::TryReadBacking(c_guest_diag, c_qwords.data(), sizeof(c_qwords));
								}
								if (c_ok) {
									LOGF("[visibility] c-ticket c=0x%016" PRIx64 " qwords=0x%016" PRIx64 " 0x%016" PRIx64
									     " 0x%016" PRIx64 " 0x%016" PRIx64 " 0x%016" PRIx64 " 0x%016" PRIx64
									     " 0x%016" PRIx64 " tick=%llu off56=%llu\n",
									     c_guest_diag, c_qwords[0], c_qwords[1], c_qwords[2], c_qwords[3], c_qwords[4],
									     c_qwords[5], c_qwords[6], c_qwords[7],
									     static_cast<unsigned long long>(vis_scheduler.CurrentTick()),
									     static_cast<unsigned long long>(vis_off56)); // VIS-FIX3 appended off56
								}
							}
						}
						// VIS-REWORK: layout probing over the SRT words (log-only scoring).
						// Candidates in spec order (VISIBILITY.md §7.5): {12,0,4}@SRT+0w,
						// {10,0,4}@SRT+0w, {12,0,4}@SRT+4w, {16,0,4}@SRT+0w. The probe API has
						// no base-offset parameter, so the +4w variant slices words.data()+4.
						// Guest termination is ticket-driven, so terminated is NOT required:
						// scoring is sentinel {30,-1} concentration first. Ranking (documented
						// heuristic choice; only feeds the shadow desc, replace still needs
						// every pre-existing evidence gate): lexicographic (sentinel_popcount
						// desc, sentinel_permille desc, ordered_slots desc, earlier spec order
						// wins ties) // VIS-FIX2 MINOR-1: sentinel_popcount is now PRIMARY;
						// the previous permille-primary order let a 1-slot layout with a
						// single sentinel (permille 1000) outrank layouts with many more
						// sentinel hits. sentinel_permille =
						// 1000*sentinel_popcount/max(1,slots_scanned) and ordered_slots counts
						// candidate slots whose 6 record words are all finite with
						// min_i<=max_i componentwise (float compare). Score inputs unchanged.
						// VIS-FIX3: idx4 {stride30,sentinel0,record4}@0w is a log-only 120B
						// descriptor-structure control (§8), EXCLUDED from best-layout
						// selection (kVisLayoutBestCount=4); the selection tiebreak now
						// uses magnitude-floored ordered_plaus_slots (scoring loop below).
						constexpr uint32_t kVisLayoutBestCount = 4; // VIS-FIX3
						constexpr std::array<uint32_t, 5> layout_strides {12, 10, 12, 16, 30}; // VIS-REWORK spec order + VIS-FIX3 idx4 control
						constexpr std::array<uint32_t, 5> layout_bases {0, 0, 4, 0, 0};       // VIS-REWORK word base offsets
						// VIS-IDENT4: the VBLH header occupies slots 0-3 (0x100 B), so record
						// probing/scanning starts at slot 4. The existing candidate tuples are
						// kept verbatim, shifted by this base (minimal change, scoring
						// preserved), and the scanned slot count is bounded by count88
						// (valid record slots are 4..count88-1).
						const uint32_t vblh_slot_base_words = srt_vblh ? static_cast<uint32_t>(kVisVblhHeaderBytes / sizeof(uint32_t)) : 0; // VIS-IDENT4
						const uint32_t vblh_slot_count = srt_vblh && vis_count88 > 4
						    ? static_cast<uint32_t>(std::min<uint64_t>(vis_count88 - 4, UINT32_MAX)) : 0; // VIS-IDENT4
						struct VisLayoutResult {                                            // VIS-REWORK
							NativeBackend::VisibilitySlotProbe probe;
							uint32_t                           sentinel_permille = 0;
							uint32_t                           finite_slots      = 0;
							uint32_t                           ordered_slots     = 0;
							uint32_t ordered_plaus_slots = 0; // VIS-FIX3 magnitude-floored (§9: finite, 0 or 1e-4..1e7, min<=max)
							uint32_t ptr_in_record_slots = 0; // VIS-FIX3 slots with any ptr-like record word (§9)
						};
						std::array<VisLayoutResult, 5> layout_results {};
						const auto vis_bits_to_float = [](uint32_t bits) { // VIS-REWORK
							float value = 0.0f;
							std::memcpy(&value, &bits, sizeof(value));
							return value;
						};
						for (uint32_t idx = 0; idx < layout_strides.size(); ++idx) {
							// VIS-IDENT4: VBLH record base = slot 4 (0x100) + the unchanged
							// per-candidate word base.
							const uint32_t  base_words  = layout_bases[idx] + vblh_slot_base_words; // VIS-FIX3: all 5 incl idx4 control
							const uint32_t* slice       = nullptr;
							uint32_t        slice_words = 0;
							if (base_words < srt_words.size()) {
								slice       = srt_words.data() + base_words;
								slice_words = static_cast<uint32_t>(srt_words.size() - base_words);
							}
							if (srt_vblh) { // VIS-IDENT4: bound the scan by count88 slots
								slice_words = static_cast<uint32_t>(std::min<uint64_t>(
								    slice_words, uint64_t {vblh_slot_count} * layout_strides[idx]));
							}
							NativeBackend::VisibilitySlotLayout layout {};
							layout.stride_words         = layout_strides[idx];
							layout.sentinel_word_offset = 0;
							layout.record_word_offset   = 4;
							VisLayoutResult& result     = layout_results[idx];
							result.probe                = NativeBackend::ProbeVisibilitySlotLayout(slice, slice_words, layout);
							result.sentinel_permille    = result.probe.slots_scanned != 0
								? uint32_t {1000} * result.probe.sentinel_popcount / result.probe.slots_scanned
								: 0;
							if (slice != nullptr) { // VIS-FIX3: magnitude-floored plaus + ptr-like scoring
								for (uint32_t slot = 0; slot < result.probe.candidate_count; ++slot) {
									const uint32_t* rec = slice + static_cast<size_t>(slot) * layout_strides[idx] + 4;
									bool finite_all = true;
									bool plaus_all = true; // VIS-FIX3
									bool ptr_any = false; // VIS-FIX3
									for (uint32_t c = 0; c < NativeBackend::kVisibilityRecordWords; ++c) {
										const uint32_t bits = rec[c];
										if ((bits & 0x7f800000u) == 0x7f800000u) finite_all = false;
										const float comp = vis_bits_to_float(bits); // VIS-FIX3
										const float mag = comp < 0.0f ? -comp : comp; // VIS-FIX3 (+-0 covered by bits-zero test)
										if ((bits & 0x7fffffffu) != 0 && !(mag >= 1e-4f && mag <= 1e7f)) plaus_all = false; // VIS-FIX3 magnitude floor (§9 ordered_plaus)
										const size_t wi = static_cast<size_t>(slot) * layout_strides[idx] + 4 + c; // VIS-FIX3 slice word index
										if (bits == 0x10u || (wi + 1 < slice_words && slice[wi + 1] == 0x10u)) ptr_any = true; // VIS-FIX3 ptr-like (§9: hi 0x10, or lo followed by hi)
									}
									if (ptr_any) ++result.ptr_in_record_slots; // VIS-FIX3
									if (!finite_all) continue;
									++result.finite_slots;
									const bool ordered = vis_bits_to_float(rec[0]) <= vis_bits_to_float(rec[3]) &&
										    vis_bits_to_float(rec[1]) <= vis_bits_to_float(rec[4]) &&
										    vis_bits_to_float(rec[2]) <= vis_bits_to_float(rec[5]);
									if (ordered) ++result.ordered_slots;
									if (ordered && plaus_all) ++result.ordered_plaus_slots; // VIS-FIX3: denormal artifacts do not score here
								}
							}
						}
						{ // VIS-REWORK: per-candidate layout-probe lines (throttled first-4 dispatches).
							static std::atomic<uint32_t> vis_layout_probe_logged {0};
							if (vis_layout_probe_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
								for (uint32_t idx = 0; idx < layout_strides.size(); ++idx) {
									const VisLayoutResult& result = layout_results[idx]; // VIS-FIX3: log all 5
									const auto&            lp     = result.probe;
									LOGF("[visibility] layout-probe idx=%u base_words=%u stride=%u sentinel_off=0 record_off=4 "
										"class=%s terminated=%d terminator_slot=%lld count=%u live=%u sentinel_pop=%u "
										"sentinel_permille=%u scanned=%u probe_bytes=%llu first_sentinel=0x%08x "
										"any_live_nan=%d finite_slots=%u ordered_slots=%u tick=%llu ordered_plaus=%u ptr_in_record=%u\n",
										idx, layout_bases[idx] + vblh_slot_base_words, layout_strides[idx], // VIS-IDENT4: effective base
										NativeBackend::VisibilitySlotLayoutClassName(lp.classification), lp.terminated ? 1 : 0,
										static_cast<long long>(lp.terminator_slot), lp.candidate_count, lp.live_popcount,
										lp.sentinel_popcount, result.sentinel_permille, lp.slots_scanned,
										static_cast<unsigned long long>(probe_bytes), lp.first_slot_sentinel_word,
										lp.any_live_nan ? 1 : 0, result.finite_slots, result.ordered_slots,
										static_cast<unsigned long long>(vis_scheduler.CurrentTick()),
										result.ordered_plaus_slots, result.ptr_in_record_slots); // VIS-FIX3 appended fields
								}
							}
						}
						uint32_t best_idx = 0; // VIS-REWORK: top-scored layout (spec-order tie-break via strict >)
						for (uint32_t idx = 1; idx < kVisLayoutBestCount; ++idx) { // VIS-FIX2 MINOR-1: popcount PRIMARY, permille second; VIS-FIX3: ordered_plaus_slots (magnitude-floored) third, spec order last (strict > keeps earlier idx on full tie); idx4 control excluded
							const VisLayoutResult& cand = layout_results[idx];
							const VisLayoutResult& best = layout_results[best_idx];
							if (cand.probe.sentinel_popcount > best.probe.sentinel_popcount ||
								(cand.probe.sentinel_popcount == best.probe.sentinel_popcount &&
								cand.sentinel_permille > best.sentinel_permille) ||
								(cand.probe.sentinel_popcount == best.probe.sentinel_popcount &&
								cand.sentinel_permille == best.sentinel_permille &&
								cand.ordered_plaus_slots > best.ordered_plaus_slots)) { // VIS-FIX3 (was ordered_slots)
								best_idx = idx;
							}
						}
						const uint32_t best_stride = layout_strides[best_idx]; // VIS-REWORK
						const uint32_t best_base   = layout_bases[best_idx] + vblh_slot_base_words; // VIS-REWORK (+VIS-IDENT4 record base)
						const NativeBackend::VisibilitySlotProbe probe = layout_results[best_idx].probe; // VIS-REWORK: best layout feeds shadow desc below
						// VIS-IDENT4: base can exceed the slice for a minimal VBLH span; the
						// probe then scanned 0 words (candidate_count 0), so no deref happens.
						const uint32_t* const best_slice = best_base < srt_words.size() ? srt_words.data() + best_base : nullptr; // VIS-REWORK
						{ // VIS-REWORK/VIS-WIRE: winning-layout probe line (probe_bytes + slots_scanned included).
							static std::atomic<uint32_t> vis_probe_logged {0};
							if (vis_probe_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
								LOGF("[visibility] probe layout_idx=%u stride=%u base_words=%u probe_bytes=%llu class=%s "
									"terminated=%d terminator_slot=%lld count=%u live=%u sentinel_pop=%u scanned=%u "
									"trailing=%u first_present=%d first_sentinel=0x%08x first_is_sentinel=%d "
									"first_is_live=%d any_live_nan=%d first_nan_slot=%lld first_nan_comp=%u tick=%llu\n",
									best_idx, best_stride, best_base, static_cast<unsigned long long>(probe_bytes),
									NativeBackend::VisibilitySlotLayoutClassName(probe.classification), probe.terminated ? 1 : 0,
									static_cast<long long>(probe.terminator_slot), probe.candidate_count, probe.live_popcount,
									probe.sentinel_popcount, probe.slots_scanned, probe.trailing_words,
									probe.first_slot_present ? 1 : 0, probe.first_slot_sentinel_word,
									probe.first_slot_is_sentinel ? 1 : 0, probe.first_slot_is_live ? 1 : 0,
									probe.any_live_nan ? 1 : 0, static_cast<long long>(probe.first_live_nan_slot),
									probe.first_live_nan_component,
									static_cast<unsigned long long>(vis_scheduler.CurrentTick()));
							}
						}
						// VIS-FIX2 MAJOR-3: terminated-at-slot-0 is a plausible layout even
						// though it has no sentinel candidates: slot 0 is itself the
						// terminator (sentinel + inf-identity record), so candidate_count
						// == 0 and sentinel_popcount == 0 by construction. Exempting only
						// this exact shape keeps the no-plausible-layout fallback for every
						// other zero-sentinel probe, and lets diversity bit3
						// (terminator_slot==0) become reachable. Count-0 then flows through
						// the existing handling below: empty cand/mask vectors, the
						// max(...,4) StreamUpload floor, ExplainVisibilityDesc nullptr
						// guards for count==0 (shadow + replace desc sites), and the
						// deferred compare's live==0 skips (merged-only compare).
						const bool terminated_at_zero = probe.terminated && probe.terminator_slot == 0 &&
						                                probe.candidate_count == 0; // VIS-FIX2 MAJOR-3
						if (probe.sentinel_popcount == 0 && !terminated_at_zero) { // VIS-REWORK: no plausible layout (sentinel concentration == 0 for all candidates); VIS-FIX2 MAJOR-3: except terminated-at-zero
							const uint64_t n = vis_note_fallback(VisCount, "no-plausible-layout"); // VIS-REWORK: existing unproven-count bucket, no shadow record
							if (n <= 8) {
								LOGF("[visibility] layout-probe-no-plausible best_idx=%u best_stride=%u best_base=%u "
									"best_class=%s best_sentinel_pop=%u best_scanned=%u probe_bytes=%llu tick=%llu n=%llu\n",
									best_idx, best_stride, best_base,
									NativeBackend::VisibilitySlotLayoutClassName(probe.classification), probe.sentinel_popcount,
									probe.slots_scanned, static_cast<unsigned long long>(probe_bytes),
									static_cast<unsigned long long>(vis_scheduler.CurrentTick()),
									static_cast<unsigned long long>(n));
							}
							return;
						}
						// VIS-REWORK: host count derivation = best-scored layout candidate_count
						// (terminator index when terminated, else all complete slots). Replace
						// still requires every pre-existing gate incl. shadow evidence >=64.
						// VIS-FIX2 MAJOR-2 (count semantics honesty): when !probe.terminated,
						// candidate_count -- and therefore count/live below -- is merely the
						// number of complete slots in the downloaded slice under the winning
						// layout; it is NOT proven equal to the guest candidate count for this
						// dispatch. Guest termination is ticket-driven (VISIBILITY.md
						// section 2.4 / section 7.1) and the probe terminator is a hook
						// heuristic with no proven guest counterpart, so absence of a
						// terminator proves nothing about the guest count either way. The
						// terminated flag is already logged on the winning-layout probe line
						// above (terminated=%d), so no log change is needed here.
						const uint32_t count    = probe.candidate_count; // VIS-REWORK
						const uint32_t live     = probe.live_popcount;   // VIS-REWORK
						const bool     live_nan = probe.any_live_nan;    // VIS-REWORK
						std::vector<uint32_t> cand_words;
						std::vector<uint32_t> mask_words;
						cand_words.reserve(static_cast<size_t>(count) * NativeBackend::kVisibilityRecordWords);
						mask_words.reserve(count);
						for (uint32_t slot = 0; best_slice != nullptr && slot < probe.candidate_count; ++slot) { // VIS-REWORK: bounded by best probe over its slice (VIS-IDENT4 null guard)
							const size_t    base     = static_cast<size_t>(slot) * best_stride;
							const uint32_t  word0    = best_slice[base];
							const uint32_t* rec      = &best_slice[base + 4];
							const bool      sentinel = word0 == NativeBackend::kVisibilitySlotSentinel30 ||
								word0 == NativeBackend::kVisibilitySlotSentinelMinusOne;
							cand_words.insert(cand_words.end(), rec, rec + NativeBackend::kVisibilityRecordWords);
							mask_words.push_back(sentinel ? 0u : 1u);
						}
						if (live_nan) {
							vis_note_fallback(VisLiveNaN, "live-record-nan");
							return;
						}
						// Host inputs for the native op: repacked contiguous
						// candidates + mask in a StreamUpload allocation
						// (SRT slots are best_stride-strided; the module reads 24B). // VIS-REWORK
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
						// VIS-FIX2 MAJOR-2: BufferWordHostVerified here claims only that the
						// count was derived from host-downloaded (pre-guest) SRT words for
						// this dispatch. When !probe.terminated, equality of that derived
						// count with the guest candidate count is UNPROVEN (see the
						// derivation comment above); the claim must not be read as a
						// count-equality proof. Enum value and gates unchanged this round.
						vis_desc.count_source = NativeBackend::VisibilityCountSource::BufferWordHostVerified;
						// GATE-FIX M4: claim downgraded in intent to
						// DerivedUnproven-with-evidence-gate. The enum
						// value stays GuestLivePredicateProvenEqual
						// because DerivedUnproven would fail
						// ValidateVisibilityDesc (UnprovenLiveSource)
						// and change behavior; the substance is the
						// sentinel predicate + NaN screen above and
						// the B1 shadow-evidence gate (countword /
						// ticket-delta / diversity) before replacement.
						vis_desc.live_source =
						    NativeBackend::VisibilityLiveSource::GuestLivePredicateProvenEqual;
						vis_desc.live_nan_screened_proven = true;
						vis_desc.subgroup_size            = NativeBackend::kVisibilityRequiredSubgroupSize;
						vis_desc.barrier_before           = true;
						std::array<vk::DescriptorBufferInfo, 4> infos {};
						infos[0] = {stream_buffer->Handle(), stream_off, stream_total};
						infos[1] = {stream_buffer->Handle(), stream_off, stream_total};
						// VIS-WIRE: ExplainVisibilityDesc evidence (log-only; reject is
						// the same gate ValidateVisibilityDesc returned, and the
						// supplementary popcount/NaN screens never change it).
						static std::atomic<uint64_t> vis_desc_evidence_logged {0};
						static std::atomic<uint64_t> vis_probe_xcheck_logged {0};
						const auto vis_log_desc_evidence =
						    [&](const char* tag, const NativeBackend::VisibilityDescEvidence& evidence) {
							    if (vis_desc_evidence_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
								    LOGF("[visibility] desc-evidence tag=%s proven=%d reject=%s count=%u "
								         "count_src=%s live_src=%s cand_cap=%u mask_cap=%u out_cap=%u hdr_cap=%u "
								         "subgroup_used=%u subgroup_req=%u chunk_count=%u popcount=%u "
								         "popcount_valid=%d any_live_nan=%d first_nan_cand=%lld first_nan_comp=%u "
								         "probe_live=%u tick=%llu\n",
								         tag, evidence.proven ? 1 : 0,
								         NativeBackend::VisibilityRejectName(evidence.reject), evidence.count,
								         NativeBackend::VisibilityCountSourceName(evidence.count_source),
								         NativeBackend::VisibilityLiveSourceName(evidence.live_source),
								         evidence.candidate_capacity_records, evidence.live_mask_capacity_words,
								         evidence.output_capacity_records, evidence.header_capacity_words,
								         evidence.subgroup_size_used, evidence.subgroup_size_required,
								         evidence.chunk_count, evidence.live_mask_popcount,
								         evidence.live_mask_popcount_valid ? 1 : 0, evidence.any_live_nan ? 1 : 0,
								         static_cast<long long>(evidence.first_live_nan_candidate),
								         evidence.first_live_nan_component, probe.live_popcount,
								         static_cast<unsigned long long>(vis_scheduler.CurrentTick()));
							    }
							    // VIS-WIRE: log-only cross-check; mismatch never gates.
							    if (evidence.live_mask_popcount_valid &&
							        evidence.live_mask_popcount != probe.live_popcount &&
							        vis_probe_xcheck_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
								    LOGF("[visibility] probe-xcheck mismatch tag=%s evidence_popcount=%u "
								         "probe_live=%u count=%u tick=%llu\n",
								         tag, evidence.live_mask_popcount, probe.live_popcount, evidence.count,
								         static_cast<unsigned long long>(vis_scheduler.CurrentTick()));
							    }
						    };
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
							// VIS-WIRE: ExplainVisibilityDesc; evidence.reject feeds the same bucket.
							const NativeBackend::VisibilityDescEvidence evidence =
							    NativeBackend::ExplainVisibilityDesc(
							        vis_desc, count != 0 ? mask_words.data() : nullptr,
							        count != 0 ? cand_words.data() : nullptr);
							vis_log_desc_evidence("shadow-desc", evidence);
							if (evidence.reject != NativeBackend::VisibilityReject::None) {
								vis_note_fallback(VisDescReject, "shadow-desc", evidence.reject);
								return;
							}
							infos[2] = {vis_arena->Handle(), 0, VK_WHOLE_SIZE};
							infos[3] = {vis_arena->Handle(), 0, VK_WHOLE_SIZE};
							vk::DescriptorSet set = vis_alloc_set(infos);
							if (set == nullptr) {
								vis_note_fallback(VisPipeline, "descriptor-set");
								return;
							}
							// GATE-FIX B1: pre-guest snapshots (download-
							// before-guest, same pattern as the S snapshot
							// above; vis_once runs before the guest
							// dispatchIndirect record). Ticket word =
							// *(A+off56) VIS-FIX3 relative (§10.2; was *(q56&mask48));
							// guest A+148 word at SRT+148. Evidence-gate logic unchanged.
							uint32_t snap_ticket     = 0;
							bool     snap_ticket_ok  = false;
							const uint64_t snap_c    = srt_guest + vis_off56; // VIS-FIX3: ticket addr A+*(A+56) (§10.2); was q56_raw & kMask48
							if (snap_c != 0 && srt_off56_seg.ok && (snap_c & 3u) == 0 && GuestRange {snap_c, 4}.Valid() && // VIS-IDENT2: resolved-segment gate
							    LibKernel::Memory::IsFullyMapped(snap_c, 4)) {
								(void)vis_cache.DownloadMemorySync(snap_c, 4);
								snap_ticket_ok =
								    LibKernel::Memory::TryReadBacking(snap_c, &snap_ticket, 4);
							}
							if (!snap_ticket_ok) (void)vis_ticket_pre_failed.fetch_add(1, std::memory_order_relaxed); // VIS-REWORK MINOR-1: pre snapshot failure site
							uint32_t snap_a148    = 0;
							bool     snap_a148_ok = false;
							if (srt_bytes >= 152) {
								(void)vis_cache.DownloadMemorySync(srt_guest + 148, 4);
								snap_a148_ok =
								    LibKernel::Memory::TryReadBacking(srt_guest + 148, &snap_a148, 4);
							}
							vis_plan.active     = true;
							vis_plan.count      = count;
							vis_plan.live       = live;
							vis_plan.s_guest    = s_guest; // VIS-REWORK: == srt_guest (record source); deferred compare reads guest outputs at s_guest+16 = SRT+16
							vis_plan.srt_guest  = srt_guest;
							vis_plan.arena_span = arena_span;
							vis_plan.header_off = header_off;
							vis_plan.terminator_slot = probe.terminator_slot; // GATE-FIX B1
							vis_plan.c_guest         = snap_c;                // GATE-FIX B1
							vis_plan.pre_ticket      = snap_ticket;           // GATE-FIX B1
							vis_plan.pre_ticket_ok   = snap_ticket_ok;        // GATE-FIX B1
							vis_plan.pre_a148        = snap_a148;             // GATE-FIX B1
							vis_plan.pre_a148_ok     = snap_a148_ok;          // GATE-FIX B1
							vis_plan.desc       = vis_desc;
							vis_plan.set        = set;
							return;
						}
						// Replacement: native output records at SRT+16 (guest // VIS-REWORK: S is now the SRT buffer
						// output location), merged at A+152; count word at
						// A+148 (adjacent word -- unproven guest mapping,
						// flagged risk; see workstream report).
						// GATE-FIX B1: ordering verified -- this arm is
						// reached only after the extended evidence gate
						// (VisShadowEvidence: countword/ticket/diversity)
						// at the top of vis_once passed, so the A+148
						// assignment below cannot be reached without it.
						if (s_seg.remaining < 16 + uint64_t {count} * NativeBackend::kVisibilityRecordBytes ||
						    srt_seg.remaining < 176) {
							vis_note_fallback(VisDescReject, "replace-capacity",
							                  NativeBackend::VisibilityReject::CountExceedsOutputCapacity);
							return;
						}
						// VIS-FIX2 MAJOR-3 (alignment, pre-existing, NOT changed this round):
						// guest output records live at SRT+16, and 16 % 24 != 0, so
						// ValidateVisibilityDesc/ExplainVisibilityDesc reject this desc with
						// RecordMisalignedOffset (module requires record-aligned output and
						// candidate bases). In visibility.cpp that record-alignment gate
						// precedes the PartialOverlap ranges-disjoint gate, so the
						// alignment rejection -- not overlap -- is what the replace desc
						// hits first. Whether the module contract should permit the proven
						// guest +16 output base, or the hook must stage output elsewhere,
						// is a known module-contract question for main; no contract change
						// here, and replace stays fail-closed behind the earlier gates.
						vis_desc.output_buffer           = static_cast<VkBuffer>(s_seg.buffer);
						vis_desc.output_offset_bytes     = 16;
						vis_desc.output_capacity_records = static_cast<uint32_t>(std::min<uint64_t>(
						    (s_seg.remaining - 16) / NativeBackend::kVisibilityRecordBytes, UINT32_MAX));
						vis_desc.header_buffer         = static_cast<VkBuffer>(srt_seg.buffer);
						vis_desc.count_offset_bytes    = 148;
						vis_desc.merged_offset_bytes   = 152;
						vis_desc.header_capacity_words = static_cast<uint32_t>(
						    std::min<uint64_t>(srt_seg.remaining / sizeof(uint32_t), UINT32_MAX));
						// VIS-WIRE: ExplainVisibilityDesc; evidence.reject feeds the same bucket.
						const NativeBackend::VisibilityDescEvidence evidence =
						    NativeBackend::ExplainVisibilityDesc(
						        vis_desc, count != 0 ? mask_words.data() : nullptr,
						        count != 0 ? cand_words.data() : nullptr);
						vis_log_desc_evidence("replace-desc", evidence);
						if (evidence.reject != NativeBackend::VisibilityReject::None) {
							vis_note_fallback(VisDescReject, "replace-desc", evidence.reject);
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
				// PROVEN-BY-EXEC: SUCCESS tail of the guest-execute
				// else-branch (dep/freshness-blocked attempts take the
				// fb3c_blocked branch above and never reach here; the
				// vis_replaced arm suppresses the guest dispatch and
				// stamps nothing; the clamp pass recorded earlier at
				// ThreadPass::Record is NOT stamped -- clamp-only
				// records prove no guest execution).
				NoteProvenWrittenBuffers(m_context.GetBufferCache(), bindings, program); // PROVEN-BY-EXEC
				if (vis_plan.active) {
					// Shadow: native recorded AFTER the guest dispatch (the
					// arena is disjoint scratch; guest outputs untouched).
					vk_buffer.fillBuffer(vis_arena->Handle(), 0, vis_plan.arena_span, 0xdeadbeefu);
					vis_record_native(vis_plan.desc, vis_plan.set);
					auto* const       cache_ptr   = &vis_cache;
					auto* const       scheduler_ptr = &vis_scheduler; // COMPARE-FIX2
					Buffer* const     arena_ptr   = vis_arena;
					const uint64_t    s_guest     = vis_plan.s_guest;
					const uint64_t    srt_guest   = vis_plan.srt_guest;
					const uint32_t    live        = vis_plan.live;
					const uint32_t    count       = vis_plan.count;
					const uint64_t    header_off  = vis_plan.header_off;
					const uint64_t    arena_span  = vis_plan.arena_span;
					// GATE-FIX B1: snapshot/diversity inputs by value.
					const int64_t     terminator_slot = vis_plan.terminator_slot;
					const uint64_t    c_guest         = vis_plan.c_guest;
					const uint32_t    pre_ticket      = vis_plan.pre_ticket;
					const bool        pre_ticket_ok   = vis_plan.pre_ticket_ok;
					const uint32_t    pre_a148        = vis_plan.pre_a148;
					const bool        pre_a148_ok     = vis_plan.pre_a148_ok;
					const uint64_t    tick        = vis_scheduler.CurrentTick();
					const vk::Device  device      = vis_graphics.device;
					const vk::DescriptorPool pool = vis_pool;
					vk::DescriptorSet set         = vis_plan.set;
					// COMPARE-RELOCATE: guest dispatchIndirect was recorded
					// above in this same op and the native op just below it;
					// the urgent drain runs this compare on the execution
					// thread after the op completes (guest included).
					PostShadowCompare(vis_scheduler, // COMPARE-RELOCATE (was DeferHostOperation/RunOperation)
					    [cache_ptr, scheduler_ptr, arena_ptr, s_guest, srt_guest, live, count, header_off, arena_span, tick, // COMPARE-FIX2: +scheduler_ptr
					     terminator_slot, c_guest, pre_ticket, pre_ticket_ok, pre_a148, pre_a148_ok,
					     device, pool, set]() mutable {
						    std::vector<uint32_t> guest_combined;
						    std::vector<uint32_t> native_combined;
						    guest_combined.reserve(static_cast<size_t>(live) * 6 + 6);
						    native_combined.reserve(static_cast<size_t>(live) * 6 + 6);
						    bool ok = true;
						    if (live != 0) {
							    const uint64_t bytes = uint64_t {live} * 24;
							    ok = CompareSyncDownload(*cache_ptr, *scheduler_ptr, s_guest + 16, bytes, tick) && ok; // COMPARE-FIX2 (was DownloadMemorySync)
							    const size_t old = guest_combined.size();
							    guest_combined.resize(old + static_cast<size_t>(live) * 6);
							    ok = LibKernel::Memory::TryReadBacking(s_guest + 16,
							                                           guest_combined.data() + old, bytes) &&
							         ok;
						    }
						    {
							    std::array<uint32_t, 6> merged {};
							    ok = CompareSyncDownload(*cache_ptr, *scheduler_ptr, srt_guest + 152, 24, tick) && ok; // COMPARE-FIX2 (was DownloadMemorySync)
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
						    // VIS-FIX2 MAJOR-1: permutation diagnostic (diagnostic-only;
						    // pass/fail semantics unchanged -- a records mismatch still
						    // counts mismatched below whether or not this fires).
						    // Byte-order equality above is an empirical claim, not a proven
						    // contract: the native module emits records in candidate order,
						    // while the guest emits them in ticket-allocation order
						    // (VISIBILITY.md section 2.4 / section 7.1), and no closed form
						    // pinning ticket order to strict candidate order is proven for
						    // all ticket values. A records mismatch whose two record
						    // multisets are equal therefore indicates ordering, not wrong
						    // records. Design: fast path is the byte compare above (equal
						    // records never reach here with rec_diff != 0); on a records
						    // mismatch only, FNV-1a (byte-wise over each record's 6 dwords in
						    // little-endian word order) per record, sort copies of the
						    // uint64 hashes, compare -- deterministic, O(live log live), and
						    // hash-multiset equality is diagnostic evidence (a hash
						    // collision could in principle mask a true permutation
						    // difference; it never affects counting). permute_equal:
						    // 1 = hash multisets equal, 0 = not equal, -1 = not evaluated
						    // (records byte-equal / merged-only mismatch / !ok / live > 4096
						    // work cap, where the diagnostic is skipped and flagged -1).
						    int permute_equal = -1; // VIS-FIX2 MAJOR-1
						    if (ok && rec_diff != 0 && live <= 4096) { // VIS-FIX2 MAJOR-1: capped work
							    const auto vis_record_hash = [](const uint32_t* rec) { // VIS-FIX2 MAJOR-1
								    uint64_t hash = UINT64_C(14695981039346656037);   // FNV-1a offset basis
								    for (uint32_t w = 0; w < NativeBackend::kVisibilityRecordWords; ++w) {
									    for (uint32_t b = 0; b < sizeof(uint32_t); ++b) {
										    hash ^= static_cast<uint64_t>((rec[w] >> (b * 8u)) & 0xffu);
										    hash *= UINT64_C(1099511628211); // FNV prime
									    }
								    }
								    return hash;
							    };
							    std::vector<uint64_t> guest_hashes;
							    std::vector<uint64_t> native_hashes;
							    guest_hashes.reserve(live);
							    native_hashes.reserve(live);
							    for (uint32_t r = 0; r < live; ++r) {
								    guest_hashes.push_back(
								        vis_record_hash(guest_combined.data() + static_cast<size_t>(r) * 6));
								    native_hashes.push_back(
								        vis_record_hash(native_combined.data() + static_cast<size_t>(r) * 6));
							    }
							    std::sort(guest_hashes.begin(), guest_hashes.end());
							    std::sort(native_hashes.begin(), native_hashes.end());
							    permute_equal = guest_hashes == native_hashes ? 1 : 0; // VIS-FIX2 MAJOR-1
						    }
						    // GATE-FIX B1: post-guest ticket + A+148 words
						    // and the native header count word.
						    uint32_t post_ticket    = 0;
						    bool     post_ticket_ok = false;
						    if (pre_ticket_ok && c_guest != 0) {
							    bool tok = CompareSyncDownload(*cache_ptr, *scheduler_ptr, c_guest, 4, tick); // COMPARE-FIX2 (was DownloadMemorySync)
							    tok    = LibKernel::Memory::TryReadBacking(c_guest, &post_ticket, 4) && tok;
							    post_ticket_ok = tok;
							    if (!post_ticket_ok) (void)vis_ticket_post_failed.fetch_add(1, std::memory_order_relaxed); // VIS-REWORK MINOR-1: post attempt failed (only counted when pre-ok attempt ran)
						    }
						    uint32_t post_a148    = 0;
						    bool     post_a148_ok = false;
						    {
							    bool aok = CompareSyncDownload(*cache_ptr, *scheduler_ptr, srt_guest + 148, 4, tick); // COMPARE-FIX2 (was DownloadMemorySync)
							    aok      = LibKernel::Memory::TryReadBacking(srt_guest + 148, &post_a148, 4) && aok;
							    post_a148_ok = aok;
						    }
						    uint32_t native_count = 0;
						    std::memcpy(&native_count, mapped + header_off, sizeof(native_count));
						    const bool cw_ok = // GATE-FIX2 MAJOR-2(c): BOTH a148 snapshots required
						        ok && pre_a148_ok && post_a148_ok; // GATE-FIX B1: ok compares only
						    // GATE-FIX2 MAJOR-2(c): a post-only a148 failure
						    // (pre missing, post != native) is NOT counted
						    // in cw counters; it stays diagnostic-only via
						    // the a148_guest/a148_native values printed by
						    // the match/MISMATCH shadow logs below.
						    const bool cw_mismatch = cw_ok && post_a148 != native_count;
						    const bool ticket_ok = // GATE-FIX2 MAJOR-2(a)
						        ok && pre_ticket_ok && post_ticket_ok;
						    const bool ticket_delta_nonzero =
						        ticket_ok && post_ticket != pre_ticket;
						    // GATE-FIX B1/M2: mismatched-before-compared
						    // increments, ok compares only (acq_rel).
						    uint64_t n_compared =
						        vis_shadow_compared.load(std::memory_order_acquire);
						    uint64_t n_mismatch =
						        vis_shadow_mismatched.load(std::memory_order_acquire);
						    uint64_t n_cw_compared =
						        vis_countword_compared.load(std::memory_order_acquire);
						    uint64_t n_cw_mismatched =
						        vis_countword_mismatched.load(std::memory_order_acquire);
						    uint64_t n_ticket_seen =
						        vis_ticket_delta_seen.load(std::memory_order_acquire);
						    uint64_t n_ticket_compared = // GATE-FIX2 MAJOR-2
						        vis_ticket_compared.load(std::memory_order_acquire);
						    uint64_t diversity_mask =
						        vis_diversity_seen_mask.load(std::memory_order_acquire);
						    if (ok) {
							    if (first != UINT32_MAX) {
								    n_mismatch =
								        vis_shadow_mismatched.fetch_add(1, std::memory_order_acq_rel) + 1;
							    }
							    if (cw_mismatch) {
								    n_cw_mismatched = vis_countword_mismatched.fetch_add(
								        1, std::memory_order_acq_rel) + 1;
							    }
							    if (ticket_delta_nonzero) {
								    n_ticket_seen = vis_ticket_delta_seen.fetch_add(
								        1, std::memory_order_acq_rel) + 1;
								    // GATE-FIX B1: first-N ticket deltas
								    // correlated with (count,live).
								    if (vis_ticket_delta_logged.fetch_add(
								            1, std::memory_order_relaxed) < 16) {
									    LOGF("[visibility-shadow] ticket-delta count=%u live=%u "
									         "pre=0x%08x post=0x%08x delta=0x%08x a148_pre=0x%08x "
									         "a148_guest=0x%08x a148_native=%u tick=%llu "
									         "ticket_delta_seen=%llu\n",
									         count, live, pre_ticket, post_ticket,
									         static_cast<uint32_t>(post_ticket - pre_ticket), pre_a148,
									         post_a148, native_count,
									         static_cast<unsigned long long>(tick),
									         static_cast<unsigned long long>(n_ticket_seen));
								    }
							    }
							    n_compared =
							        vis_shadow_compared.fetch_add(1, std::memory_order_acq_rel) + 1;
							    if (cw_ok) {
								    n_cw_compared = vis_countword_compared.fetch_add(
								        1, std::memory_order_acq_rel) + 1;
								    uint64_t bits = 0; // GATE-FIX B1 diversity buckets
								    if (live == 0) bits |= 1ull;
								    if (live == count) bits |= 2ull;
								    // VIS-FIX2 MAJOR-3: bit2 (count>64) stays as-is
								    // (fail-closed: the evidence gate keeps requiring it).
								    // It is unreachable at the current 360B SRT remain --
								    // the downloaded slice bounds complete slots well below
								    // 65 -- but that is SRT-remain dependence, not a fixed
								    // property: a larger remain (up to the 64KiB probe cap)
								    // could make count>64 reachable. Left unchanged.
								    if (count > 64) bits |= 4ull;
								    if (terminator_slot == 0) bits |= 8ull; // VIS-FIX2 MAJOR-3: now reachable via terminated_at_zero count-0 plans
								    if (bits != 0) {
									    diversity_mask =
									        vis_diversity_seen_mask.fetch_or(bits, std::memory_order_acq_rel) |
									        bits;
								    }
							    }
							    // GATE-FIX2 MAJOR-2(a): AFTER the
							    // ticket_delta_seen increment above
							    // (mismatched-before-compared); ok
							    // compares with both ticket snapshots.
							    if (ticket_ok) {
								    n_ticket_compared = vis_ticket_compared.fetch_add(
								        1, std::memory_order_acq_rel) + 1;
							    }
							    (void)n_ticket_compared; // GATE-FIX2: gate reads the atomic directly
						    } else {
							    const uint64_t n_failed = vis_compare_failed_logged.fetch_add(
							        1, std::memory_order_relaxed) + 1;
							    if (n_failed <= 8 || n_failed % 64 == 0) {
								    LOGF("[visibility-shadow] compare-failed tick=%llu compared=%llu "
								         "mismatched=%llu cw_compared=%llu cw_mismatched=%llu ok=0 "
								         "n_failed=%llu\n",
								         static_cast<unsigned long long>(tick),
								         static_cast<unsigned long long>(n_compared),
								         static_cast<unsigned long long>(n_mismatch),
								         static_cast<unsigned long long>(n_cw_compared),
								         static_cast<unsigned long long>(n_cw_mismatched),
								         static_cast<unsigned long long>(n_failed));
							    }
						    }
						    if (ok && first == UINT32_MAX) {
							    if (n_compared <= 8) {
								    LOGF("[visibility-shadow] match count=%u live=%u tick=%llu compared=%llu "
								         "mismatched=%llu ok=%d "
								         "cw_compared=%llu cw_mismatched=%llu ticket_delta_seen=%llu "
								         "ticket_pre=0x%08x ticket_post=0x%08x ticket_pre_ok=%d "
								         "ticket_post_ok=%d a148_guest=0x%08x a148_native=%u "
								         "diversity_mask=0x%llx\n",
								         count, live, static_cast<unsigned long long>(tick),
								         static_cast<unsigned long long>(n_compared),
								         static_cast<unsigned long long>(n_mismatch),
								         ok ? 1 : 0,
								         // GATE-FIX B1: appended fields only.
								         static_cast<unsigned long long>(n_cw_compared),
								         static_cast<unsigned long long>(n_cw_mismatched),
								         static_cast<unsigned long long>(n_ticket_seen), pre_ticket,
								         post_ticket, pre_ticket_ok ? 1 : 0, post_ticket_ok ? 1 : 0,
								         post_a148, native_count,
								         static_cast<unsigned long long>(diversity_mask));
							    }
						    } else if (ok) { // GATE-FIX B1/M2: counted above; !ok logs compare-failed only
							    const bool in_records = first < rec_words;
							    const uint32_t region_off = in_records ? first : first - rec_words;
							    if (n_mismatch <= 64 || n_mismatch % 64 == 0) {
								    LOGF("[visibility-shadow] MISMATCH region=%s off=%u rec=%u comp=%u "
								         "count=%u live=%u guest=0x%08x native=0x%08x tick=%llu "
								         "compared=%llu mismatched=%llu ok=%d dwords_records=%u "
								         "dwords_merged=%u "
								         "cw_compared=%llu cw_mismatched=%llu ticket_delta_seen=%llu "
								         "ticket_pre=0x%08x ticket_post=0x%08x ticket_pre_ok=%d "
								         "ticket_post_ok=%d a148_guest=0x%08x a148_native=%u "
								         "diversity_mask=0x%llx permute_equal=%d\n", // VIS-FIX2 MAJOR-1: appended-only field
								         in_records ? "records" : "merged", region_off,
								         in_records ? first / 6 : 0, in_records ? first % 6 : region_off, count,
								         live, guest_combined[first], native_combined[first],
								         static_cast<unsigned long long>(tick),
								         static_cast<unsigned long long>(n_compared),
								         static_cast<unsigned long long>(n_mismatch), ok ? 1 : 0, rec_diff,
								         // GATE-FIX B1: appended fields only.
								         merged_diff, static_cast<unsigned long long>(n_cw_compared),
								         static_cast<unsigned long long>(n_cw_mismatched),
								         static_cast<unsigned long long>(n_ticket_seen), pre_ticket,
								         post_ticket, pre_ticket_ok ? 1 : 0, post_ticket_ok ? 1 : 0,
								         post_a148, native_count,
								         static_cast<unsigned long long>(diversity_mask),
								         permute_equal); // VIS-FIX2 MAJOR-1: appended arg for appended field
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
	// DEFER-REPLAY2: producer replay pass (after PopPendingOperations +
	// mutex held, before TryThinDispatch/live resolve; cheap env+empty
	// gate here, full guards inside the pass).
	if (DeferredReplayEnabled() && !m_retained_dispatches.empty()) {
		DeferredReplayProducerPass(buffer);
	}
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
	// DEFER2-FIX (M3 residual): as at the DispatchDirect early-thin site,
	// this success bypasses resolve -- no input_info/snapshot exists, so
	// the shared sig is not computable and live-match drop cannot run
	// here. The resolved-thin site below does drop (sig computable);
	// otherwise the retained record awaits a later match or TTL expiry.
	// DEFER2-FIX2 (M3): superseded on this path by the snapshot-less
	// prefix drop below (kind + guest data_addr + mode + capture groups
	// + args_addr; capture groups mirror the capture/live arms exactly:
	// cpu_args keeps args.xyz, GPU-args is the {0,0,0} sentinel). This
	// DispatchIndirect guest path serves BOTH ProducerIndirect and
	// ConsumerIndirect retained records, so both kinds match by prefix.
	// ACCEL-DEP (DEP-CONTRACT): same early-thin deferral as the Direct
	// site above (see that block): the bound arm's registry-intersection
	// decline is the legacy non-intersection release with no proven-tick
	// arm, so a drifted/unwritten indirect dispatch executed thin while
	// the live FB3C gate (below, snapshot at the record lambda) would
	// have blocked it. While the registry is live, decline here and let
	// resolve -> thin-resolved evidence check -> record(lambda) FB3C
	// gate decide; KYTY_FB3C_FRESHNESS_RELEASE=0 restores legacy thin.
	const bool accel_dep_early_thin_deferred = // ACCEL-DEP
	    Fb3cFreshnessReleaseEnabled() && m_context.GetPipelineCache().HasLiveSkippedProducers(); // ACCEL-DEP
	if (!accel_dep_early_thin_deferred && // ACCEL-DEP: see block above
	    TryThinDispatch(buffer, cs_regs, thin_groups, mode, async_compute, args_addr, cpu_args, args)) {
		if (DeferredReplayEnabled() && DeferredReplayBudget() > 0 && !m_retained_dispatches.empty()) {
			DeferredReplayLiveMatchDropByPrefix(
			    cs_regs, mode,
			    cpu_args ? std::array<uint32_t, 3> {args.x, args.y, args.z}
			             : std::array<uint32_t, 3> {}, // DEFER3-FIX (M1(iii)): capture literal
			    args_addr, true, true);                 // DEFER2-FIX2 (M3): args_addr + consumer kind
		}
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
	// DEFER-REPLAY2: live supersedes an identical retained producer
	// record (same kind/hash/module/sig; capture groups mirrored).
	// DEFER3-FIX (M1(iii)): groups mirrors the capture arms exactly --
	// cpu_args keeps args.xyz, GPU-args is the literal
	// std::array<uint32_t,3>{} sentinel (not workgroup_counts; closes the
	// DEFER1-FIX2-REVIEW MINOR-5 residual at this live site).
	if (DeferredReplayEnabled() && DeferredReplayBudget() > 0 && !m_retained_dispatches.empty()) {
		DeferredReplayLiveMatchDrop(
		    RetainedDispatchKind::ProducerIndirect, input_info, cs_regs, mode, args_addr, cpu_args, args, // DEFER-REPLAY3
		    cpu_args ? std::array<uint32_t, 3> {args.x, args.y, args.z}
		             : std::array<uint32_t, 3> {}); // DEFER3-FIX (M1(iii))
	}
	const auto record = [&](ShaderComputeInputInfo& input_info, uint32_t rt_pass) {
		buffer.EndRendering();
		Common::SkipLog::Request(0);
		auto* compiled = m_context.GetPipelineCache().GetComputePipeline(input_info);
		if (!compiled) {
			// DEFER-REPLAY: capture-only retention (rt_pass 0 only).
			// DEFER1-FIX (M3): thread_groups sentinel -- cpu_args branch
			// carries the real grid (args.xyz, also in cpu_args_words);
			// GPU-args branch passes the {0,0,0} sentinel = "grid in
			// the guest args buffer at args_addr", re-read live at replay
			// (DeferredReplayRecordIndirect -> RecordIndirectDispatchArgs
			// ObtainRange), never dispatched on the captured zeros.
			// DEFER1-FIX2 (MINOR-5): GPU-args arm is the literal
			// std::array<uint32_t,3>{} ({0,0,0} sentinel: grid in guest
			// args buffer), not workgroup_counts; cpu_args keeps args.xyz.
			if (rt_pass == 0 &&
			    DeferredReplayCaptureEnabledFor(RetainedDispatchKind::ProducerIndirect)) {
				MaybeRetainDispatch(
				    m_retained_dispatches, RetainedDispatchKind::ProducerIndirect, input_info, cs_regs,
				    cpu_args ? std::array<uint32_t, 3> {args.x, args.y, args.z}
				             : std::array<uint32_t, 3> {}, // DEFER1-FIX2 (MINOR-5)
				    mode, args_addr, cpu_args, args, fell_back,
				    ProducerRangesOfStage(m_context, input_info.stage),
				    std::span<const std::pair<uint64_t, uint64_t>> {},
				    m_context.GetCommandScheduler().CurrentTick(),
				    static_cast<uint64_t>(m_context.GetGpu().GetFrameNum()));
			}
			// Workstream B v2: record this dispatch's bound ranges as skipped-
			// producer outputs (keyed by shader hash + module id, retained
			// cross-frame while the pipeline stays missing) so consumers do
			// not execute against stale data (Class R). Conservative: all
			// bound buffers.
			// DEFER3-FIX2 (MAJOR-2a): unconditional invalidation (outside the
			// rt_pass==0 / capture-enabled guards above, mirroring the
			// unconditional NoteProducerSkipped below): check passes
			// (rt_pass>0) register a skip without attempting capture, so
			// the MaybeRetainDispatch B1a invalidation never ran there; at
			// rt_pass==0 this double-invalidates (idempotent set erase).
			DeferredKeyInvalidate(DeferredReplayStats(), input_info.stage.module->info.shader_hash,
			                      input_info.stage.module->id); // DEFER3-FIX2 (MAJOR-2a)
			m_context.GetPipelineCache().NoteProducerSkipped(
			    ProducerRangesOfStage(m_context, input_info.stage),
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
		// BDA-S4-FIX (M3): compute once; span stays valid (thread_local
		// inside ConsumerRangesOf, no intervening Consumer/ProducerRangesOfStage
		// call, NoteProducerSkipped copies synchronously).
		const auto consumer_ranges = ConsumerRangesOf(m_context, input_info.stage, *descriptor_stage);
		// FB3C-P5: freshness-positive snapshot for the DispatchIndirect dep
		// gate below, mirroring DispatchIndirectThreads (FB3C-P2/P3/P4). Taken
		// HERE -- immediately after consumer_ranges (the bound/BDA ranges the
		// gate recomputes) and before every noting call that follows in this
		// lambda (the taint registration just below, the watch notes,
		// PrepareIndirectWriteTargets/PrepareSelfSizedBuffers,
		// PrepareShaderBda, the rebinds, and RecordIndirectDispatchArgs at
		// the clamp record). The snapshot is consumer_ranges PLUS the
		// args_addr range the classic gate appends (ConsumerRangesOf(...,
		// args_addr, sizeof(DispatchIndirectCommand)) at the gate): tick
		// evidence, the armed dep test and the confirmed-arm keys all range
		// over exactly the gate ranges. The append is done on the owned copy
		// (no second ConsumerRangesOf call), so the thread_local span behind
		// consumer_ranges -- still needed by the taint block below -- is not
		// refreshed. Evidence is the PROVEN domain only
		// (LatestProvenGpuWriteTick: bitmap-drain / fence-proven /
		// PROVEN-BY-EXEC dispatch-success stamps; binds at
		// PrepareBindings/FindBuffers above never stamp proven ticks, and
		// success-tail stamps fire only after a recorded guest dispatch,
		// so the post-bind snapshot cannot manufacture evidence -- FB3C-P2).
		// FB3C-P8: while the gate is armed the query is GPU-only
		// (include_uploads=false): under a live registry a fresh UPLOAD stamp
		// cannot prove the GPU-visible args/buffers were executed (6808
		// e7a01e45 released on an age-0 upload stamp). FB3C-P9 replaces the
		// max-over-ranges breadth with the all-range requirement over the
		// ranges this dispatch reads (Fb3cCollectRangeEvidence); no
		// args-specific SRT decode is added here.
		// FB3C-P5 cpu_args: the args range is excluded from the per-range
		// EVIDENCE requirement (FB3C-P11), not from the gate. cpu_args args
		// are host-read mirror words already freshness-checked at entry (no
		// pending guest ops / GPU-dirty / GPU-modified over the args range,
		// nonzero) and DispatchGuard-bounded at the clamp record, and
		// CPU-written args legitimately carry no proven GPU-write tick --
		// requiring ticks there would false-block. FB3C-P11: the gate stays
		// ARMED for cpu_args and still requires evidence for every bound
		// buffer range the shader reads (the 6820 e7a01e45 wedge: args were
		// host-readable/clean, so the old `&& !cpu_args` predicate disarmed
		// the WHOLE gate, yet the shader read unwritten SRT through BDA).
		const bool     fb3c_freshness_armed = Fb3cFreshnessReleaseEnabled(); // FB3C-P5 (env shared with Threads)
		std::vector<std::pair<uint64_t, uint64_t>> fb3c_consumer_ranges_snapshot { // FB3C-P5: non-const for the disarmed gate recompute (FB3C-P4 shape)
		    consumer_ranges.begin(), consumer_ranges.end()}; // FB3C-P5
		fb3c_consumer_ranges_snapshot.emplace_back(args_addr, sizeof(vk::DispatchIndirectCommand)); // FB3C-P5: gate-appended args range
		uint64_t       fb3c_writer_tick     = 0; // FB3C-P5: max proven tick over the snapshot
		bool           fb3c_registry_active = false; // FB3C-P5
		bool           fb3c_gate_armed_snapshot = false; // FB3C-P8: env && (registry now || latch fresh); consumed at the gate
		bool           fb3c_evidence_uploads_allowed = true; // FB3C-P8: query provenance (released log marker)
		bool           fb3c_cpu_args_no_evidence = false; // FB3C-P11: cpu_args and no required read range left -> legacy pass
		Fb3cRangeEvidence fb3c_range_evidence {}; // FB3C-P9: per-range audit over the gate span (all-range requirement)
		// FB3C-P8: armed latch, same semantics as the FB3C-P6 threads
		// latch (registry live within the freshness window arms the gate
		// even when this snapshot samples it empty). Kept per-function:
		// the P6 path stays byte-identical and each gate's log attributes
		// its own latch; the registry and tick domain are shared, so the
		// two latches can only differ by an observation the other path
		// made, which is a conservative (more arming) difference at worst.
		static std::atomic<int64_t> fb3c_last_live_tick {-1}; // FB3C-P8: -1 = never sampled live (tick 0 stays distinguishable)
		if (fb3c_freshness_armed) { // FB3C-P5; FB3C-P11: cpu_args no longer skips the snapshot (the gate stays armed, only the args range leaves the evidence requirement)
			fb3c_registry_active = m_context.GetPipelineCache().HasLiveSkippedProducers(); // FB3C-P5; FB3C-P8: sampled before evidence
			const auto fb3c_now_snapshot = m_context.GetCommandScheduler().CurrentTick(); // FB3C-P8
			if (fb3c_registry_active) { // FB3C-P8: latch update on ANY classic-indirect snapshot sampling live
				fb3c_last_live_tick.store(static_cast<int64_t>(fb3c_now_snapshot), std::memory_order_relaxed); // FB3C-P8
			} // FB3C-P8
			const auto fb3c_latch = fb3c_last_live_tick.load(std::memory_order_relaxed); // FB3C-P8
			const bool fb3c_latch_fresh = fb3c_latch >= 0 && fb3c_now_snapshot >= static_cast<uint64_t>(fb3c_latch) && // FB3C-P8
			                              fb3c_now_snapshot - static_cast<uint64_t>(fb3c_latch) <= Fb3cFreshnessWindowTicks(); // FB3C-P8: same reuse window as tick evidence
			fb3c_gate_armed_snapshot = fb3c_registry_active || fb3c_latch_fresh; // FB3C-P8
			// FB3C-P8: while armed, a fresh UPLOAD stamp cannot prove the
			// GPU-visible args/buffers were executed (6808 e7a0 released on
			// an age-0 upload stamp). FB3C-P9 then requires all read ranges,
			// not the max breadth (no args-specific SRT decode here, unlike
			// the fb3c threads path); disarmed keeps the pre-P8
			// uploads-included result (unused).
			fb3c_evidence_uploads_allowed = !fb3c_gate_armed_snapshot; // FB3C-P8
			// FB3C-P9: all-range requirement over the ranges this dispatch
			// actually reads (bound read sources + the args range appended
			// above) -- ONE fresh range must not release the dispatch while
			// another consumed range is unwritten (6809 e7a01e45 wedge).
			// DMA reach windows / extended table targets / write-only bound
			// sources are excluded, see Fb3cCollectRangeEvidence.
			fb3c_range_evidence = Fb3cCollectRangeEvidence( // FB3C-P9
			    m_context.GetBufferCache(), program, *descriptor_stage, fb3c_consumer_ranges_snapshot, // FB3C-P9
			    fb3c_evidence_uploads_allowed, args_addr, sizeof(vk::DispatchIndirectCommand), // FB3C-P9
			    !cpu_args); // FB3C-P11: cpu_args excludes the host-written args range from REQUIRED (bound read ranges stay required)
			fb3c_writer_tick = fb3c_range_evidence.writer_tick; // FB3C-P9: min over required, 0 on any gap
			if (cpu_args && fb3c_gate_armed_snapshot && fb3c_range_evidence.required == 0 && // FB3C-P11: only the args range existed
			    fb3c_range_evidence.total == 1) { // FB3C-P11-REVIEW MAJOR: required==0 is NOT 'args-only' -- write-only bound / DMA / extended ranges can remain in the snapshot and be read via BDA; pass only when the snapshot is literally just the args range
				// FB3C-P11 edge case (a): nothing to prove besides the args words,
				// which the cpu_args predicate already validated. Blocking would
				// be a permanent false-block, so let the freshness arm pass
				// (documented; the dep gate is unchanged). In the 6820/6824
				// shape the shader reads SRT through bound buffers, so
				// required > 0 in practice. When total > 1 the P9 breadth
				// fallback governs instead (may block; env0 escape).
				fb3c_cpu_args_no_evidence = true; // FB3C-P11
				static std::atomic<uint64_t> fb3c_no_evidence_logged {0}; // FB3C-P11
				if (fb3c_no_evidence_logged.fetch_add(1, std::memory_order_relaxed) == 0) { // FB3C-P11
					LOGF("[fb3c-freshness] no-evidence-ranges shader=0x%016llx tick=%llu cpu_args=1 " // FB3C-P11
					     "(no bound read ranges besides the host-written args range; freshness arm passes, dep gate unchanged)\n", // FB3C-P11
					     static_cast<unsigned long long>(program.shader_hash), // FB3C-P11
					     static_cast<unsigned long long>(m_context.GetCommandScheduler().CurrentTick())); // FB3C-P11
				} // FB3C-P11
			} // FB3C-P11
		} // FB3C-P5
		if (m_context.GetPipelineCache().SkippedProducerIntersects(consumer_ranges)) {
			// DEFER3-FIX2 (MAJOR-2b): own-key invalidation immediately before
			// the taint registration (this dispatch's outputs are now
			// skipped/tainted, so any prior confirmation of its key is stale).
			DeferredKeyInvalidate(DeferredReplayStats(), program.shader_hash,
			                      input_info.stage.module->id); // DEFER3-FIX2 (MAJOR-2b)
			m_context.GetPipelineCache().NoteProducerSkipped(
			    consumer_ranges, program.shader_hash, input_info.stage.module->id);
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
		// FB3C-P5: freshness-positive release, mirroring DispatchIndirectThreads
		// (FB3C-P1..P4). The decision is evaluated HERE, at the classic dep gate,
		// so the only GPU recording withheld is the dispatchIndirect itself
		// (else-branch op-ts pair + dispatchIndirect below). The clamp pass
		// inside RecordIndirectDispatchArgs above already recorded in both
		// branches (classic behavior, preserved): it is a single-workgroup
		// fixed-offset SSBO read writing scratch only (IndirectThreadPass::
		// Record dispatch(1,1,1) with push.local_size 1,1,1) -- it cannot
		// pointer-chase args contents and writes nothing guest-visible when
		// the dispatch is withheld, so withholding it is not required for
		// wedge safety (the guest shader's loop over unwritten producer data
		// is the wedge, exactly as in Threads). Moving the gate ahead of the
		// clamp/bind/barrier recording (and its tail: breadcrumbs, counters,
		// ResetBindings) would change the classic dep-block path's recorded
		// stream -- rejected (FB3C-P5): gate-first vs gate-at-dispatch is
		// recording-identical, not execution-identical, and only the latter
		// preserves legacy behavior.
		// FB3C-P5 (FB3C-P4 MINOR-1 shape): fb3c_gate_armed is env-armed AND
		// (registry-active at snapshot OR the FB3C-P8 armed latch is fresh).
		// FB3C-P11: cpu_args no longer disarms -- its args range is excluded
		// from the evidence requirement at the snapshot instead, so the gate
		// still covers the bound buffer ranges the shader reads through BDA.
		// When false (env0, registry inactive and latch stale at snapshot) no
		// freshness release/block can fire, so restore HEAD
		// behavior exactly: recompute the gate ranges HERE (ConsumerRangesOf
		// with the args range appended, as HEAD) instead of using the
		// snapshot for the dep test -- the bind/DMA preparation between
		// snapshot and gate can change ConsumerRangesOf's result, and HEAD's
		// gate-time recompute observed that delta. The recomputed span is
		// copied straight into the owned snapshot vector before any other
		// ConsumerRangesOf call can refresh the thread_local. When armed the
		// snapshot is kept, so dep test + keys stay consistent with the ranges
		// the tick evidence was computed over (FB3C-P3/P4 behavior).
		const bool fb3c_gate_armed = fb3c_freshness_armed && fb3c_gate_armed_snapshot; // FB3C-P8: registry-now OR latch-fresh; FB3C-P11: cpu_args included
		if (!fb3c_gate_armed) { // FB3C-P5: legacy mode -> gate-time recompute (HEAD)
			const auto fb3c_recomputed_ranges = ConsumerRangesOf(m_context, input_info.stage, *descriptor_stage, args_addr,
			                                                     sizeof(vk::DispatchIndirectCommand)); // FB3C-P5
			fb3c_consumer_ranges_snapshot.assign(fb3c_recomputed_ranges.begin(), // FB3C-P5
			                                     fb3c_recomputed_ranges.end()); // FB3C-P5
		} // FB3C-P5
		const bool dep_blocked_indirect = m_context.GetPipelineCache().SkippedProducerIntersects(
		    fb3c_consumer_ranges_snapshot); // FB3C-P5: snapshot (armed) / HEAD recompute (disarmed)
		// FB3C-P5: (a) non-intersecting dispatches need a proven GPU-write tick
		// over the snapshot ranges within the freshness window (the 6799
		// disease: drift/non-intersection release with unwritten args data);
		// (b) dep-blocked dispatches release only when every OTHER intersecting
		// skipped-producer key is replay-confirmed AND the pass-equivalent
		// guards hold (FB3C-P3/P4 shapes, own key = this shader/module):
		// no producer-kind retained record for any intersecting key incl. own,
		// no any-kind retained record for ANY intersecting key, no any-kind
		// retained record for the own key. Own key is excluded from the
		// CONFIRMED test only (the taint registration above re-registered this
		// dispatch's ranges under its own key and invalidated it).
		bool fb3c_tick_evidence         = false; // FB3C-P5
		bool fb3c_confirmed_evidence    = false; // FB3C-P5
		bool fb3c_freshness_blocked     = false; // FB3C-P5
		bool fb3c_dep_confirmed_release = false; // FB3C-P5
		if (fb3c_gate_armed) { // FB3C-P5
			if (!dep_blocked_indirect) { // FB3C-P5: tick-evidence arm (proven domain)
				const auto fb3c_now = m_context.GetCommandScheduler().CurrentTick(); // FB3C-P5
				fb3c_tick_evidence = fb3c_cpu_args_no_evidence || // FB3C-P11: no required read range -> legacy pass (logged once)
				                     (fb3c_writer_tick != 0 && fb3c_writer_tick <= fb3c_now && // FB3C-P5
				                      fb3c_now - fb3c_writer_tick <= Fb3cFreshnessWindowTicks()); // FB3C-P5
				fb3c_freshness_blocked = !fb3c_tick_evidence; // FB3C-P5
			} else { // FB3C-P5: confirmed arm -- dep-blocked but all other keys confirmed
				const auto fb3c_keys = m_context.GetPipelineCache().SkippedProducerKeysIntersecting( // FB3C-P5
				    fb3c_consumer_ranges_snapshot); // FB3C-P5
				const std::pair<uint64_t, uint64_t> fb3c_own_key {program.shader_hash, // FB3C-P5
				                                                  input_info.stage.module->id}; // FB3C-P5
				const bool fb3c_has_other_key = std::ranges::any_of(fb3c_keys, [&](const auto& key) { // FB3C-P5
					return key != fb3c_own_key; // FB3C-P5
				}); // FB3C-P5
				const bool fb3c_no_producer_record_for_keys = // FB3C-P5 (FB3C-P3 MAJOR-1a shape)
				    std::ranges::all_of(fb3c_keys, [&](const auto& key) { // FB3C-P5
					    return std::ranges::none_of(m_retained_dispatches, [&](const auto& entry) { // FB3C-P5
						    // FB3C-P5: local copy of the pass is_producer kind test (3 producer kinds)
						    const bool fb3c_is_producer =
						        entry.kind == RetainedDispatchKind::ProducerDirect || // FB3C-P5
						        entry.kind == RetainedDispatchKind::ProducerIndirectThreads || // FB3C-P5
						        entry.kind == RetainedDispatchKind::ProducerIndirect; // FB3C-P5
						    return fb3c_is_producer && entry.shader_hash == key.first && // FB3C-P5
						           entry.module_id == key.second; // FB3C-P5
					    }); // FB3C-P5
				    }); // FB3C-P5
				const bool fb3c_no_record_for_all_keys_any_kind = // FB3C-P5 (FB3C-P4 MAJOR-1 shape)
				    std::ranges::all_of(fb3c_keys, [&](const auto& key) { // FB3C-P5
					    return std::ranges::none_of(m_retained_dispatches, [&](const auto& entry) { // FB3C-P5
						    return entry.shader_hash == key.first && // FB3C-P5: any kind (no kind test)
						           entry.module_id == key.second; // FB3C-P5
					    }); // FB3C-P5
				    }); // FB3C-P5
				const bool fb3c_no_record_for_own_key = // FB3C-P5 (FB3C-P3 MAJOR-1b shape; unconditional own-key scan)
				    std::ranges::none_of(m_retained_dispatches, [&](const auto& entry) { // FB3C-P5
					    return entry.shader_hash == fb3c_own_key.first && // FB3C-P5: any kind
					           entry.module_id == fb3c_own_key.second; // FB3C-P5
				    }); // FB3C-P5
				fb3c_confirmed_evidence = fb3c_has_other_key && std::ranges::all_of(fb3c_keys, [&](const auto& key) { // FB3C-P5
					return key == fb3c_own_key || // FB3C-P5: self-exclusion (confirmed test only; guards above cover own key)
					       DeferredKeyConfirmed(DeferredReplayStats(), key.first, key.second); // FB3C-P5
				}) && fb3c_no_producer_record_for_keys && fb3c_no_record_for_all_keys_any_kind && // FB3C-P5
				    fb3c_no_record_for_own_key; // FB3C-P5
				fb3c_dep_confirmed_release = fb3c_confirmed_evidence; // FB3C-P5
			} // FB3C-P5
		} // FB3C-P5
		// FB3C-P5: disarmed -> fb3c_blocked_indirect == dep_blocked_indirect
		// (HEAD byte-identical); armed+dep-blocked -> confirmed arm decides;
		// armed+non-intersecting -> tick arm decides.
		const bool fb3c_blocked_indirect = fb3c_gate_armed // FB3C-P5
		    ? (dep_blocked_indirect ? !fb3c_dep_confirmed_release : fb3c_freshness_blocked) // FB3C-P5
		    : dep_blocked_indirect; // FB3C-P5
		if (fb3c_blocked_indirect) { // FB3C-P5
			// DEFER-REPLAY: consumer capture at the dep-block drop site
			// (rt_pass 0 only; snapshot/input_info as producer captures).
			// DEFER1-FIX (M3): same thread_groups sentinel as the
			// ProducerIndirect site -- GPU-args {0,0,0} = grid in guest
			// args buffer at args_addr, re-read at replay, never trusted.
			// DEFER1-FIX2 (MINOR-5): GPU-args arm is the literal
			// std::array<uint32_t,3>{} ({0,0,0} sentinel: grid in guest
			// args buffer); cpu_args arm keeps the real args.xyz.
			// FB3C-P5: freshness-only blocks are NOT retained (guarded on
			// dep_blocked_indirect): an empty blocked_by could read as
			// vacuously ready on the replay path, which executes without
			// this gate (FB3C-P1/P2 rationale). Guest re-issue next tick
			// re-evaluates both arms. A dep-blocked dispatch released by the
			// confirmed arm never reaches this branch (it executes below).
			if (dep_blocked_indirect && rt_pass == 0 &&
			    DeferredReplayCaptureEnabledFor(RetainedDispatchKind::ConsumerIndirect)) { // FB3C-P5: dep_blocked guard
				const auto dep_ranges = ConsumerRangesOf(m_context, input_info.stage, *descriptor_stage, args_addr,
				                                         sizeof(vk::DispatchIndirectCommand));
				const auto blocked_by =
				    m_context.GetPipelineCache().SkippedProducerKeysIntersecting(dep_ranges);
				MaybeRetainDispatch(
				    m_retained_dispatches, RetainedDispatchKind::ConsumerIndirect, input_info, cs_regs,
				    cpu_args ? std::array<uint32_t, 3> {args.x, args.y, args.z}
				             : std::array<uint32_t, 3> {}, // DEFER1-FIX2 (MINOR-5)
				    mode, args_addr, cpu_args, args, fell_back, dep_ranges, blocked_by,
				    m_context.GetCommandScheduler().CurrentTick(),
				    static_cast<uint64_t>(m_context.GetGpu().GetFrameNum()));
			}
			if (fb3c_freshness_blocked && !dep_blocked_indirect) { // FB3C-P5
				static std::atomic<uint64_t> fb3c_blocked_logged {0}; // FB3C-P5
				const auto                   n = fb3c_blocked_logged.fetch_add(1, std::memory_order_relaxed) + 1; // FB3C-P5
				if (n <= 16) { // FB3C-P5
					LOGF("[fb3c-freshness] blocked-indirect shader=0x%016llx tick=%llu writer_tick=%llu window=%llu " // FB3C-P5
					     "reason=producer-unwritten (no execution-proven gpu-write evidence for this allocation) %s\n", // FB3C-P5; FB3C-P9: per-range audit
					     static_cast<unsigned long long>(program.shader_hash), // FB3C-P5
					     static_cast<unsigned long long>(m_context.GetCommandScheduler().CurrentTick()), // FB3C-P5
					     static_cast<unsigned long long>(fb3c_writer_tick), // FB3C-P5
					     static_cast<unsigned long long>(Fb3cFreshnessWindowTicks()), // FB3C-P5
					     Fb3cRangeEvidenceText(fb3c_range_evidence).c_str()); // FB3C-P9
				} // FB3C-P5
			} // FB3C-P5
			LOGF("GPU: skipped indirect dispatch shader 0x%016llx (dependency-blocked: producer "
			     "skipped, stale/unwritten args?)\n",
			     static_cast<unsigned long long>(program.shader_hash));
			Common::SkipLog::Lost(Common::SkipLog::Kind::Dispatch, Common::SkipLog::Cause::NoPipeline,
			                      program.shader_hash);
		} else {
			// DEFER3-FIX (M1): guest-execute else-branch, rt_pass 0 only
			// (check passes 1-6 never drop; their captures are likewise
			// gated rt_pass==0 above). A live execution of this consumer
			// supersedes an identical retained ConsumerIndirect record,
			// mirroring the producer placement after resolve and
			// before/at the live dispatchIndirect below. Groups mirror
			// the capture arms: cpu_args keeps args.xyz, GPU-args is the
			// literal std::array<uint32_t,3>{} sentinel.
			if (fb3c_gate_armed && (fb3c_tick_evidence || fb3c_confirmed_evidence)) { // FB3C-P5
				static std::atomic<uint64_t> fb3c_released_logged {0}; // FB3C-P5
				const auto                   n = fb3c_released_logged.fetch_add(1, std::memory_order_relaxed) + 1; // FB3C-P5
				if (n <= 16) { // FB3C-P5
					LOGF("[fb3c-freshness] released-evidence-indirect shader=0x%016llx tick=%llu writer_tick=%llu " // FB3C-P5
					     "confirmed=%d uploads_allowed=%d (positive proven writer evidence under live skipped-producer registry) %s\n", // FB3C-P5; FB3C-P8: query provenance marker; FB3C-P9: per-range audit
					     static_cast<unsigned long long>(program.shader_hash), // FB3C-P5
					     static_cast<unsigned long long>(m_context.GetCommandScheduler().CurrentTick()), // FB3C-P5
					     static_cast<unsigned long long>(fb3c_writer_tick), // FB3C-P5
					     fb3c_confirmed_evidence ? 1 : 0, // FB3C-P5
					     fb3c_evidence_uploads_allowed ? 1 : 0, // FB3C-P8
					     Fb3cRangeEvidenceText(fb3c_range_evidence).c_str()); // FB3C-P9
				} // FB3C-P5
			} // FB3C-P5
			if (rt_pass == 0 && DeferredReplayEnabled() && DeferredReplayBudget() > 0 &&
			    !m_retained_dispatches.empty()) { // DEFER3-FIX (M1)
				DeferredReplayLiveMatchDrop(
				    RetainedDispatchKind::ConsumerIndirect, input_info, cs_regs, mode, args_addr, cpu_args, args,
				    cpu_args ? std::array<uint32_t, 3> {args.x, args.y, args.z}
				             : std::array<uint32_t, 3> {}); // DEFER3-FIX (M1)
			}
			const auto op_ts_pair = OpTimestamps::Alloc(m_context.GetGraphics(), "dispatch-indirect",
		                                              program.shader_hash,
		                                              m_context.GetCommandScheduler().CurrentTick(),
		                                              cpu_args ? args.x : 0u, cpu_args ? args.y : 0u,
		                                              cpu_args ? args.z : 0u);
			OpTimestamps::Stamp(CommandRecorder {vk_buffer}, op_ts_pair, false);
			vk_buffer.dispatchIndirect(dispatch_buffer, dispatch_offset);
			if (rt_pass == 0) m_context.GetCommandScheduler().NotePm4Dispatch(); // PM4-D2B (PM4-D2): check passes never count; sampled dispatches count 0 (PM4_COUNTERS §7.5 D2)
			// PROVEN-BY-EXEC: SUCCESS tail -- this else-branch is the
			// guest-execute arm (fb3c_blocked_indirect false: dep-blocked
			// and freshness-blocked attempts branch above and stamp
			// nothing; the DispatchGuard/clamp record inside
			// RecordIndirectDispatchArgs is NOT stamped). The cpu_args
			// Fits conjunct mirrors RecordIndirectDispatchArgs' refusal
			// exactly: a guard-refused dispatch records a substituted
			// ZERO command (a no-op) and must stamp nothing. rt_pass==0
			// mirrors NotePm4Dispatch above; check passes stamp nothing.
			if (rt_pass == 0 && (!cpu_args || DispatchGuard::Fits(args.x, args.y, args.z, // PROVEN-BY-EXEC
			                                                      SafeWorkGroups(m_context.GetGraphics())))) { // PROVEN-BY-EXEC
				NoteProvenWrittenBuffers(m_context.GetBufferCache(), bindings, program); // PROVEN-BY-EXEC
			} // PROVEN-BY-EXEC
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
	// ACCEL-DEP (DEP-CONTRACT): thin-resolved success returns before the
	// record lambda's FB3C gate, and TryThinResolvedDispatch's own
	// decline (renderThin.cpp:913) is registry-intersection only -- the
	// legacy non-intersection release (run 6798 drift). While the
	// registry is live, require snapshot-decoded proven-tick evidence
	// for every read range + the GPU args range (cpu_args args excluded,
	// FB3C-P11) BEFORE calling thin; on missing evidence decline to
	// record(input_info, 0) below, whose FB3C gate blocks or releases
	// on the same predicate. Decline never blocks the guest thread:
	// record() executes, retains (dep-blocked), or guest-reissues.
	bool accel_dep_thin_declined = false; // ACCEL-DEP
	if (Fb3cFreshnessReleaseEnabled() && // ACCEL-DEP
	    m_context.GetPipelineCache().HasLiveSkippedProducers() && // ACCEL-DEP
	    input_info.stage.module != nullptr && input_info.stage.resources != nullptr) { // ACCEL-DEP
		const auto accel_dep_evidence = AccelDepCollectSnapshotEvidence( // ACCEL-DEP
		    m_context.GetBufferCache(), input_info.stage.module->info, *input_info.stage.resources, // ACCEL-DEP
		    m_context.GetCommandScheduler().CurrentTick(), true, !cpu_args, args_addr); // ACCEL-DEP
		accel_dep_thin_declined = accel_dep_evidence.missing > 0; // ACCEL-DEP
		if (accel_dep_thin_declined) { // ACCEL-DEP
			static std::atomic<uint64_t> accel_dep_logged {0}; // ACCEL-DEP
			const auto                   n = accel_dep_logged.fetch_add(1, std::memory_order_relaxed) + 1; // ACCEL-DEP
			if (n <= 16) { // ACCEL-DEP: neighbor throttle (FB3C blocked lines)
				LOGF("[accel-dep] thin-resolved-indirect declined shader=0x%016llx tick=%llu " // ACCEL-DEP
				     "reason=proven-tick-missing required=%u missing=%u first_missing=0x%016llx/%llu " // ACCEL-DEP
				     "(falling through to FB3C-gated record path)\n", // ACCEL-DEP
				     static_cast<unsigned long long>(input_info.stage.module->info.shader_hash), // ACCEL-DEP
				     static_cast<unsigned long long>(m_context.GetCommandScheduler().CurrentTick()), // ACCEL-DEP
				     accel_dep_evidence.required, accel_dep_evidence.missing, // ACCEL-DEP
				     static_cast<unsigned long long>(accel_dep_evidence.first_missing_addr), // ACCEL-DEP
				     static_cast<unsigned long long>(accel_dep_evidence.first_missing_size)); // ACCEL-DEP
			} // ACCEL-DEP
		} // ACCEL-DEP
	} // ACCEL-DEP
	if (!accel_dep_thin_declined && // ACCEL-DEP
	    !Config::GraphicsDebugDumpEnabled() &&
	    TryThinResolvedDispatch(buffer, cs_regs, input_info, thin_groups, mode, async_compute, args_addr, cpu_args,
	                            args)) {
		// DEFER2-FIX (M3): thin-resolved indirect success supersedes an
		// identical retained record (idempotent vs the earlier live-match
		// drop; call arguments mirror it exactly, incl. live cs_regs).
		// DEFER3-FIX (M1(iii)): GPU-args arm is the capture literal
		// std::array<uint32_t,3>{}, mirroring the main live site above.
		if (DeferredReplayEnabled() && DeferredReplayBudget() > 0 && !m_retained_dispatches.empty()) {
			DeferredReplayLiveMatchDrop(
			    RetainedDispatchKind::ProducerIndirect, input_info, cs_regs, mode, args_addr, cpu_args, args,
			    cpu_args ? std::array<uint32_t, 3> {args.x, args.y, args.z}
			             : std::array<uint32_t, 3> {}); // DEFER3-FIX (M1(iii))
			// DEFER3-FIX2 (MINOR-4): thin-resolved success likewise
			// supersedes an identical retained ConsumerIndirect record;
			// groups mirror the ConsumerIndirect capture arms exactly
			// (cpu_args keeps args.xyz, GPU-args is the literal
			// std::array<uint32_t,3>{} sentinel), mirroring the producer
			// call at this site / the consumer guest-execute drop above.
			DeferredReplayLiveMatchDrop(
			    RetainedDispatchKind::ConsumerIndirect, input_info, cs_regs, mode, args_addr, cpu_args, args,
			    cpu_args ? std::array<uint32_t, 3> {args.x, args.y, args.z}
			             : std::array<uint32_t, 3> {}); // DEFER3-FIX2 (MINOR-4)
		}
		return;
	}
	record(input_info, 0);
}

// DEFER-REPLAY2 (step 2, PRODUCER-ONLY EXECUTION): replay validation.
// Any failure here is a validation-type failure (caller DROPs the
// record, counted); pipeline absence is probed by the caller before
// this runs (requeue path). RuntimeTablesFit is intentionally NOT
// pre-checked here -- it is the tail's own gate (see tails).
// DEFER2-FIX (B1/B2/M6/M7): extended below -- cpu_args live freshness +
// word equality + DispatchGuard fit, EVERY stored dep_range plus written
// storage images and image_table slots, positional CoversMeta matching
// with a buffer-count equality gate, and LDS/shared-size pre-checks
// mirroring the Bind*SharedMemory EXIT_IF conditions the tails would
// otherwise hit. Residual (documented, not pre-checkable here): other
// tail helpers (FindBuffers/Rebind*/Prepare*) can still EXIT_IF on a
// malformed retained snapshot; RecordIndirectDispatchArgs' GPU-branch
// scratch StreamUpload EXIT_IF likewise has no dry probe. The cpu_args
// refused-upload branch is unreachable after the Fits pre-check (M8).
static bool DeferredReplayValidateRecord(RenderContext& context, const RetainedDispatch& record) {
	if (record.module == nullptr || record.input_info.stage.module == nullptr ||
	    record.input_info.stage.resources == nullptr || record.snapshot == nullptr) { // DEFER1-FIX (B1)
		return false;
	}
	// DEFER-REPLAY3: consumer indirect kinds share the producer checks
	// (same tails read args_addr live / captured cpu words).
	const bool indirect = record.kind == RetainedDispatchKind::ProducerIndirectThreads ||
	                      record.kind == RetainedDispatchKind::ProducerIndirect ||
	                      record.kind == RetainedDispatchKind::ConsumerIndirectThreads ||
	                      record.kind == RetainedDispatchKind::ConsumerIndirect; // DEFER-REPLAY3
	if (indirect && (record.args_addr == 0 || (record.args_addr & 3u) != 0 ||
	                 !GuestRange {record.args_addr, 12}.Valid())) {
		return false;
	}
	const auto& snapshot    = *record.snapshot; // DEFER1-FIX (B1)
	const auto& module_info = record.module->info.info;
	// DEFER2-FIX (M6/M7): positional buffer matching (below and in the
	// tails, snapshot.buffers[i] pairs with module_info.buffers[i]) is
	// only sound when the counts agree; a mismatch means the retained
	// snapshot does not describe this module -- drop.
	if (module_info.buffers.size() != snapshot.buffers.size()) return false;
	// DEFER2-FIX2 (B2/M6): mirror the buffers equality gate for images --
	// positional image pairing (the written-storage-image loop below and
	// the tails) is only sound when the counts agree.
	if (module_info.images.size() != snapshot.images.size()) return false;
	const bool indirect_words = record.kind == RetainedDispatchKind::ProducerIndirect ||
	                            record.kind == RetainedDispatchKind::ConsumerIndirect; // DEFER2-FIX (B1)
	// DEFER2-FIX (B1/M8): cpu_args replay must never dispatchIndirect
	// from the live guest range unchecked (that is what
	// RecordIndirectDispatchArgs does live after its freshness checks:
	// ObtainRange(args_addr) becomes the dispatch buffer). Mirror the
	// EXACT live predicate from DispatchIndirect (all four conjuncts,
	// including the TextureCache GPU-modified check), then require the
	// live words to equal the captured words and to pass the same
	// DispatchGuard bound the live record path substitutes zero for
	// (Fits failure there would silently dispatch nothing and count as
	// success here -- M8). A zero axis mirrors live's early return (no
	// dispatch, so no such record can have been captured). No upload
	// plumbing is invented: live itself dispatches from the guest range
	// once these checks pass, and validation runs immediately before
	// the tail on this thread, so equality holds at dispatch time.
	// Any failure is a validation drop, never a requeue.
	if (indirect_words && record.cpu_args) {
		vk::DispatchIndirectCommand live_args {};
		const bool                  fresh =
		    !context.GetCommandScheduler().HasPendingGuestOperations(record.args_addr, sizeof(live_args)) &&
		    !context.GetBufferCache().HasGpuDirtyBytes(record.args_addr, sizeof(live_args)) &&
		    !context.GetTextureCache().IsRegionGpuModified(record.args_addr, sizeof(live_args)) &&
		    LibKernel::Memory::TryReadBacking(record.args_addr, &live_args, sizeof(live_args));
		if (!fresh) return false;
		if (live_args.x != record.cpu_args_words.x || live_args.y != record.cpu_args_words.y ||
		    live_args.z != record.cpu_args_words.z) {
			return false;
		}
		if (record.cpu_args_words.x == 0 || record.cpu_args_words.y == 0 || record.cpu_args_words.z == 0) {
			return false;
		}
		if (!DispatchGuard::Fits(record.cpu_args_words.x, record.cpu_args_words.y, record.cpu_args_words.z,
		                         SafeWorkGroups(context.GetGraphics()))) {
			return false;
		}
	}
	// DEFER2-FIX (M7): LDS/shared-size pre-checks with the tails' exact
	// EXIT_IF limits. Direct and cpu_args Indirect tails call
	// BindSharedMemory (counts clamped to DeviceWorkGroups there; for
	// cpu_args Indirect the counts are the captured words, set by the
	// tail before the call); IndirectThreads and GPU-args Indirect
	// tails call BindIndirectSharedMemory (per-thread LDS only).
	if (record.input_info.stage.module->info.bindings.descriptor_counts[
	        static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::SharedMemory)] != 0) {
		auto&      storage = context.GetBufferCache().GetUtilityBuffer(MemoryUsage::DeviceLocal);
		const auto limit   = std::min<uint64_t>(
            storage.Size(), context.GetGraphics().GetPhysicalDeviceProperties().limits.maxStorageBufferRange);
		const bool indirect_threads = record.kind == RetainedDispatchKind::ProducerIndirectThreads ||
		                              record.kind == RetainedDispatchKind::ConsumerIndirectThreads; // DEFER2-FIX (M7)
		const bool indirect_gpu     = indirect_words && !record.cpu_args; // DEFER2-FIX (M7)
		if (indirect_threads || indirect_gpu) {
			const uint64_t bytes = uint64_t {record.input_info.lds_size_dwords} * sizeof(uint32_t);
			if (bytes == 0 || bytes > limit) return false; // BindIndirectSharedMemory EXIT_IF
		} else {
			std::array<uint32_t, 3> counts {record.input_info.workgroup_counts[0],
			                                record.input_info.workgroup_counts[1],
			                                record.input_info.workgroup_counts[2]}; // BUILD-FIX-3: C array uint32_t[3] has no conversion to std::array
			if (indirect_words) { // cpu_args: tail overwrites counts with captured words
				counts = {record.cpu_args_words.x, record.cpu_args_words.y, record.cpu_args_words.z};
			}
			const auto groups = DeviceWorkGroups(context.GetGraphics());
			for (uint32_t axis = 0; axis < 3u; ++axis) counts[axis] = std::min(counts[axis], groups[axis]);
			if (std::ranges::find(counts, 0u) == std::end(counts)) {
				uint64_t size = uint64_t {record.input_info.lds_size_dwords} * sizeof(uint32_t);
				if (size == 0 || size > limit) return false; // BindSharedMemory EXIT_IF
				for (const auto count: counts) {
					if (size > limit / count) return false; // BindSharedMemory EXIT_IF
					size *= count;
				}
			}
			// Any zero count: BindSharedMemory binds the 4-byte fallback and
			// cannot EXIT -- mirrored by not failing here.
		}
	}
	// DEFER2-FIX (B2): EVERY stored dep_range (buffers + DMA windows +
	// extended ranges as captured) must be a valid guest range, and
	// every distinct base must be readable for min(size,12) bytes.
	{
		std::vector<std::pair<uint64_t, uint64_t>> probed; // (base, probe length)
		for (const auto& [first, last]: record.dep_ranges) {
			if (last == 0) continue;
			if (!GuestRange {first, last}.Valid()) return false;
			const auto probe_len = std::min<uint64_t>(last, 12);
			auto       found     = std::ranges::find_if(probed, [first](const auto& entry) {
                return entry.first == first;
            });
			if (found != probed.end()) {
				found->second = std::max(found->second, probe_len);
			} else {
				probed.emplace_back(first, probe_len);
			}
		}
		for (const auto& [base, probe_len]: probed) {
			std::array<uint8_t, 12> probe {};
			if (!LibKernel::Memory::TryReadBacking(base, probe.data(), probe_len)) return false;
		}
	}
	auto&       texture_cache  = context.GetTextureCache();
	bool        probed_primary = false;
	for (size_t index = 0; index < snapshot.buffers.size(); ++index) {
		const auto& value = snapshot.buffers[index];
		// Mirror ProducerRangesOfStage: short descriptors carry no range.
		if (value.dword_count < 4u) continue;
		const auto descriptor = DecodeNativeDescriptor<ShaderBufferResource>(value);
		const auto base       = descriptor.Base48();
		const auto size       = descriptor.GetSize();
		if (base == 0 || size == 0) continue;
		if (!GuestRange {base, size}.Valid()) return false;
		// TextureCache::CoversMeta decline check (renderThin pattern:
		// written buffers only; reachable via m_context.GetTextureCache()).
		// DEFER2-FIX (M6): positional match module_info.buffers[index]
		// (count equality gated above), NOT descriptor_index -- the
		// descriptor_index of a later resource must not mark this slot.
		const bool written = module_info.buffers[index].written; // DEFER2-FIX (M6)
		if (written && texture_cache.CoversMeta(base, size)) return false;
		// Primary-descriptor probe: first decoded nonzero buffer base.
		if (!probed_primary) {
			probed_primary = true;
			std::array<uint8_t, 12> probe {};
			const auto              probe_bytes = std::min<uint64_t>(size, 12);
			if (!LibKernel::Memory::TryReadBacking(base, probe.data(), probe_bytes)) return false;
		}
	}
	// DEFER2-FIX (B2): decoded written storage images (positional
	// pairing as elsewhere, e.g. DispatchDirect's texture log). Heap /
	// table images have no direct snapshot image to decode -- their
	// storage comes through image_tables slots, validated below. Skip
	// rules mirror the buffer loop: short descriptors (<8 dwords for a
	// texture) carry no decodable range; a null base carries none.
	{
		const auto image_count = std::min(module_info.images.size(), snapshot.images.size());
		for (size_t index = 0; index < image_count; ++index) {
			const auto& image = module_info.images[index];
			if (!image.written || image.resource_class != ShaderRecompiler::IR::ImageResourceClass::Storage) {
				continue;
			}
			if (image.heap || image.table != ShaderRecompiler::IR::ImageResource::NoImageTable) continue;
			const auto& value = snapshot.images[index];
			if (value.dword_count < 8u) continue;
			const auto descriptor = DecodeNativeDescriptor<ShaderTextureResource>(value);
			const auto base       = descriptor.Base40();
			if (base == 0) continue;
			if (!GuestRange {base, 12}.Valid()) return false;
			std::array<uint8_t, 12> probe {};
			if (!LibKernel::Memory::TryReadBacking(base, probe.data(), probe.size())) return false;
		}
	}
	// DEFER2-FIX (B2): image_tables -- the table range itself plus every
	// decodable slot base (same short/null skip rules as above).
	for (const auto& table: snapshot.image_tables) {
		if (table == nullptr) continue;
		if (table->size != 0) {
			if (!GuestRange {table->base, table->size}.Valid()) return false;
			std::array<uint8_t, 12> probe {};
			const auto              probe_len = std::min<uint64_t>(table->size, 12);
			if (!LibKernel::Memory::TryReadBacking(table->base, probe.data(), probe_len)) return false;
		}
		for (const auto& slot: table->slots) {
			if (slot.dword_count < 8u) continue;
			const auto descriptor = DecodeNativeDescriptor<ShaderTextureResource>(slot);
			const auto base       = descriptor.Base40();
			if (base == 0) continue;
			if (!GuestRange {base, 12}.Valid()) return false;
			std::array<uint8_t, 12> probe {};
			if (!LibKernel::Memory::TryReadBacking(base, probe.data(), probe.size())) return false;
		}
	}
	// GPU-args indirect producers read args live from the guest buffer
	// (never captured cpu words); the 12B backing probe is required
	// before replay. CPU-args records are freshness- and equality-
	// checked above (DEFER2-FIX (B1)) instead of probed here.
	if (record.kind == RetainedDispatchKind::ProducerIndirectThreads ||
	    record.kind == RetainedDispatchKind::ConsumerIndirectThreads || // DEFER-REPLAY3
	    ((record.kind == RetainedDispatchKind::ProducerIndirect ||
	      record.kind == RetainedDispatchKind::ConsumerIndirect) &&     // DEFER-REPLAY3
	     !record.cpu_args)) {
		std::array<uint8_t, 12> probe {};
		if (!LibKernel::Memory::TryReadBacking(record.args_addr, probe.data(), probe.size())) return false;
	}
	return true;
}

// DEFER-REPLAY2: ProducerDirect replay tail. Mirrors the essential
// DispatchDirect record-lambda (rt_pass==0) sequence with captured
// cs_regs/thread_groups/input_info. Skipped vs live (guest shader must
// run): TryThin*/LearnThinDispatch, prefix-scan/argsgen/ENC-token
// native replacement, check passes (rt/split/generic), frame-capture
// emission, taint + buffer-watch notes, meta/fill consumption.
bool RenderExecutor::DeferredReplayRecordDirect(CommandBuffer& buffer, RetainedDispatch& record,
                                                  PipelineCache::Pipeline& pipeline) {
	if (record.input_info.stage.module == nullptr || record.input_info.stage.resources == nullptr ||
	    record.snapshot == nullptr) return false; // DEFER1-FIX (B1)
	ShaderComputeInputInfo input_info = record.input_info;
	input_info.stage.resources        = record.snapshot.get(); // DEFER1-FIX (B1)
	const auto& program               = input_info.stage.module->info;
	const auto& cs_regs               = record.cs_regs;
	const uint32_t          thread_group_x = record.thread_groups[0];
	const uint32_t          thread_group_y = record.thread_groups[1];
	const uint32_t          thread_group_z = record.thread_groups[2];
	const bool              use_thread_dimensions = input_info.dispatch_thread_dimensions;
	buffer.EndRendering();
	Common::SkipLog::Request(0);
	if (!RuntimeTablesFit(input_info.stage)) return false;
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
	RebindBuffers(bindings, invocations_x, &reach_dispatch);
	m_context.GetOcclusionQueries().WriteForReaders();
	const auto vk_buffer = buffer.Handle();
	(void)PrepareNativeRayTracing(m_context, vk_buffer, cs_regs, bindings, false, !record.fell_back);
	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline, std::span {&descriptor_stage, 1u});
#if defined(ANYPS5_KYTY)
	m_context.GetCommandScheduler().GetMasterSemaphore().NoteWork(m_context.GetCommandScheduler().CurrentTick(),
	                                                              program.shader_hash);
#endif
	const bool has_storage_writes = HasStorageWrites(input_info, bindings, indirect_writes);
	m_dispatch_chained            = false; // DEFER-REPLAY2: reset before each record
	const bool chained            = std::exchange(m_dispatch_chained, false) && m_deferred_barrier;
	if (has_storage_writes && !chained) {
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	}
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
	if ((record.mode & DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE) != 0 && program.info.uses_gds &&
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
	// PROVEN-BY-EXEC: replay SUCCESS tail -- this replay record function
	// records the guest dispatch itself (both arms above dispatch), so a
	// completed replay is execution-proven exactly like the live
	// DispatchDirect tail. All failure exits (null snapshot/module,
	// RuntimeTablesFit) return false before this point and stamp
	// nothing. Included deliberately: replay executes the producer
	// work consumers wait on.
	NoteProvenWrittenBuffers(m_context.GetBufferCache(), bindings, program); // PROVEN-BY-EXEC
	OpTimestamps::Stamp(vk_buffer, op_ts_pair, true);
	m_context.GetCommandScheduler().NotePm4Dispatch();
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
	NoteLinkedDispatch(*input_info.stage.module, pipeline);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
	m_deferred_barrier       = true;
	m_deferred_barrier_queue = m_guest_queue;
	ResetBindings();
	return true;
}

// DEFER-REPLAY2: ProducerIndirectThreads replay tail. Mirrors the
// DispatchIndirectThreads essential sequence (clamp pass recorded
// before CommitBindings, dispatchIndirect on the scratch buffer).
// Skipped vs live: dependency-block gate, visibility native-replace
// (guest must run), taint + buffer-watch notes.
bool RenderExecutor::DeferredReplayRecordIndirectThreads(CommandBuffer& buffer, RetainedDispatch& record,
                                                           PipelineCache::Pipeline& pipeline) {
	if (record.input_info.stage.module == nullptr || record.input_info.stage.resources == nullptr ||
	    record.snapshot == nullptr) return false; // DEFER1-FIX (B1)
	ShaderComputeInputInfo input_info = record.input_info;
	input_info.stage.resources        = record.snapshot.get(); // DEFER1-FIX (B1)
	const auto& program               = input_info.stage.module->info;
	const auto& cs_regs               = record.cs_regs;
	buffer.EndRendering();
	Common::SkipLog::Request(0);
	if (!RuntimeTablesFit(input_info.stage)) return false;
	auto& bindings = ComputeBindings(input_info.stage);
	PrepareBindings(input_info.stage, bindings);
	PreparedBindings* descriptor_stage = &bindings;
	FindBuffers(std::span {&descriptor_stage, 1u});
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
	    m_context.GetBufferCache().ObtainRange(record.args_addr, ArgsSize, false);
	if (args_buffer == nullptr || (args_offset & 3u) != 0) { // live EXIT_IF; replay drops instead
		ResetBindings();
		return false;
	}
	const std::array<uint32_t, 8> scratch_init {};
	constexpr uint32_t            LimitIndex = 4;
	const auto [scratch_buffer, scratch_offset] =
	    m_context.GetBufferCache().StreamUpload(scratch_init.data(), sizeof(scratch_init), 256);
	if (scratch_buffer == nullptr) { // live EXIT_IF; replay drops instead
		ResetBindings();
		return false;
	}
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
	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline, std::span {&descriptor_stage, 1u});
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
		// DEFER-REPLAY2: dep-block gate + visibility native-replace
		// skipped (producer replay is the work the consumer waits on);
		// clamp pass above already recorded into scratch.
		vk_buffer.dispatchIndirect(scratch_buffer->Handle(), scratch_offset);
		m_context.GetCommandScheduler().NotePm4Dispatch();
		// PROVEN-BY-EXEC: replay SUCCESS tail (see
		// DeferredReplayRecordDirect). The clamp pass recorded above
		// into scratch is NOT stamped; failure exits return false
		// before this point.
		NoteProvenWrittenBuffers(m_context.GetBufferCache(), bindings, program); // PROVEN-BY-EXEC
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
	return true;
}

// DEFER-REPLAY2: ProducerIndirect replay tail. Mirrors the essential
// DispatchIndirect record-lambda (rt_pass==0) sequence with captured
// cpu_args_words (never re-read guest args for cpu_args records; GPU
// args are read live in-buffer by RecordIndirectDispatchArgs, as live).
// Skipped vs live: TryThin*/LearnThinDispatch, check passes,
// dep-block gate, taint + buffer-watch notes.
bool RenderExecutor::DeferredReplayRecordIndirect(CommandBuffer& buffer, RetainedDispatch& record,
                                                    PipelineCache::Pipeline& pipeline) {
	if (record.input_info.stage.module == nullptr || record.input_info.stage.resources == nullptr ||
	    record.snapshot == nullptr) return false; // DEFER1-FIX (B1)
	ShaderComputeInputInfo input_info = record.input_info;
	input_info.stage.resources        = record.snapshot.get(); // DEFER1-FIX (B1)
	const auto& program               = input_info.stage.module->info;
	const auto& cs_regs               = record.cs_regs;
	const uint64_t               args_addr = record.args_addr;
	const bool                 cpu_args  = record.cpu_args;
	const vk::DispatchIndirectCommand args = record.cpu_args_words;
	// DEFER2-FIX (M8): a DispatchGuard refusal in RecordIndirectDispatchArgs
	// substitutes a zero dispatch, which must never count as a successful
	// replay. Validation (B1) already Fits-checks captured cpu words; this
	// tail-local assert-equivalent makes refusal impossible even if the
	// tail is reached without validation, by dropping before any recording.
	if (cpu_args && !DispatchGuard::Fits(args.x, args.y, args.z, SafeWorkGroups(m_context.GetGraphics()))) {
		return false;
	}
	buffer.EndRendering();
	Common::SkipLog::Request(0);
	if (!RuntimeTablesFit(input_info.stage)) return false;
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
	(void)PrepareNativeRayTracing(m_context, buffer.Handle(), cs_regs, bindings, false, !record.fell_back);
	// DEFER2-FIX (M7): mirror the IndirectThreads tail's ObtainRange guard
	// (live EXIT_IFs become replay drops). RecordIndirectDispatchArgs
	// re-obtains the same range internally; with this probe green its
	// offset EXIT_IF cannot fire on this thread. Residual: its GPU-branch
	// scratch StreamUpload EXIT_IF has no dry probe (see validation
	// comment); the cpu_args refused-upload branch is unreachable (M8).
	{
		const auto [args_buffer, args_offset] = m_context.GetBufferCache().ObtainRange(
		    args_addr, sizeof(vk::DispatchIndirectCommand), false);
		if (args_buffer == nullptr || (args_offset & 3u) != 0) {
			ResetBindings();
			return false;
		}
	}
	vk::Buffer dispatch_buffer = nullptr;
	uint64_t   dispatch_offset = 0;
	RecordIndirectDispatchArgs(buffer, args_addr, cpu_args, args, shared_groups, program.shader_hash,
	                           dispatch_buffer, dispatch_offset);
	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline, std::span {&descriptor_stage, 1u});
#if defined(ANYPS5_KYTY)
	m_context.GetCommandScheduler().GetMasterSemaphore().NoteWork(m_context.GetCommandScheduler().CurrentTick(),
	                                                              program.shader_hash);
#endif
	const auto vk_buffer        = buffer.Handle();
	const bool has_storage_writes = HasStorageWrites(input_info, bindings, indirect_writes);
	m_dispatch_chained            = false; // DEFER-REPLAY2: reset before each record
	const bool chained            = std::exchange(m_dispatch_chained, false) && m_deferred_barrier;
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
	m_context.NoteFirstGuestCommand(true);
	// DEFER-REPLAY2: dep-block gate skipped (producer replay).
	const auto op_ts_pair = OpTimestamps::Alloc(m_context.GetGraphics(), "dispatch-indirect",
	                                          program.shader_hash,
	                                          m_context.GetCommandScheduler().CurrentTick(),
	                                          cpu_args ? args.x : 0u, cpu_args ? args.y : 0u,
	                                          cpu_args ? args.z : 0u);
	OpTimestamps::Stamp(CommandRecorder {vk_buffer}, op_ts_pair, false);
	vk_buffer.dispatchIndirect(dispatch_buffer, dispatch_offset);
	m_context.GetCommandScheduler().NotePm4Dispatch();
	// PROVEN-BY-EXEC: replay SUCCESS tail (see
	// DeferredReplayRecordDirect). The DispatchGuard refusal returns
	// false before RecordIndirectDispatchArgs (and the substituted
	// zero dispatch inside it is never reached for cpu_args records),
	// so only a real recorded dispatchIndirect stamps here.
	NoteProvenWrittenBuffers(m_context.GetBufferCache(), bindings, program); // PROVEN-BY-EXEC
	OpTimestamps::Stamp(CommandRecorder {vk_buffer}, op_ts_pair, true);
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
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
	m_deferred_barrier       = true;
	m_deferred_barrier_queue = m_guest_queue;
	ResetBindings();
	return true;
}

// DEFER-REPLAY2: live-match drop (see header decl). Erases retained
// producer records with the same (kind, hash, module, sig) as the
// triggering live dispatch; counted + throttled-logged.
// DEFER-REPLAY3: cs_regs is the live dispatch's register snapshot
// (DispatchDirect: cs_regs at the live-match site; DispatchIndirect-
// Threads/Indirect likewise, verified in scope at all three sites).
// DEFER3-FIX (M1): consumer kinds are now dropped here too (call sites in
// the DispatchIndirectThreads / DispatchIndirect guest-execute else
// branches). Span selection is per candidate (see below); (kind, hash,
// module) equality is still required before any sig is computed.
void RenderExecutor::DeferredReplayLiveMatchDrop(RetainedDispatchKind kind,
                                                 const ShaderComputeInputInfo& input_info,
                                                 const HW::ComputeShaderInfo& cs_regs, uint32_t mode, // DEFER-REPLAY3
                                                 uint64_t args_addr, bool cpu_args,
                                                 const vk::DispatchIndirectCommand& cpu_words,
                                                 const std::array<uint32_t, 3>& groups) {
	// DEFER-REPLAY2: cpu_args is part of the captured record but not of
	// sig (capture mixes cpu words directly); kept for call symmetry.
	(void)cpu_args;
	if (!DeferredReplayEnabled() || DeferredReplayBudget() == 0 || m_retained_dispatches.empty()) return;
	if (input_info.stage.module == nullptr || input_info.stage.resources == nullptr) return;
	const uint64_t shader_hash = input_info.stage.module->info.shader_hash;
	const uint64_t module_id   = input_info.stage.module->id;
	// DEFER1-FIX (M1): shared sig, recomputed per key-matching candidate.
	// DEFER-REPLAY3: cs_regs components (data_addr, user_sgpr, num_thread,
	// tg_size_en, sgpr words) are now passed genuinely live (the widened
	// parameter), as are the input_info-mirrored components
	// (threads_num/tg_size_en/workgroup_register); (kind, hash, module)
	// equality is still required before the sig is even computed.
	// DEFER3-FIX (M1): per-candidate span selection. Producer candidates:
	// dep_ranges recomputed live (genuine, as before) and blocked_by empty
	// (always empty at producer capture). Consumer candidates: the
	// CANDIDATE's own stored dep_ranges/blocked_by -- those are exactly
	// the spans mixed into its capture sig, and recomputing them live
	// would be wrong (blocked_by is a snapshot of the skipped-key
	// registry at capture and may since have shrunk; a live recompute
	// could never reproduce the capture sig). The live producer span is
	// computed only for producer calls, so a consumer call neither pays
	// it nor clobbers the thread_local ranges buffer. Span validity: no
	// Producer/ConsumerRangesOfStage call intervenes inside the loop;
	// consumer spans point into the candidate record and are consumed
	// synchronously by the sig mix before any erase in this iteration
	// (the record reference is reacquired every iteration).
	const bool call_is_consumer = kind == RetainedDispatchKind::ConsumerIndirectThreads ||
	                              kind == RetainedDispatchKind::ConsumerIndirect; // DEFER3-FIX (M1)
	const std::span<const std::pair<uint64_t, uint64_t>> producer_dep_ranges =
	    call_is_consumer ? std::span<const std::pair<uint64_t, uint64_t>> {}
	                     : ProducerRangesOfStage(m_context, input_info.stage); // DEFER3-FIX (M1)
	auto& counters = DeferredReplayStats();
	for (size_t index = 0; index < m_retained_dispatches.size();) {
		const RetainedDispatch& record = m_retained_dispatches[index];
		const bool              candidate_is_consumer =
		    record.kind == RetainedDispatchKind::ConsumerIndirectThreads ||
		    record.kind == RetainedDispatchKind::ConsumerIndirect; // DEFER3-FIX (M1)
		const uint64_t sig = (record.kind == kind && record.shader_hash == shader_hash &&
		                      record.module_id == module_id)
		                         ? DeferredReplayComputeSig(
		                               kind, shader_hash, module_id, *input_info.stage.resources, input_info,
		                               &cs_regs, groups, mode, args_addr, // DEFER-REPLAY3: live cs_regs
		                               cpu_words,
		                               candidate_is_consumer
		                                   ? std::span<const std::pair<uint64_t, uint64_t>> {record.dep_ranges.data(),
		                                                                                    record.dep_ranges.size()}
		                                   : producer_dep_ranges, // DEFER3-FIX (M1)
		                               candidate_is_consumer
		                                   ? std::span<const std::pair<uint64_t, uint64_t>> {record.blocked_by.data(),
		                                                                                    record.blocked_by.size()}
		                                   : std::span<const std::pair<uint64_t, uint64_t>> {}) // DEFER3-FIX (M1)
		                         : 0;
		if (record.kind == kind && record.shader_hash == shader_hash && record.module_id == module_id &&
		    record.sig_hash == sig) {
			const uint64_t seq       = record.seq;
			const uint64_t est_bytes = record.est_bytes;
			m_retained_dispatches.erase(m_retained_dispatches.begin() + static_cast<std::ptrdiff_t>(index));
			counters.bytes_live.fetch_sub(est_bytes, std::memory_order_relaxed);
			const uint64_t n = counters.live_match_dropped.fetch_add(1, std::memory_order_relaxed) + 1;
			if (n <= 16 || n % 64 == 0) {
				LOGF("[kyty-defer-replay] live-match-drop kind=%s shader=0x%016llx module=0x%016llx seq=%llu "
				     "sig=0x%016llx dropped=%llu live_records=%zu\n",
				     DeferredReplayKindName(kind), static_cast<unsigned long long>(shader_hash),
				     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
				     static_cast<unsigned long long>(sig), static_cast<unsigned long long>(n),
				     m_retained_dispatches.size());
			}
			continue;
		}
		++index;
	}
}

// DEFER2-FIX2 (M3): snapshot-less prefix variant of
// DeferredReplayLiveMatchDrop for the early-thin success sites, where
// the dispatch bypasses resolve (no input_info/snapshot, sig not
// computable) and the resolved hash/module are unavailable (the thin
// tables are opaque outside renderThin.cpp). Matches retained records
// by kind + guest shader data_addr (cs_regs stored on the record; the
// pre-resolve identity resolve keys the hash/module off) + mode +
// capture-equivalent groups (+ args_addr for indirect kinds). This is
// deliberately looser than the sig live-match (no snapshot/descriptor
// equality): a same-prefix retained record whose descriptors differed
// would be dropped without replay -- accepted per review to avoid
// double execution when the thin path already executed the dispatch;
// the sig path remains the precise drop everywhere resolve happened.
// Counted/logged throttled exactly like live-match (shared counter).
void RenderExecutor::DeferredReplayLiveMatchDropByPrefix(const HW::ComputeShaderInfo& cs_regs, uint32_t mode,
                                                         const std::array<uint32_t, 3>& groups, uint64_t args_addr,
                                                         bool match_args_addr, bool include_consumer_indirect) {
	if (!DeferredReplayEnabled() || DeferredReplayBudget() == 0 || m_retained_dispatches.empty()) return;
	const uint64_t data_addr = cs_regs.cs_regs.data_addr;
	if (data_addr == 0) return;
	auto& counters = DeferredReplayStats();
	for (size_t index = 0; index < m_retained_dispatches.size();) {
		const RetainedDispatch& record = m_retained_dispatches[index];
		const bool kind_match =
		    match_args_addr
		        ? (record.kind == RetainedDispatchKind::ProducerIndirect ||
		           (include_consumer_indirect && record.kind == RetainedDispatchKind::ConsumerIndirect))
		        : (record.kind == RetainedDispatchKind::ProducerDirect); // DEFER2-FIX2 (M3): direct has no consumer kind
		if (!kind_match || record.cs_regs.cs_regs.data_addr != data_addr || record.mode != mode ||
		    record.thread_groups != groups || (match_args_addr && record.args_addr != args_addr)) {
			++index;
			continue;
		}
		const auto     kind       = record.kind;
		const uint64_t hash       = record.shader_hash;
		const uint64_t module_id  = record.module_id;
		const uint64_t seq        = record.seq;
		const uint64_t est_bytes  = record.est_bytes;
		m_retained_dispatches.erase(m_retained_dispatches.begin() + static_cast<std::ptrdiff_t>(index));
		counters.bytes_live.fetch_sub(est_bytes, std::memory_order_relaxed);
		const uint64_t n = counters.live_match_dropped.fetch_add(1, std::memory_order_relaxed) + 1;
		if (n <= 16 || n % 64 == 0) {
			LOGF("[kyty-defer-replay] live-match-drop-prefix kind=%s shader=0x%016llx module=0x%016llx seq=%llu "
			     "data_addr=0x%016llx dropped=%llu live_records=%zu\n",
			     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
			     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
			     static_cast<unsigned long long>(data_addr), static_cast<unsigned long long>(n),
			     m_retained_dispatches.size());
		}
	}
}

// DEFER-REPLAY2: producer replay pass (step 2). Runs at most once per
// Dispatch* entry call (hooks above); the in-pass flag also blocks any
// recursive trigger from replay recording.
// DEFER-REPLAY3: consumers execute in this same pass, interleaved with
// producers in global seq order, iff KYTY_DEFERRED_REPLAY_CONSUMERS=1
// and the record's deps_satisfied latch is set (all blocked_by producer
// keys replayed-confirmed). When the consumers env is off this pass is
// exactly step 2: consumers are TTL-swept only, never latched,
// dep-expire-swept, or executed. Name retained (header scope).
void RenderExecutor::DeferredReplayProducerPass(CommandBuffer& buffer) {
	if (!DeferredReplayEnabled() || m_deferred_replay_in_pass || m_retained_dispatches.empty()) return;
	if (CommandScheduler::InDeferredOperation()) return;
	const size_t budget = DeferredReplayBudget();
	// DEFER2-FIX2 (M2-minor): budget==0 no longer returns here -- the
	// TTL sweep below runs even in capture-only mode so records are
	// reclaimed (the sweep only erases/logs; the budget==0 return after
	// it guarantees no execution, grants, or latching happens there).
	m_deferred_replay_in_pass = true;
	struct PassGuard { // DEFER-REPLAY2
		bool& flag;
		~PassGuard() { flag = false; }
	} guard {m_deferred_replay_in_pass};
	auto& counters = DeferredReplayStats();
	const auto is_producer = [](RetainedDispatchKind kind) {
		return kind == RetainedDispatchKind::ProducerDirect ||
		       kind == RetainedDispatchKind::ProducerIndirectThreads ||
		       kind == RetainedDispatchKind::ProducerIndirect;
	};
	// DEFER-REPLAY3: consumer execution gate (same env as capture).
	const bool consumers_enabled = DeferredReplayConsumersEnabled(); // DEFER-REPLAY3
	// DEFER2-FIX (M1): keys with any drop/expiry THIS pass. Confirmation
	// (NoteProducerReplayed) for such a key is skipped even when the
	// success+drop mix leaves no records for the key (the group check
	// alone missed exactly that hole). Pass-local; requeues never mark.
	std::vector<std::pair<uint64_t, uint64_t>> dropped_or_expired_keys; // DEFER2-FIX (M1)
	const auto mark_dropped_or_expired = [&](uint64_t hash, uint64_t module_id) {
		const std::pair key {hash, module_id};
		if (std::ranges::find(dropped_or_expired_keys, key) == dropped_or_expired_keys.end()) {
			dropped_or_expired_keys.push_back(key);
		}
	};
	const auto key_dropped_or_expired = [&](uint64_t hash, uint64_t module_id) {
		const std::pair key {hash, module_id};
		return std::ranges::find(dropped_or_expired_keys, key) != dropped_or_expired_keys.end();
	};
	// DEFER2-FIX (M5): re-locate a record by its capture seq (store size
	// as the not-found sentinel; recomputed per call).
	const auto find_by_seq = [&](uint64_t wanted) {
		for (size_t at = 0; at < m_retained_dispatches.size(); ++at) {
			if (m_retained_dispatches[at].seq == wanted) return at;
		}
		return m_retained_dispatches.size();
	};
	// DEFER2-FIX2 (MAJOR-2a): pass-start snapshot of the confirmed set
	// plus the pass-local satisfied-this-pass key list (marked at the
	// DeferredKeyConfirm sites below). Producer readiness/taint uses
	// (satisfied_this_pass ∪ confirmed_before_pass_start) to tell
	// "data already produced before this pass" from "produced earlier
	// in this pass" -- both are fresh reads, neither taints. The
	// snapshot is a copy because the live set mutates during the pass
	// (confirm inserts, cap flush, taint invalidation).
	const std::unordered_set<std::pair<uint64_t, uint64_t>, DeferredConfirmedKeyHash>
	    confirmed_before_pass_start = counters.confirmed_producer_keys; // DEFER2-FIX2 (MAJOR-2a)
	std::vector<std::pair<uint64_t, uint64_t>> satisfied_this_pass;      // DEFER2-FIX2 (MAJOR-2a)
	const auto mark_satisfied_this_pass = [&](uint64_t hash, uint64_t module_id) { // DEFER2-FIX2 (MAJOR-2a)
		const std::pair key {hash, module_id};
		if (std::ranges::find(satisfied_this_pass, key) == satisfied_this_pass.end()) {
			satisfied_this_pass.push_back(key);
		}
	};
	const auto satisfied_this_pass_contains = [&](uint64_t hash, uint64_t module_id) { // DEFER2-FIX2 (MAJOR-2a)
		return std::ranges::find(satisfied_this_pass, std::pair {hash, module_id}) != satisfied_this_pass.end();
	};
	const auto confirmed_before_pass_contains = [&](uint64_t hash, uint64_t module_id) { // DEFER2-FIX2 (MAJOR-2a)
		return confirmed_before_pass_start.contains(std::pair {hash, module_id});
	};
	// TTL sweep at pass start: ALL records (producer + consumer), frames.
	{
		const uint64_t cur_frame = static_cast<uint64_t>(m_context.GetGpu().GetFrameNum());
		const uint64_t max_age   = DeferredReplayMaxAgeFrames();
		for (auto it = m_retained_dispatches.begin(); it != m_retained_dispatches.end();) {
			if (cur_frame > it->capture_frame + max_age) {
				const uint64_t seq           = it->seq;
				const uint64_t hash          = it->shader_hash;
				const uint64_t module_id     = it->module_id;
				const auto     kind          = it->kind;
				const uint64_t est_bytes     = it->est_bytes;
				const uint64_t capture_frame = it->capture_frame;
				it = m_retained_dispatches.erase(it);
				counters.bytes_live.fetch_sub(est_bytes, std::memory_order_relaxed);
				mark_dropped_or_expired(hash, module_id); // DEFER2-FIX (M1)
				const uint64_t n = counters.expired.fetch_add(1, std::memory_order_relaxed) + 1;
				if (n <= 16 || n % 64 == 0) {
					LOGF("[kyty-defer-replay] replay-expired kind=%s shader=0x%016llx module=0x%016llx seq=%llu "
					     "capture_frame=%llu cur_frame=%llu max_age=%llu expired=%llu live_records=%zu\n",
					     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
					     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
					     static_cast<unsigned long long>(capture_frame),
					     static_cast<unsigned long long>(cur_frame),
					     static_cast<unsigned long long>(max_age), static_cast<unsigned long long>(n),
					     m_retained_dispatches.size());
				}
				continue;
			}
			++it;
		}
	}
	// DEFER2-FIX2 (M2-minor): capture-only mode -- the TTL sweep above
	// already reclaimed expired records; nothing executes, is granted,
	// or latches below this line when the budget is zero.
	if (budget == 0) return; // capture-only (step-1 validation mode)
	if (m_retained_dispatches.empty()) return;
	// Grants: exactly one TakeReadyDeferredProducers call per pass.
	// DEFER-PASS-FIX (grant starvation): the grant budget is widened to
	// the retained-store size (executions remain capped by `budget` via
	// records_done below). TakeReadyDeferredProducers sorts ReadyToReplay
	// first, so with budget == DeferredReplayBudget() (default 8) a Ready
	// key ranked below top-8 (Ready -> first_tick asc -> blocks desc ordering; DEFER-PASS-FIX2) was never
	// granted, never eligible below, and -- as an earlier retained
	// blocker -- froze every downstream record behind it forever, while
	// the top-8 keys requeued budget-free every pass (run 6798: attempts
	// to 5948, replayed=0). Widening to store size grants every Ready
	// entry that has a retained record (#ready keys with records <=
	// store size); Ready entries without records can still waste slots
	// (residual, accepted). Side effect: more PendingCompile entries are
	// grant-refreshed (attempts++/last_tick) per pass, suppressing their
	// tick expiry while the pass runs; capacity eviction still bounds.
	const size_t grant_budget = std::max(budget, m_retained_dispatches.size()); // DEFER-PASS-FIX
	const auto   grants       = m_context.GetPipelineCache().TakeReadyDeferredProducers(grant_budget); // DEFER-PASS-FIX
	// DEFER3-FIX (MINOR-2): grant_matches / grant_matches_key below are
	// intentionally hand-rolled rather than PipelineCache::
	// DeferredProducerMatches -- that helper is declared in PipelineCache's
	// private section (pipelineCache.h: private from line ~1162, decl at
	// ~1237) and PipelineCache declares no RenderExecutor friend, so it is
	// not callable from this TU; making it public would require editing
	// pipelineCache.h, outside this workstream's ownership. The divergence
	// is nil-by-construction and documented here precisely: this predicate
	// is exactly DeferredProducerMatches(entry=<record/key>, query=<grant>)
	// -- a zero grant axis wildcards only that axis, and a both-zero grant
	// matches nothing. (Argument order matters: with entry=<grant> the
	// shared helper would NOT be equivalent, because stored zero axes are
	// then treated as concrete ids that a non-zero query rejects.)
	const auto grant_matches = [](const PipelineCache::DeferredProducer& grant, const RetainedDispatch& record) { // DEFER3-FIX (MINOR-2): see above
		if (grant.shader_hash == 0 && grant.module_id == 0) return false;
		if (grant.shader_hash != 0 && grant.shader_hash != record.shader_hash) return false;
		if (grant.module_id != 0 && grant.module_id != record.module_id) return false;
		return true;
	};
	bool any_ready = false;
	for (const auto& grant: grants) {
		if (grant.state == PipelineCache::DeferredProducerState::ReadyToReplay) any_ready = true;
	}
	// DEFER-REPLAY3 helpers (pass-local lambdas; store/min counters are the
	// only state). Latch rule (DEFER3-FIX B1b/M2): deps_satisfied is set
	// iff blocked_by is non-empty, every blocked key other than the
	// entry's own key is CURRENTLY in confirmed_producer_keys
	// (NoteProducerReplayed success earlier this pass or previously,
	// minus B1a producer-recapture invalidations and MINOR-1 cap
	// flushes -- membership is a current condition, not a historical
	// one; DEFER3-FIX3: the own key is exempt from this confirmed test,
	// see the self-exclusion note below), NO producer-kind record for
	// any blocked key remains in the store, and NO retained record of
	// ANY kind other than
	// self with seq < this entry's seq exists for any blocked key
	// (earlier_record_for_key_exists below). The unconditional earlier
	// "never garbage" claim is withdrawn: a same-key producer re-skipped
	// after an earlier confirmation blocks latching/execution until that
	// new group also confirms, which orders retained records correctly,
	// but see the M3 residual below for live (non-retained) producers.
	// The seq guard subsumes the role-blind bypass: an intermediate
	// consumer-kind record for a blocked key (seq earlier than the
	// downstream consumer) blocks the downstream consumer until the
	// intermediate drains in this pass's seq-ordered scan -- the old
	// producer-only store check missed consumer-kind records entirely.
	// Self-exclusion (DEFER3-FIX3): the strict seq < excludes self from
	// the earlier-record guard, and latch_eval / the exec re-check skip
	// ONLY the key_confirmed test for the entry's own key (B1a capture
	// invalidation erases own-key confirmation, and the only possible
	// confirmer may be consumer-kind, so requiring it would be circular:
	// confirm needs consumer execution, execution needs latch). The own
	// key is still subject to producer_record_exists (satisfied when no
	// producer record for it remains) and to earlier_record_for_key_exists
	// (an earlier OTHER record for the own key still blocks).
	// M3 residual (known, not fixed here): ordering is over RETAINED
	// records only. A guest-later producer for a blocked key that
	// executes LIVE before this pass (pipeline present, no retained
	// record, no MaybeRetainDispatch call and hence no B1a invalidation)
	// cannot be ordered against by either guard; a consumer latched on
	// an earlier generation's confirmation may then execute after newer
	// live data with no retained-record ordering proof. Ordering against
	// live executions would need a live-execution invalidation hook at
	// the dispatch sites (out of scope for this fix).
	// Confirmations are evaluated incrementally in the loop below
	// (step-2 end-of-loop timing would miss same-pass consumers).
	const auto is_consumer = [](RetainedDispatchKind kind) { // DEFER-REPLAY3
		return kind == RetainedDispatchKind::ConsumerIndirectThreads ||
		       kind == RetainedDispatchKind::ConsumerIndirect;
	};
	const auto key_confirmed = [&counters](uint64_t hash, uint64_t module_id) { // DEFER3-FIX (MINOR-1): set lookup
		return DeferredKeyConfirmed(counters, hash, module_id);
	};
	const auto producer_record_exists = [&](uint64_t hash, uint64_t module_id) {
		for (const auto& entry: m_retained_dispatches) {
			if (is_producer(entry.kind) && entry.shader_hash == hash &&
			    entry.module_id == module_id) {
				return true;
			}
		}
		return false;
	};
	// DEFER-SEQ-FIX: seq-aware producer-only variant of
	// producer_record_exists above. True iff a retained PRODUCER-kind
	// record for (hash,module) with seq < before_seq exists (strict <;
	// seqs are unique per capture, so self is excluded). Unlike
	// earlier_record_for_key_exists below this is producer-kind only:
	// consumer-kind records for K do not make K's writes precede P as a
	// producer input. Used only by the DEFER2-FIX B3 producer-readiness
	// check (DEFER-SEQ-FIX) below.
	const auto earlier_producer_record_for_key_exists = [&](uint64_t hash, uint64_t module_id,
	                                                        uint64_t before_seq) {
		for (const auto& entry: m_retained_dispatches) {
			if (is_producer(entry.kind) && entry.seq < before_seq &&
			    entry.shader_hash == hash && entry.module_id == module_id) {
				return true;
			}
		}
		return false;
	};
	// DEFER3-FIX (M2): seq-scoped any-kind guard. True iff any retained
	// record != self (seqs are unique per capture; strict < excludes the
	// entry itself, whose seq == before_seq) with seq < before_seq exists
	// for (hash,module). Kind-blind by design: producer AND consumer
	// records block. Used only in latch_eval + the consumer execution
	// re-check; dep-expiry, group confirmation and the DEFER2-FIX B3
	// producer-readiness check keep their existing producer-only helpers.
	const auto earlier_record_for_key_exists = [&](uint64_t hash, uint64_t module_id, uint64_t before_seq) {
		for (const auto& entry: m_retained_dispatches) {
			if (entry.seq < before_seq && entry.shader_hash == hash && entry.module_id == module_id) {
				return true;
			}
		}
		return false;
	};
	const auto consumer_record_exists = [&](uint64_t hash, uint64_t module_id) { // DEFER-REPLAY3
		for (const auto& entry: m_retained_dispatches) {
			if (is_consumer(entry.kind) && entry.shader_hash == hash &&
			    entry.module_id == module_id) {
				return true;
			}
		}
		return false;
	};
	const auto latch_eval = [&](const RetainedDispatch& entry) {
		if (entry.deps_satisfied || entry.blocked_by.empty()) return false;
		for (const auto& [b_hash, b_module]: entry.blocked_by) {
			// DEFER3-FIX3: skip ONLY the confirmed test for the entry's own
			// key (entry.shader_hash/entry.module_id); producer-record and
			// earlier-record checks below still apply to the own key.
			if (!(b_hash == entry.shader_hash && b_module == entry.module_id) &&
			    !key_confirmed(b_hash, b_module)) return false; // DEFER3-FIX (B1b)
			if (producer_record_exists(b_hash, b_module)) return false;
			if (earlier_record_for_key_exists(b_hash, b_module, entry.seq)) return false; // DEFER3-FIX (M2)
		}
		return true;
	};
	const auto try_latch_consumers = [&]() {
		for (auto& entry: m_retained_dispatches) {
			if (!is_consumer(entry.kind) || !latch_eval(entry)) continue;
			const auto     kind      = entry.kind;
			const uint64_t hash      = entry.shader_hash;
			const uint64_t module_id = entry.module_id;
			const uint64_t seq       = entry.seq;
			const size_t   blocked_n = entry.blocked_by.size();
			entry.deps_satisfied     = true;
			const uint64_t n =
			    counters.consumer_deps_satisfied.fetch_add(1, std::memory_order_relaxed) + 1;
			if (n <= 16 || n % 64 == 0) {
				LOGF("[kyty-defer-replay] consumer-deps-satisfied kind=%s shader=0x%016llx module=0x%016llx "
				     "seq=%llu blocked_by=%zu satisfied=%llu live_records=%zu\n",
				     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
				     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
				     blocked_n, static_cast<unsigned long long>(n), m_retained_dispatches.size());
			}
		}
	};
	const auto grant_matches_key = [](const PipelineCache::DeferredProducer& grant, uint64_t hash,
	                                  uint64_t module_id) { // DEFER-REPLAY3; DEFER3-FIX (MINOR-2): same equivalence/divergence as grant_matches above (entry=<hash,module_id>, query=<grant>)
		if (grant.shader_hash == 0 && grant.module_id == 0) return false;
		if (grant.shader_hash != 0 && grant.shader_hash != hash) return false;
		if (grant.module_id != 0 && grant.module_id != module_id) return false;
		return true;
	};
	if (consumers_enabled) { // DEFER-REPLAY3
		// Latch consumers confirmed in earlier passes / captured after
		// their producers confirmed (blocked_by still stamped live).
		try_latch_consumers();
		// Dep-expiry sweep (spec section 4 default): drop a non-latched
		// consumer when any blocked_by key is absent from ALL of:
		// confirmed set, producer records in store, this pass's grants
		// (any state, PendingCompile or ReadyToReplay), and the live
		// skipped-range keys intersecting dep_ranges (fallback query,
		// fetched lazily once per consumer; it resolves the frame key
		// via BeginSyncFrameWait like the other queries). Confirmed
		// keys are exempt (partial progress must not look expired).
		// Residual false-drop: a deferred entry live but beyond this
		// pass's grant budget AND its skipped ranges pruned reads as
		// expired -- conservative direction (drop, never replay). A
		// consumer with empty blocked_by never expires here (TTL only).
		for (size_t index = 0; index < m_retained_dispatches.size();) {
			RetainedDispatch& entry = m_retained_dispatches[index];
			if (!is_consumer(entry.kind) || entry.deps_satisfied) {
				++index;
				continue;
			}
			bool                                          dep_expired = false;
			std::pair<uint64_t, uint64_t>                 expired_key {0, 0};
			std::vector<std::pair<uint64_t, uint64_t>>    live_keys;
			bool                                          live_fetched = false;
			for (const auto& [b_hash, b_module]: entry.blocked_by) {
				if (key_confirmed(b_hash, b_module)) continue;
				if (producer_record_exists(b_hash, b_module)) continue;
				bool granted = false;
				for (const auto& grant: grants) {
					if (grant_matches_key(grant, b_hash, b_module)) {
						granted = true;
						break;
					}
				}
				if (granted) continue;
				if (!live_fetched) {
					live_keys     = m_context.GetPipelineCache().SkippedProducerKeysIntersecting(
					    entry.dep_ranges);
					live_fetched = true;
				}
				const std::pair key {b_hash, b_module};
				if (std::find(live_keys.begin(), live_keys.end(), key) != live_keys.end()) {
					continue;
				}
				dep_expired = true;
				expired_key = key;
				break;
			}
			if (!dep_expired) {
				++index;
				continue;
			}
			const auto     kind      = entry.kind;
			const uint64_t hash      = entry.shader_hash;
			const uint64_t module_id = entry.module_id;
			const uint64_t seq       = entry.seq;
			const uint64_t est_bytes = entry.est_bytes;
			m_retained_dispatches.erase(m_retained_dispatches.begin() +
			                            static_cast<std::ptrdiff_t>(index));
			counters.bytes_live.fetch_sub(est_bytes, std::memory_order_relaxed);
			mark_dropped_or_expired(hash, module_id); // DEFER2-FIX (M1)
			const uint64_t n = counters.consumer_dep_expired.fetch_add(1, std::memory_order_relaxed) + 1;
			if (n <= 16 || n % 64 == 0) {
				LOGF("[kyty-defer-replay] consumer-dep-expired kind=%s shader=0x%016llx module=0x%016llx "
				     "seq=%llu blocked_shader=0x%016llx blocked_module=0x%016llx dep_expired=%llu "
				     "live_records=%zu\n",
				     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
				     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
				     static_cast<unsigned long long>(expired_key.first),
				     static_cast<unsigned long long>(expired_key.second),
				     static_cast<unsigned long long>(n), m_retained_dispatches.size());
			}
		}
		if (m_retained_dispatches.empty()) return;
	}
	bool any_latched_consumer = false; // DEFER-REPLAY3
	if (consumers_enabled) {
		for (const auto& entry: m_retained_dispatches) {
			if (is_consumer(entry.kind) && entry.deps_satisfied) {
				any_latched_consumer = true;
				break;
			}
		}
	}
	if (!any_ready && !any_latched_consumer) return; // DEFER-REPLAY3: latched consumers need no grant
	// DEFER2-FIX (M2): budget counts EXECUTIONS + validation drops (producer
	// and consumer validation drops alike); requeues (pipeline-absent,
	// stale-inputs, consumer tail keeps) are free. DEFER-REPLAY3 counted
	// successes only -- deviating per review so a pass full of drops cannot
	// also consume the whole execution budget unbounded.
	size_t records_done = 0; // DEFER2-FIX (M2): executed-or-dropped this pass
	// DEFER-REPLAY3: single seq-ordered scan (deque is capture order =
	// ascending seq): producers and latched consumers interleave by seq,
	// so a consumer whose producers confirmed earlier in THIS pass is
	// reached -- latched incrementally below -- later in the same scan
	// if budget remains, and never before its producers in stream order.
	for (size_t index = 0; index < m_retained_dispatches.size();) {
		if (records_done >= budget) break; // DEFER2-FIX (M2): executions+drops cap
		// DEFER2-FIX (M5): pointer (not reference) so it can be re-located by
		// seq after TryGetComputePipeline / a tail, below.
		RetainedDispatch* record = &m_retained_dispatches[index];
		const bool        consumer = is_consumer(record->kind); // DEFER-REPLAY3
		if (consumer) {
			if (!consumers_enabled || !record->deps_satisfied) { // DEFER-REPLAY3
				++index;
				continue;
			}
			// Execution re-check (defense-in-depth for already-latched
			// records): a producer for a blocked key captured after
			// latching (re-skip) blocks this pass (safe direction).
			// DEFER3-FIX (B1b): every blocked key other than this record's
			// own key must be CURRENTLY confirmed (a producer recapture
			// erased it, or a MINOR-1 cap flush cleared it) --
			// deps_satisfied alone is not sufficient. DEFER3-FIX3: the
			// own key is exempt from the confirmed test only (mirroring
			// latch_eval); producer-record and earlier-record checks
			// below still apply to it.
			// DEFER3-FIX (M2): an any-kind retained record for a blocked
			// key with seq < this record's seq also blocks (intermediate
			// consumer-kind records included; self excluded by strict <).
			bool blocked_pending = false;
			for (const auto& [b_hash, b_module]: record->blocked_by) {
				// DEFER3-FIX3: skip ONLY the confirmed test for this
				// record's own key (mirroring latch_eval); the
				// producer-record and earlier-record checks below
				// still apply to the own key.
				if (!(b_hash == record->shader_hash && b_module == record->module_id) &&
				    !key_confirmed(b_hash, b_module)) { // DEFER3-FIX (B1b)
					blocked_pending = true;
					break;
				}
				if (producer_record_exists(b_hash, b_module)) {
					blocked_pending = true;
					break;
				}
				if (earlier_record_for_key_exists(b_hash, b_module, record->seq)) { // DEFER3-FIX (M2)
					blocked_pending = true;
					break;
				}
			}
			// ACCEL-DEP (DEP-CONTRACT): generation re-check at execution
			// time. latch_eval + the re-check above only cover keys in
			// blocked_by (stamped at capture). A producer generation
			// skipped AFTER capture -- key never in blocked_by, or
			// re-registered after latching -- intersecting dep_ranges
			// now was previously invisible here: the consumer tail would
			// execute on that generation's unwritten ranges. Defer
			// (keep the record parked in the retained store; guest
			// thread proceeds, TTL/dep-expire bounds it) unless the key
			// is currently replay-confirmed. Own key excluded (live
			// taint registration at capture may register it).
			if (!blocked_pending) { // ACCEL-DEP
				const auto live_keys = m_context.GetPipelineCache().SkippedProducerKeysIntersecting( // ACCEL-DEP
				    record->dep_ranges); // ACCEL-DEP
				for (const auto& [k_hash, k_module]: live_keys) { // ACCEL-DEP
					if (k_hash == record->shader_hash && k_module == record->module_id) continue; // ACCEL-DEP: own key
					const auto stamped = std::ranges::find(record->blocked_by, std::pair {k_hash, k_module}); // ACCEL-DEP
					if (stamped != record->blocked_by.end() && key_confirmed(k_hash, k_module)) continue; // ACCEL-DEP: covered above
					static std::atomic<uint64_t> accel_dep_logged {0}; // ACCEL-DEP
					const auto                   n = accel_dep_logged.fetch_add(1, std::memory_order_relaxed) + 1; // ACCEL-DEP
					if (n <= 16 || n % 64 == 0) { // ACCEL-DEP: neighbor throttle
						LOGF("[accel-dep] consumer-replay parked kind=%s shader=0x%016llx module=0x%016llx " // ACCEL-DEP
						     "seq=%llu reason=new-live-producer-key blocked_shader=0x%016llx blocked_module=0x%016llx parked=%llu\n", // ACCEL-DEP
						     DeferredReplayKindName(record->kind), // ACCEL-DEP
						     static_cast<unsigned long long>(record->shader_hash), // ACCEL-DEP
						     static_cast<unsigned long long>(record->module_id), // ACCEL-DEP
						     static_cast<unsigned long long>(record->seq), // ACCEL-DEP
						     static_cast<unsigned long long>(k_hash), // ACCEL-DEP
						     static_cast<unsigned long long>(k_module), // ACCEL-DEP
						     static_cast<unsigned long long>(n)); // ACCEL-DEP
					} // ACCEL-DEP
					blocked_pending = true; // ACCEL-DEP: park, never execute on the new generation
					break; // ACCEL-DEP
				} // ACCEL-DEP
			} // ACCEL-DEP
			if (blocked_pending) {
				++index;
				continue;
			}
		} else {
			bool eligible = false;
			for (const auto& grant: grants) {
				if (grant.state == PipelineCache::DeferredProducerState::ReadyToReplay &&
				    grant_matches(grant, *record)) {
					eligible = true;
					break;
				}
			}
			if (!eligible) {
				++index;
				continue;
			}
		}
		const auto     kind      = record->kind;
		const uint64_t hash      = record->shader_hash;
		const uint64_t module_id = record->module_id;
		const uint64_t seq       = record->seq;
		const uint64_t est_bytes = record->est_bytes;
		const auto erase_at = [&](size_t at) {
			m_retained_dispatches.erase(m_retained_dispatches.begin() + static_cast<std::ptrdiff_t>(at));
			counters.bytes_live.fetch_sub(est_bytes, std::memory_order_relaxed);
		};
		auto log_outcome = [&](std::atomic<uint64_t>& counter, const char* /*tag*/) {
			return counter.fetch_add(1, std::memory_order_relaxed) + 1;
		};
		if (record->module == nullptr || record->input_info.stage.module == nullptr ||
		    record->input_info.stage.resources == nullptr) {
			record->attempts++;
			// DEFER2-FIX (B1/B2): validation-type failure drops for BOTH
			// kinds (a null module can never become executable; keeping
			// it only deferred the inevitable TTL expiry). Consumer
			// latch/ordering semantics are untouched; consumer TAIL
			// failures still keep the record (DEFER-REPLAY3, below).
			erase_at(index);
			mark_dropped_or_expired(hash, module_id); // DEFER2-FIX (M1)
			records_done++;                           // DEFER2-FIX (M2)
			const uint64_t n = log_outcome(counters.dropped_validation, "dropped-validation");
			if (n <= 16 || n % 64 == 0) {
				LOGF("[kyty-defer-replay] dropped-validation kind=%s shader=0x%016llx module=0x%016llx seq=%llu "
				     "reason=null-module dropped=%llu live_records=%zu\n",
				     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
				     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
				     static_cast<unsigned long long>(n), m_retained_dispatches.size());
			}
			continue;
		}
		auto* compiled = m_context.GetPipelineCache().TryGetComputePipeline(record->input_info);
		// DEFER2-FIX (M5): re-locate by captured seq after the pipeline
		// probe (the probe may have shifted/erased store elements); if
		// the record is gone, skip it and its erase accounting entirely.
		{
			const size_t probed_at = find_by_seq(seq);
			if (probed_at >= m_retained_dispatches.size()) {
				index = std::min(index, m_retained_dispatches.size());
				continue;
			}
			index  = probed_at;
			record = &m_retained_dispatches[index];
		}
		if (compiled == nullptr) { // pipeline absent: requeue (keep, attempts++)
			record->attempts++;
			const uint64_t n = log_outcome(counters.requeued, "requeue");
			if (n <= 16 || n % 64 == 0) {
				LOGF("[kyty-defer-replay] requeue kind=%s shader=0x%016llx module=0x%016llx seq=%llu "
				     "reason=pipeline-absent attempts=%u requeued=%llu live_records=%zu\n",
				     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
				     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
				     record->attempts, static_cast<unsigned long long>(n), m_retained_dispatches.size());
			}
			++index;
			continue;
		}
		// DEFER2-FIX (B3): producer input-readiness, before the tail.
		// record.dep_ranges (stored at capture: buffers+DMA+extended) is
		// the conservative input set. Intersecting OTHER producers'
		// live skipped ranges must be satisfied -- key confirmed
		// (this pass or earlier, confirmed_producer_keys) AND no
		// producer record for the key remains (staleness guard, as in
		// latch_eval) -- or this record REQUEUES (kept, attempts++,
		// budget-free). The producer's own key is excluded: its capture
		// sites registered its own ranges, so self-intersection is
		// expected, not a stale input. inputs_tainted (any OTHER key
		// intersected at execution time) drives the post-tail taint
		// note below, mirroring live taint (which likewise sees other
		// producers' ranges; the live dispatch is not self-registered).
		// Consumers keep their REPLAY-3 latch gate unchanged.
		// DEFER2-FIX2 (MAJOR-2a): inputs_tainted is now set ONLY for an
		// intersecting other-key that is NOT satisfied-this-pass and NOT
		// confirmed-before-pass-start (snapshot above): a predecessor
		// confirmed in an earlier pass already wrote its data before
		// this pass (and one confirmed earlier in THIS pass wrote it
		// in stream order), so reading it is fresh, not stale -- the
		// previous any-intersection taint over-tainted satisfied
		// predecessors and suppressed their downstream confirmation.
		// The blocked/readiness check below never consults
		// deps_satisfied (current confirmed set; seq-scoped per
		// DEFER-SEQ-FIX below), so a blocking intersecting key still
		// requeues and never reaches the tail; any intersecting key
		// that somehow reaches execution unconfirmed is exactly the
		// tainted case set here. The DEFER2-FIX2 taint scoping in
		// this paragraph is unchanged by DEFER-SEQ-FIX.
		// DEFER-SEQ-FIX: the readiness check is now seq-scoped and
		// directional, breaking the symmetric bound-intersect-bound
		// deadlock (evidence runs 6793-6797: captures requeued
		// stale-inputs forever, ready_to_replay reached only in final
		// drains). record.dep_ranges binds in+out undifferentiated
		// and SkippedProducerKeysIntersecting returns each other
		// key's OUTPUT (skipped-write) ranges, so the old symmetric
		// test (confirmed AND no producer record remains, for every
		// intersecting key) blocked P1 on downstream P2's
		// registration and P2 on P1's -- neither could ever confirm
		// or execute, and no progress was possible. New rule per
		// intersecting key K (own key excluded as above): if a
		// retained PRODUCER record for K exists, P blocks iff a
		// retained producer record for K with seq < P.seq exists AND
		// K is not satisfied (satisfied := key_confirmed(K) && no
		// producer record for K remains -- with a retained record
		// present satisfied is false by construction, so the seq
		// scope is the discriminator). An earlier producer's writes
		// are exactly what P may read, so they must land first.
		// Retained records for K all with seq > P.seq are downstream:
		// their output ranges are written after P in guest order,
		// P reads the pre-K state (correct guest semantics), and
		// their registrations must not block P. If NO retained
		// producer record for K exists (live-only registration), P
		// blocks iff K is not confirmed -- the conservative
		// pre-existing rule for that subset (replay inherently
		// reorders vs the live stream; documented DEFER residual).
		// Ordering/progress proof: seqs are unique and totally
		// ordered. The globally earliest retained producer P_min has
		// no retained producer with seq < P_min.seq for ANY key, so
		// no retained-record key can block it (live-only keys can
		// still gate it via confirmation, as before). Once P_min
		// executes/confirms, the next-earliest pending producer
		// likewise has no earlier retained blocker for retained
		// keys, and inductively the earliest blocked-by-retained
		// chain always drains in ascending seq order. Every
		// retained-record blocking edge now points strictly backward
		// in seq (blocker seq < blocked seq), so the blocking graph
		// over retained records is a DAG -- the old symmetric cycle
		// is impossible. Live-only keys remain the only possible
		// stall, gated by confirmation exactly as before -- a cycle
		// wholly among live-only unconfirmed keys can still stall
		// (pre-existing conservative residual, unchanged).
		// DEFER-TAINT-FIX: seq-scoped readiness alone did not break
		// the pair deadlock, because the DEFER2-FIX2 taint predicate
		// was seq-blind. Trace for the canonical intersecting pair
		// P (seq p) / K (seq k > p): K does not block P (no retained
		// producer for K earlier than p), so P executes; but K is
		// neither satisfied-this-pass nor confirmed-before-pass, so
		// the old predicate tainted P by K's downstream-only skipped
		// ranges. The post-tail gate then suppresses P's confirmation
		// (NoteProducerReplayed / DeferredKeyConfirm /
		// mark_satisfied_this_pass skipped) while P's record is
		// already erased by the execution. When K is tested later in
		// the ascending scan, P's key has no retained record (erased),
		// so K falls into the live-only branch and blocks forever on
		// !key_confirmed(P) -- P can never confirm retroactively.
		// The deadlock was moved, not broken: retained/retained
		// blocking became blocked-by-live-only-unconfirmed.
		// DEFER-TAINT-FIX scopes taint like readiness: a retained-
		// record K taints P only if an earlier retained producer for
		// K exists (has_earlier); downstream-only K (all seq > P.seq)
		// cannot taint P, because P correctly reads the pre-K state
		// in guest order. Live-only K (no retained producer, no seq
		// available) keeps the conservative rule unchanged: taint iff
		// not satisfied-this-pass and not confirmed-before-pass.
		// Progress: with P untainted by downstream-only K, the
		// earliest pending producer executes and confirms same-pass
		// (NoteProducerReplayed releases P's deferred entry -- skipped
		// ranges cross-frame -- then DeferredKeyConfirm inserts into
		// the live confirmed set and mark_satisfied_this_pass records
		// it; DEFER-TAINT-REVIEW MINORs: order corrected, and the
		// confirmation is conditional on erased>0 -- the pre-existing
		// erased==0 orphan path skips confirm+mark and can still
		// strand a downstream K live-only; narrow, watch orphan
		// counters). K, reached later in the ascending
		// scan, then passes P's live-only branch because
		// key_confirmed(P) is now true even if same-frame ranges
		// still intersect, and satisfied-this-pass(P) means P does
		// not taint K either. Residual: a cycle wholly among
		// live-only unconfirmed keys (genuinely no retained record,
		// hence no seq to order by) can still stall -- conservative,
		// unchanged.
		bool                                     inputs_tainted = false; // DEFER2-FIX (B3); DEFER2-FIX2 (MAJOR-2a)
		size_t                                   liveonly_tainting = 0; // DEFER-PASS-FIX2 (MAJOR-3/MINOR-2): live-only keys tainting THIS record; hoisted so the post-tail tainted log can report it
		std::vector<std::pair<uint64_t, uint64_t>> output_ranges;      // DEFER2-FIX (B3): taint ranges (record erased later)
		if (!consumer) {                                               // DEFER2-FIX (B3)
			const auto intersecting =
			    m_context.GetPipelineCache().SkippedProducerKeysIntersecting(record->dep_ranges);
			bool blocked = false;
			// DEFER-PASS-FIX: blocker + live-only diagnostics (stale-inputs log).
			// DEFER-PASS-FIX2 (MINOR-1): argmin-blocker diagnostics (below);
			// (MINOR-2): liveonly_tainting (hoisted above) counts only
			// live-only keys that actually taint this record.
			uint64_t blocked_hash {0}, blocked_module {0}, blocked_seq {UINT64_MAX};
			for (const auto& key: intersecting) {
				if (key.first == hash && key.second == module_id) continue;
				// DEFER-TAINT-FIX: hoisted once per key (has_producer was
				// previously computed twice per key for `satisfied` and
				// the readiness branch); has_earlier is the seq scope
				// shared by taint and readiness below. Short-circuited
				// when no retained producer for K exists.
				const bool has_producer = producer_record_exists(key.first, key.second); // DEFER-TAINT-FIX
				const bool has_earlier  = has_producer &&                                  // DEFER-TAINT-FIX
				                          earlier_producer_record_for_key_exists(key.first, key.second, seq);
				// DEFER-TAINT-FIX: retained-record K taints iff has_earlier
				// && !satisfied_this_pass && !confirmed_before_pass;
				// live-only K (no retained producer) taints iff
				// !satisfied_this_pass && !confirmed_before_pass
				// (conservative, unchanged -- no seq available).
				// satisfied_this_pass stays first so && short-circuits
				// the confirmed-before snapshot test when already
				// satisfied this pass.
				const bool taints_this = !satisfied_this_pass_contains(key.first, key.second) && // DEFER-PASS-FIX2 (MINOR-2): shared by taint + liveonly_tainting count below (semantics unchanged)
				                       !confirmed_before_pass_contains(key.first, key.second) &&
				                       (!has_producer || has_earlier); // DEFER-TAINT-FIX
				if (taints_this) {
					inputs_tainted = true; // DEFER2-FIX2 (MAJOR-2a); DEFER-TAINT-FIX
				}
				const bool satisfied = key_confirmed(key.first, key.second) &&
				                       !has_producer; // DEFER-SEQ-FIX: definition retained (loop-local only, verified no post-tail use); DEFER-TAINT-FIX: reuses hoisted has_producer
				// DEFER-TAINT-FIX: identical outcomes to the DEFER-SEQ-FIX
				// rule (has_producer ? (has_earlier && !satisfied) :
				// !key_confirmed), rewritten over the hoisted bools.
				// Retained-record keys block only backward in seq;
				// downstream-only records (all seq > this record's seq)
				// do not block.
				// DEFER-PASS-FIX (live-only permanent stall, run 6798):
				// the live-only else arm (!key_confirmed) is REMOVED as a
				// blocker. A live-only K (skipped ranges registered, no
				// retained producer record) cannot become confirmed in
				// the current epoch absent a new capture or a live-confirm
				// path (DEFER-PASS-FIX2: epoch-qualified -- a later
				// retained recapture for K could confirm it, and a future
				// live-confirm path could too; neither exists today):
				// confirmation exists only at the pass success sites
				// (DeferredKeyConfirm after NoteProducerReplayed>0, which
				// need a retained record to replay), live execution drops
				// records without confirming (DeferredReplayLiveMatchDrop),
				// and pipeline install only flips deferred state
				// (MarkProducerReadyLocked, no range release). Live-only
				// blockers therefore stalled even the globally earliest
				// retained producer indefinitely under that epoch (6798:
				// 947 stale-inputs requeues, attempts to 5948, replayed=0,
				// while drain reported ready_to_replay>0 -- drain readiness
				// is pipeline presence only and never consulted this gate).
				// Live-only K now only TAINTS (above): P executes but does
				// not confirm (post-tail !inputs_tainted gate), and P's
				// outputs are taint-registered as skipped ranges.
				// DEFER-PASS-FIX2 consumer-safety conditionality: that
				// registration blocks consumers ONLY while within the
				// 64-flip skipped-range cap AND (once P's pipeline is
				// present) the deferred entry for P remains resident AND
				// the registration was accepted for NEW ranges
				// (skipped-range registry <8192 at NoteProducerSkipped;
				// refreshes of existing ranges always renew even at a
				// full registry; entry eviction/expiry after pipeline
				// presence, or cap expiry, drops the block). Direct
				// (live) consumers never block
				// on it. A freshness-positive release (positive proof
				// P's outputs are usable, not merely absence of a blocking
				// registration) is a required follow-up before consumers
				// mode relies on this path; taint registration alone is
				// not a consumer-safety proof.
				// Retained-earlier blocking is unchanged (diag below).
				if (!has_producer) {
					if (taints_this) liveonly_tainting++; // DEFER-PASS-FIX2 (MINOR-2): only live-only keys that TAINT this record (!satisfied_this_pass && !confirmed_before_pass); diagnostic for requeue + tainted logs
				} else if (has_earlier && !satisfied) {
					blocked = true; // DEFER-PASS-FIX2 (MINOR-1): argmin over ALL retained blockers (diag only)
					uint64_t key_min_seq = UINT64_MAX; // DEFER-PASS-FIX2 (MINOR-1): per-blocker earliest retained seq
					for (const auto& entry: m_retained_dispatches) {
						if (is_producer(entry.kind) && entry.shader_hash == key.first &&
						    entry.module_id == key.second && entry.seq < key_min_seq) {
							key_min_seq = entry.seq;
						}
					}
					if (key_min_seq < blocked_seq) { // strict <: first-encountered key wins ties (DEFER-PASS-FIX2 MINOR-1)
						blocked_hash   = key.first;
						blocked_module = key.second;
						blocked_seq    = key_min_seq;
					}
				}
			}
			if (blocked) {
				record->attempts++;
				const uint64_t n = log_outcome(counters.requeued, "requeue");
				if (n <= 16 || n % 64 == 0) {
					LOGF("[kyty-defer-replay] requeue kind=%s shader=0x%016llx module=0x%016llx seq=%llu "
					     "reason=stale-inputs attempts=%u requeued=%llu live_records=%zu "
					     "blocker=0x%016llx/0x%016llx bseq=%llu liveonly_tainting=%zu\n", // DEFER-PASS-FIX: blocker diag appended; DEFER-PASS-FIX2 (MINOR-1/2): argmin blocker, renamed liveonly_keys->liveonly_tainting
					     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
					     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
					     record->attempts, static_cast<unsigned long long>(n), m_retained_dispatches.size(),
					     static_cast<unsigned long long>(blocked_hash),
					     static_cast<unsigned long long>(blocked_module),
					     static_cast<unsigned long long>(blocked_seq), liveonly_tainting); // DEFER-PASS-FIX; DEFER-PASS-FIX2 (MINOR-2)
				}
				++index;
				continue;
			}
			output_ranges = record->dep_ranges;
		}
		// ACCEL-DEP (DEP-CONTRACT): indirect replay tails execute
		// dispatchIndirect on the LIVE guest args range (threads clamp
		// pass / GetBufferCache ObtainRange) and the tails' own comments
		// state the dep/freshness gate is skipped (producer replay is
		// the work consumers wait on). Validation only probes that the
		// args backing is readable (12B) -- a stale-generation grid
		// passes. While the skipped-producer registry is live, require
		// the same proven-tick evidence the live FB3C gate requires
		// (GPU-only domain, FB3C-P8; args excluded only for cpu_args,
		// FB3C-P11 -- cpu words are equality-checked in validation):
		// consumers require every snapshot read range + args; producers
		// require only the args range (their bound inputs are already
		// readiness/taint ordered above, and their bound outputs have
		// no prior tick by construction). Missing evidence PARKS the
		// record (requeue, budget-free like stale-inputs; TTL bounds
		// it) -- never executes, never drops, never blocks the guest
		// thread. Registration-latch gap (documented in the contract
		// doc): arming here is registry-live-now only; the per-function
		// FB3C armed latches at the live sites are not visible here.
		if ((kind == RetainedDispatchKind::ProducerIndirectThreads || // ACCEL-DEP
		     kind == RetainedDispatchKind::ProducerIndirect || // ACCEL-DEP
		     kind == RetainedDispatchKind::ConsumerIndirectThreads || // ACCEL-DEP
		     kind == RetainedDispatchKind::ConsumerIndirect) && // ACCEL-DEP
		    Fb3cFreshnessReleaseEnabled() && // ACCEL-DEP: env0 = legacy escape
		    record->module != nullptr && record->snapshot != nullptr && // ACCEL-DEP
		    m_context.GetPipelineCache().HasLiveSkippedProducers()) { // ACCEL-DEP: armed regime only
			const auto accel_dep_evidence = AccelDepCollectSnapshotEvidence( // ACCEL-DEP
			    m_context.GetBufferCache(), record->module->info, *record->snapshot, // ACCEL-DEP
			    m_context.GetCommandScheduler().CurrentTick(), consumer, !record->cpu_args, // ACCEL-DEP
			    record->args_addr); // ACCEL-DEP
			if (accel_dep_evidence.missing > 0) { // ACCEL-DEP
				record->attempts++; // ACCEL-DEP: park (budget-free requeue, mirrors stale-inputs)
				const uint64_t n = log_outcome(counters.requeued, "requeue"); // ACCEL-DEP
				if (n <= 16 || n % 64 == 0) { // ACCEL-DEP: neighbor throttle
					LOGF("[accel-dep] replay parked kind=%s shader=0x%016llx module=0x%016llx seq=%llu " // ACCEL-DEP
					     "reason=proven-tick-missing required=%u missing=%u first_missing=0x%016llx/%llu attempts=%u requeued=%llu live_records=%zu\n", // ACCEL-DEP
					     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash), // ACCEL-DEP
					     static_cast<unsigned long long>(module_id), // ACCEL-DEP
					     static_cast<unsigned long long>(seq), accel_dep_evidence.required, // ACCEL-DEP
					     accel_dep_evidence.missing, // ACCEL-DEP
					     static_cast<unsigned long long>(accel_dep_evidence.first_missing_addr), // ACCEL-DEP
					     static_cast<unsigned long long>(accel_dep_evidence.first_missing_size), // ACCEL-DEP
					     record->attempts, static_cast<unsigned long long>(n), // ACCEL-DEP
					     m_retained_dispatches.size()); // ACCEL-DEP
				} // ACCEL-DEP
				++index; // ACCEL-DEP: keep record, guest thread proceeds elsewhere
				continue; // ACCEL-DEP
			} // ACCEL-DEP
		} // ACCEL-DEP
		if (!DeferredReplayValidateRecord(m_context, *record)) {
			record->attempts++;
			// DEFER2-FIX (B1/B2): validation failure drops for BOTH kinds
			// (see the null-module branch). Consumer tail failures still
			// keep the record (DEFER-REPLAY3, below).
			erase_at(index);
			mark_dropped_or_expired(hash, module_id); // DEFER2-FIX (M1)
			records_done++;                           // DEFER2-FIX (M2)
			const uint64_t n = log_outcome(counters.dropped_validation, "dropped-validation");
			if (n <= 16 || n % 64 == 0) {
				LOGF("[kyty-defer-replay] dropped-validation kind=%s shader=0x%016llx module=0x%016llx seq=%llu "
				     "reason=validate dropped=%llu live_records=%zu\n",
				     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
				     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
				     static_cast<unsigned long long>(n), m_retained_dispatches.size());
			}
			continue;
		}
		bool recorded = false;
		switch (kind) {
			case RetainedDispatchKind::ProducerDirect:
				recorded = DeferredReplayRecordDirect(buffer, *record, *compiled);
				break;
			case RetainedDispatchKind::ProducerIndirectThreads:
				recorded = DeferredReplayRecordIndirectThreads(buffer, *record, *compiled);
				break;
			case RetainedDispatchKind::ProducerIndirect:
				recorded = DeferredReplayRecordIndirect(buffer, *record, *compiled);
				break;
			// DEFER-REPLAY3: consumers reuse the SAME dedicated tails
			// (captured snapshot/input_info/cs_regs; CPU-args words from
			// the record, GPU-args read live in-buffer after the
			// producer replay earlier in this stream -- the Indirect
			// tail's m_dispatch_chained=false reset + indirect-arg
			// barrier and the IndirectThreads clamp pass's leading
			// barrier order the live read after producer writes).
			case RetainedDispatchKind::ConsumerIndirectThreads: // DEFER-REPLAY3
				recorded = DeferredReplayRecordIndirectThreads(buffer, *record, *compiled);
				break;
			case RetainedDispatchKind::ConsumerIndirect: // DEFER-REPLAY3
				recorded = DeferredReplayRecordIndirect(buffer, *record, *compiled);
				break;
			default:
				break;
		}
		// DEFER2-FIX (M5): re-locate by seq after the tail; never deref the
		// pre-tail pointer again. If the record is gone, skip its erase
		// accounting (whoever removed it already did the bytes accounting).
		const size_t tail_at           = find_by_seq(seq);
		const bool   found_after_tail  = tail_at < m_retained_dispatches.size();
		if (!recorded) {
			if (!found_after_tail) {
				index = std::min(index, m_retained_dispatches.size());
				continue;
			}
			m_retained_dispatches[tail_at].attempts++;
			if (consumer) { // DEFER-REPLAY3: consumer tail failure keeps record (TTL bounds)
				index = tail_at + 1;
				continue;
			}
			erase_at(tail_at);
			mark_dropped_or_expired(hash, module_id); // DEFER2-FIX (M1)
			records_done++;                           // DEFER2-FIX (M2)
			const uint64_t n = log_outcome(counters.dropped_validation, "dropped-validation");
			if (n <= 16 || n % 64 == 0) {
				LOGF("[kyty-defer-replay] dropped-validation kind=%s shader=0x%016llx module=0x%016llx seq=%llu "
				     "reason=tail dropped=%llu live_records=%zu\n",
				     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
				     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
				     static_cast<unsigned long long>(n), m_retained_dispatches.size());
			}
			index = tail_at; // next record shifted into this slot
			continue;
		}
		// DEFER2-FIX (B3): taint outputs after a successful producer tail
		// when its inputs intersected other producers' skipped ranges at
		// execution time (inputs_tainted, computed pre-tail above) --
		// exactly as live taint notes the executing dispatch's ranges
		// under its own key. Outputs are the stored ProducerRangesOfStage
		// ranges live producer-skip registration uses (record.dep_ranges
		// copy). Consumers are not tainted here (REPLAY-3 semantics kept).
		if (!consumer && inputs_tainted) { // DEFER2-FIX (B3)
			// DEFER3-FIX2 (MAJOR-2b): own-key invalidation immediately before
			// the taint registration (this record's outputs are now
			// skipped/tainted, so any prior confirmation of its key is stale).
			// `counters` is the pass-local DeferredReplayStats() reference.
			DeferredKeyInvalidate(counters, hash, module_id); // DEFER3-FIX2 (MAJOR-2b)
			m_context.GetPipelineCache().NoteProducerSkipped(output_ranges, hash, module_id);
			// DEFER-PASS-FIX2 (MAJOR-3): count + throttled-log tainted producer
			// executions (recorded==true here, !consumer above). Throttle matches
			// the replayed/requeue logs (first 16, then every 64th).
			// DEFER-PASS-FIX2-REVIEW MINOR-2: live_records below is sampled
			// pre-erase (includes this record); other outcome logs sample
			// post-erase, so paired lines differ by one.
			const uint64_t tn = counters.tainted.fetch_add(1, std::memory_order_relaxed) + 1; // DEFER-PASS-FIX2 (MAJOR-3)
			if (tn <= 16 || tn % 64 == 0) { // DEFER-PASS-FIX2 (MAJOR-3): replayed-log throttle
				LOGF("[kyty-defer-replay] tainted kind=%s shader=0x%016llx module=0x%016llx seq=%llu "
				     "liveonly_tainting=%zu tainted_total=%llu live_records=%zu\n", // DEFER-PASS-FIX2 (MAJOR-3; MINOR-2: liveonly_tainting, was liveonly_keys)
				     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
				     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
				     liveonly_tainting, static_cast<unsigned long long>(tn), m_retained_dispatches.size());
			}
		}
		if (found_after_tail) {
			erase_at(tail_at);
			index = tail_at; // next record shifted into this slot
		} else {
			index = std::min(index, m_retained_dispatches.size());
		}
		records_done++; // DEFER2-FIX (M2): executed-or-dropped budget
		if (consumer) { // DEFER-REPLAY3: consumer success + group confirmation
			const uint64_t n = counters.consumer_replayed.fetch_add(1, std::memory_order_relaxed) + 1;
			if (n <= 16 || n % 64 == 0) {
				LOGF("[kyty-defer-replay] consumer-replayed kind=%s shader=0x%016llx module=0x%016llx seq=%llu "
				     "consumer_replayed=%llu deps_satisfied=%llu dep_expired=%llu live_records=%zu\n",
				     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
				     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
				     static_cast<unsigned long long>(n),
				     static_cast<unsigned long long>(
				         counters.consumer_deps_satisfied.load(std::memory_order_relaxed)),
				     static_cast<unsigned long long>(
				         counters.consumer_dep_expired.load(std::memory_order_relaxed)),
				     m_retained_dispatches.size());
			}
			// Group confirmation: only when ALL consumer records for this
			// (hash,module) are gone (partial groups defer). Exact-key
			// NoteProducerReplayed releases the taint-created deferred
			// entry + skipped ranges for the consumer's own key; success
			// also feeds the latch set (downstream consumers blocked by
			// this key observe it exactly like a producer key).
			// DEFER2-FIX (M1): a key with any drop/expiry this pass never
			// confirms, even when this success emptied the group.
			if (!consumer_record_exists(hash, module_id) && !key_dropped_or_expired(hash, module_id)) {
				const uint32_t erased =
				    m_context.GetPipelineCache().NoteProducerReplayed(hash, module_id);
				if (erased == 0) {
					const uint64_t on =
					    counters.orphaned.fetch_add(1, std::memory_order_relaxed) + 1;
					if (on <= 16 || on % 64 == 0) {
						LOGF("[kyty-defer-replay] consumer-orphaned kind=%s shader=0x%016llx module=0x%016llx "
						     "seq=%llu reason=no-deferred-entry orphaned=%llu live_records=%zu\n",
						     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
						     static_cast<unsigned long long>(module_id),
						     static_cast<unsigned long long>(seq),
						     static_cast<unsigned long long>(on), m_retained_dispatches.size());
					}
				} else {
					DeferredKeyConfirm(counters, hash, module_id); // DEFER3-FIX (MINOR-1)
					mark_satisfied_this_pass(hash, module_id); // DEFER2-FIX2 (MAJOR-2a): alongside confirm insert
					try_latch_consumers();
					if (n <= 16 || n % 64 == 0) {
						LOGF("[kyty-defer-replay] consumer-confirmed kind=%s shader=0x%016llx module=0x%016llx "
						     "seq=%llu erased=%u consumer_replayed=%llu live_records=%zu\n",
						     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
						     static_cast<unsigned long long>(module_id),
						     static_cast<unsigned long long>(seq), erased,
						     static_cast<unsigned long long>(n), m_retained_dispatches.size());
					}
				}
			}
			continue; // DEFER-REPLAY3: next record shifted into this slot
		}
		{
			const uint64_t n = log_outcome(counters.replayed, "replayed");
			if (n <= 16 || n % 64 == 0) {
				LOGF("[kyty-defer-replay] replayed kind=%s shader=0x%016llx module=0x%016llx seq=%llu "
				     "replayed=%llu dropped_validation=%llu requeued=%llu expired=%llu orphaned=%llu "
				     "live_match=%llu live_records=%zu tainted_total=%llu\n", // DEFER-PASS-FIX2 (MAJOR-3): tainted_total appended
				     DeferredReplayKindName(kind), static_cast<unsigned long long>(hash),
				     static_cast<unsigned long long>(module_id), static_cast<unsigned long long>(seq),
				     static_cast<unsigned long long>(n),
				     static_cast<unsigned long long>(
				         counters.dropped_validation.load(std::memory_order_relaxed)),
				     static_cast<unsigned long long>(counters.requeued.load(std::memory_order_relaxed)),
				     static_cast<unsigned long long>(counters.expired.load(std::memory_order_relaxed)),
				     static_cast<unsigned long long>(counters.orphaned.load(std::memory_order_relaxed)),
				     static_cast<unsigned long long>(
				         counters.live_match_dropped.load(std::memory_order_relaxed)),
				     m_retained_dispatches.size(),
				     static_cast<unsigned long long>(
				         counters.tainted.load(std::memory_order_relaxed))); // DEFER-PASS-FIX2 (MAJOR-3)
			}
		}
		// DEFER-REPLAY3: incremental producer confirmation. Step-2
		// condition preserved exactly (confirm only when ALL producer
		// records for the key are gone; partial groups defer; confirmed
		// records stay erased; zero erased == orphan counted), but
		// evaluated at the moment the group's last record is erased
		// instead of end-of-loop, so consumers later in seq order latch
		// and replay in this same pass. Success (erased>0) additionally
		// feeds the producer-confirmation set (DEFER2-FIX2 (MAJOR-1):
		// unconditionally, see below) and -- consumers_enabled only --
		// latches consumers; try_latch_consumers stays gated, so no
		// deps_satisfied latch is set in producer-only mode.
		// DEFER2-FIX (M1): any drop/expiry for this key this pass blocks
		// confirmation (success+drop mix leaving zero records included).
		// DEFER3-FIX2 (MAJOR-2c): a tainted producer execution (DEFER2-FIX
		// B3 inputs_tainted, set pre-tail and consumed by the taint
		// registration above) also suppresses confirmation: do NOT call
		// NoteProducerReplayed (it would erase the just-registered taint
		// entry/ranges) and do NOT push the key to the confirmed set
		// (downstream consumers simply never latch on it; dep-expire/TTL
		// path). The record itself is already erased above (execution
		// happened). DEFER-PASS-FIX2 (MAJOR-3): this suppression is now
		// counted/throttled-logged at the taint-registration site above
		// (counters.tainted / `tainted` log line); no separate log here.
		if (!producer_record_exists(hash, module_id) && !key_dropped_or_expired(hash, module_id) &&
		    !inputs_tainted) { // DEFER3-FIX2 (MAJOR-2c)
			const uint32_t erased =
			    m_context.GetPipelineCache().NoteProducerReplayed(hash, module_id);
			if (erased == 0) {
				const uint64_t n = counters.orphaned.fetch_add(1, std::memory_order_relaxed) + 1;
				if (n <= 16 || n % 64 == 0) {
					LOGF("[kyty-defer-replay] orphaned shader=0x%016llx module=0x%016llx reason=no-deferred-entry "
					     "orphaned=%llu live_records=%zu\n",
					     static_cast<unsigned long long>(hash), static_cast<unsigned long long>(module_id),
					     static_cast<unsigned long long>(n), m_retained_dispatches.size());
				}
			} else {
				if (erased <= 16) {
					LOGF("[kyty-defer-replay] confirmed shader=0x%016llx module=0x%016llx erased=%u live_records=%zu\n",
					     static_cast<unsigned long long>(hash), static_cast<unsigned long long>(module_id), erased,
					     m_retained_dispatches.size());
				}
				// DEFER2-FIX2 (MAJOR-1): producer confirmation insert is
				// UNconditional -- whenever NoteProducerReplayed succeeds
				// for a producer group, regardless of the consumers env.
				// Gating it on consumers_enabled (the removed predicate)
				// made the confirmed set permanently empty in
				// producer-only mode, so producer readiness (key_confirmed
				// + no remaining producer record; never deps_satisfied)
				// could never be satisfied by a same-pass predecessor.
				// Only the latch evaluation stays consumers_enabled-gated.
				DeferredKeyConfirm(counters, hash, module_id); // DEFER3-FIX (MINOR-1); DEFER2-FIX2 (MAJOR-1)
				mark_satisfied_this_pass(hash, module_id);     // DEFER2-FIX2 (MAJOR-2a): alongside confirm insert
				if (consumers_enabled) {                       // DEFER-REPLAY3: latch eval only
					try_latch_consumers();
				}
			}
		}
		// index stays: next record shifted into this slot
	}
}

}
