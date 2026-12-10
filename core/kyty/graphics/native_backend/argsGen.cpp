#include "graphics/native_backend/argsGen.h"

#include "graphics/native_backend/backend/argsGenShaders.h"

#include <array>
#include <utility>

namespace Libs::Graphics::NativeBackend {
namespace {

constexpr uint32_t kSpirVMagic = 0x07230203u;

struct RoleRange {
	VkBuffer buffer = VK_NULL_HANDLE;
	uint64_t begin  = 0; // words, relative to the buffer base
	uint64_t end    = 0; // exclusive
	bool     present = false;
};

bool SetReject(ArgsGenReject* out, ArgsGenReject reject) noexcept {
	if (out != nullptr) *out = reject;
	return false;
}

ArgsGenPipelineResult FailPipe(BackendError error, std::string message, VkResult vk = VK_SUCCESS) {
	ArgsGenPipelineResult result;
	result.ok        = false;
	result.error     = error;
	result.vk_result = vk;
	result.message   = std::move(message);
	return result;
}

bool CreateDispatchComplete(const VulkanDispatch& d) noexcept {
	return d.create_shader_module != nullptr && d.destroy_shader_module != nullptr &&
	       d.create_descriptor_set_layout != nullptr && d.destroy_descriptor_set_layout != nullptr &&
	       d.create_pipeline_layout != nullptr && d.destroy_pipeline_layout != nullptr &&
	       d.create_compute_pipelines != nullptr && d.destroy_pipeline != nullptr;
}

bool OffsetToWords(VkDeviceSize byte_offset, uint32_t& words_out) noexcept {
	if ((byte_offset & 3u) != 0) return false;
	const uint64_t words = byte_offset / sizeof(uint32_t);
	if (words > 0xffffffffull) return false;
	words_out = static_cast<uint32_t>(words);
	return true;
}

// Highest counter word index (relative index) the enabled writes read,
// or UINT32_MAX sentinel via `any` when nothing reads counters. Mirrors
// the conditional reads in argsGen.comp exactly.
void AccessedCounterWords(const ArgsGenDesc& desc, bool& need_lo_word, bool& need_hi_word,
                          bool& need_draw_word, uint32_t& draw_word_index_out) noexcept {
	need_lo_word         = desc.write_lo || (desc.write_draw && desc.draw_count_word_index == kArgsGenCounterWordLo);
	need_hi_word         = desc.write_hi || (desc.write_draw && desc.draw_count_word_index == kArgsGenCounterWordHi);
	need_draw_word       = desc.write_draw && desc.draw_count_word_index != kArgsGenCounterWordLo &&
	                       desc.draw_count_word_index != kArgsGenCounterWordHi;
	draw_word_index_out  = desc.draw_count_word_index;
}

} // namespace

ArgsGenReject ValidateArgsGenDesc(const ArgsGenDesc& desc) noexcept {
	if (!desc.write_lo && !desc.write_hi && !desc.write_draw) {
		return ArgsGenReject::InvalidArgument;
	}

	uint32_t counter_words_off = 0, flag_words_off = 0, lo_words_off = 0, hi_words_off = 0, draw_words_off = 0;
	// Alignment is required for every role the shader can touch, even
	// when its write is disabled (offsets are pushed unconditionally).
	if (!OffsetToWords(desc.counter_offset_bytes, counter_words_off) ||
	    !OffsetToWords(desc.flag_offset_bytes, flag_words_off) ||
	    !OffsetToWords(desc.dispatch_lo_offset_bytes, lo_words_off) ||
	    !OffsetToWords(desc.dispatch_hi_offset_bytes, hi_words_off) ||
	    !OffsetToWords(desc.draw_offset_bytes, draw_words_off)) {
		return ArgsGenReject::MisalignedOffset;
	}
	if ((desc.draw_offset_bytes & 15u) != 0) {
		return ArgsGenReject::MisalignedOffset;
	}

	bool need_lo_word = false, need_hi_word = false, need_draw_word = false;
	uint32_t draw_word_index = 0;
	AccessedCounterWords(desc, need_lo_word, need_hi_word, need_draw_word, draw_word_index);

	const bool reads_counters = need_lo_word || need_hi_word || need_draw_word;
	if (reads_counters) {
		if (desc.counter_buffer == VK_NULL_HANDLE) return ArgsGenReject::NullBuffer;
		if (need_lo_word && desc.counter_capacity_words <= kArgsGenCounterWordLo) {
			return ArgsGenReject::CounterWordOutOfRange;
		}
		if (need_hi_word && desc.counter_capacity_words <= kArgsGenCounterWordHi) {
			return ArgsGenReject::CounterWordOutOfRange;
		}
		if (need_draw_word &&
		    static_cast<uint64_t>(draw_word_index) >= desc.counter_capacity_words) {
			return ArgsGenReject::CounterWordOutOfRange;
		}
		if (static_cast<uint64_t>(counter_words_off) + desc.counter_capacity_words > 0xffffffffull &&
		    reads_counters) {
			// The shader indexes counter_offset_words + word; the sum must
			// stay inside u32. Capacities are integrator-derived buffer
			// sizes, so this only fires on inconsistent descriptors.
			const uint64_t max_index = need_draw_word ? draw_word_index
			                              : need_hi_word ? kArgsGenCounterWordHi
			                                           : kArgsGenCounterWordLo;
			if (static_cast<uint64_t>(counter_words_off) + max_index > 0xffffffffull) {
				return ArgsGenReject::OffsetOverflow;
			}
		}
	}

	// The halving decision always reads the flag word on-device.
	if (desc.flag_buffer == VK_NULL_HANDLE) return ArgsGenReject::NullBuffer;
	if (desc.flag_capacity_words < 1) return ArgsGenReject::FlagWordOutOfRange;

	if (desc.write_lo) {
		if (desc.dispatch_lo_buffer == VK_NULL_HANDLE) return ArgsGenReject::NullBuffer;
		if (desc.dispatch_lo_capacity_words < 1) return ArgsGenReject::DispatchLoOutOfRange;
	}
	if (desc.write_hi) {
		if (desc.dispatch_hi_buffer == VK_NULL_HANDLE) return ArgsGenReject::NullBuffer;
		if (desc.dispatch_hi_capacity_words < 1) return ArgsGenReject::DispatchHiOutOfRange;
	}
	if (desc.write_draw) {
		if (desc.draw_buffer == VK_NULL_HANDLE) return ArgsGenReject::NullBuffer;
		if (desc.draw_capacity_words < 4) return ArgsGenReject::DrawRecordOutOfRange;
	}

	// Aliasing: same VkBuffer in several roles is allowed only when the
	// accessed ranges are identical (the shader reads all inputs into
	// locals before storing) or disjoint. Partial overlap is rejected.
	std::array<RoleRange, 8> ranges{}; // <=3 counter words + flag + lo + hi + draw
	uint32_t range_count = 0;
	auto push_range = [&](VkBuffer buffer, uint32_t words_off, uint32_t length) {
		RoleRange& r      = ranges[range_count++];
		r.buffer          = buffer;
		r.begin           = words_off;
		r.end            = static_cast<uint64_t>(words_off) + length;
		r.present         = true;
	};
	// Word-precise counter ranges: the shader touches only the words
	// its enabled writes need (4, 5, and/or the draw index).
	if (need_lo_word) push_range(desc.counter_buffer, counter_words_off + kArgsGenCounterWordLo, 1);
	if (need_hi_word) push_range(desc.counter_buffer, counter_words_off + kArgsGenCounterWordHi, 1);
	if (need_draw_word) push_range(desc.counter_buffer, counter_words_off + draw_word_index, 1);
	push_range(desc.flag_buffer, flag_words_off, 1);
	if (desc.write_lo) push_range(desc.dispatch_lo_buffer, lo_words_off, 1);
	if (desc.write_hi) push_range(desc.dispatch_hi_buffer, hi_words_off, 1);
	if (desc.write_draw) push_range(desc.draw_buffer, draw_words_off, 4);
	for (uint32_t i = 0; i < range_count; ++i) {
		for (uint32_t j = i + 1; j < range_count; ++j) {
			if (ranges[i].buffer != ranges[j].buffer) continue;
			if (ranges[i].begin == ranges[j].begin && ranges[i].end == ranges[j].end) continue; // read-first safe
			if (ranges[i].begin < ranges[j].end && ranges[j].begin < ranges[i].end) {
				return ArgsGenReject::PartialOverlap;
			}
		}
	}

	return ArgsGenReject::None;
}

const char* ArgsGenRejectName(ArgsGenReject reject) noexcept {
	switch (reject) {
	case ArgsGenReject::None: return "none";
	case ArgsGenReject::InvalidArgument: return "invalid-argument";
	case ArgsGenReject::NullBuffer: return "null-buffer";
	case ArgsGenReject::MisalignedOffset: return "misaligned-offset";
	case ArgsGenReject::CounterWordOutOfRange: return "counter-word-out-of-range";
	case ArgsGenReject::FlagWordOutOfRange: return "flag-word-out-of-range";
	case ArgsGenReject::DispatchLoOutOfRange: return "dispatch-lo-out-of-range";
	case ArgsGenReject::DispatchHiOutOfRange: return "dispatch-hi-out-of-range";
	case ArgsGenReject::DrawRecordOutOfRange: return "draw-record-out-of-range";
	case ArgsGenReject::OffsetOverflow: return "offset-overflow";
	case ArgsGenReject::PartialOverlap: return "partial-overlap";
	}
	return "unknown";
}

bool ArgsGenGuestReference(const ArgsGenHostInputs& in, ArgsGenHostOutputs& out) noexcept {
	out = {};
	if (!in.write_lo && !in.write_hi && !in.write_draw) return false;
	// Literal guest d812: flag word from the SRT-indirected pointer,
	// halve iff bit0 set and bit1 clear; second word copied verbatim.
	const uint32_t flags  = in.flags;
	const bool     halve  = ((flags & 1u) != 0u) && ((flags & 2u) == 0u);
	if (in.write_lo) {
		if (in.counters == nullptr || in.counter_words <= kArgsGenCounterWordLo) return false;
		out.lo_written = true;
		out.lo         = halve ? (in.counters[kArgsGenCounterWordLo] >> 1u)
		                        : in.counters[kArgsGenCounterWordLo];
	}
	if (in.write_hi) {
		if (in.counters == nullptr || in.counter_words <= kArgsGenCounterWordHi) return false;
		out.hi_written = true;
		out.hi         = in.counters[kArgsGenCounterWordHi];
	}
	if (in.write_draw) {
		if (in.counters == nullptr || in.draw_count_word_index >= in.counter_words) return false;
		uint32_t count = in.counters[in.draw_count_word_index];
		if (in.draw_apply_halving && halve) count >>= 1u;
		out.draw_written = true;
		out.draw[0]      = count;
		out.draw[1]      = in.instances;
		out.draw[2]      = in.first_vertex;
		out.draw[3]      = in.first_instance;
	}
	return true;
}

bool ArgsGenHostModel(const ArgsGenHostInputs& in, ArgsGenHostOutputs& out) noexcept {
	out = {};
	// Mirror of argsGen.comp: conditional reads keyed on the enable
	// bits, read-all-before-write locals, draw count_word dispatch.
	const bool write_lo   = in.write_lo;
	const bool write_hi   = in.write_hi;
	const bool write_draw = in.write_draw;
	if (!write_lo && !write_hi && !write_draw) return false;
	if (in.counters == nullptr && (write_lo || write_hi || write_draw)) return false;

	uint32_t c_lo = 0, c_hi = 0, c_draw = 0;
	if (write_lo || (write_draw && in.draw_count_word_index == kArgsGenCounterWordLo)) {
		if (in.counter_words <= kArgsGenCounterWordLo) return false;
		c_lo = in.counters[kArgsGenCounterWordLo];
	}
	if (write_hi || (write_draw && in.draw_count_word_index == kArgsGenCounterWordHi)) {
		if (in.counter_words <= kArgsGenCounterWordHi) return false;
		c_hi = in.counters[kArgsGenCounterWordHi];
	}
	if (write_draw && in.draw_count_word_index != kArgsGenCounterWordLo &&
	    in.draw_count_word_index != kArgsGenCounterWordHi) {
		if (in.draw_count_word_index >= in.counter_words) return false;
		c_draw = in.counters[in.draw_count_word_index];
	}
	const bool halve = ArgsGenHalveCondition(in.flags) != 0;
	if (write_lo) {
		out.lo_written = true;
		out.lo         = halve ? (c_lo >> 1u) : c_lo;
	}
	if (write_hi) {
		out.hi_written = true;
		out.hi         = c_hi;
	}
	if (write_draw) {
		const uint32_t dw = in.draw_count_word_index == kArgsGenCounterWordLo    ? c_lo
		                    : in.draw_count_word_index == kArgsGenCounterWordHi ? c_hi
		                                                                        : c_draw;
		out.draw_written = true;
		out.draw[0]      = (in.draw_apply_halving && halve) ? (dw >> 1u) : dw;
		out.draw[1]      = in.instances;
		out.draw[2]      = in.first_vertex;
		out.draw[3]      = in.first_instance;
	}
	return true;
}

ArgsGenPipelineResult CreateArgsGenPipeline(VkDevice device, const VulkanDispatch& dispatch,
                                            VkPipelineCache pipeline_cache) {
	if (device == VK_NULL_HANDLE) {
		return FailPipe(BackendError::InvalidArgument, "CreateArgsGenPipeline: null VkDevice");
	}
	const std::span<const uint32_t> spirv(kArgsGenSpirV, kArgsGenSpirVCount);
	if (spirv.size() < 5 || spirv[0] != kSpirVMagic) {
		return FailPipe(BackendError::InvalidSpirV, "CreateArgsGenPipeline: embedded SPIR-V has bad header");
	}
	if (!CreateDispatchComplete(dispatch)) {
		return FailPipe(BackendError::MissingDispatch, "CreateArgsGenPipeline: incomplete Vulkan create dispatch");
	}

	ArgsGenPipeline created;

	std::array<VkDescriptorSetLayoutBinding, 5> bindings{};
	for (uint32_t i = 0; i < 5; ++i) {
		bindings[i].binding         = i;
		bindings[i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bindings[i].descriptorCount = 1;
		bindings[i].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
	}
	VkDescriptorSetLayoutCreateInfo set_info{};
	set_info.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	set_info.bindingCount = static_cast<uint32_t>(bindings.size());
	set_info.pBindings    = bindings.data();
	VkResult result = dispatch.create_descriptor_set_layout(device, &set_info, nullptr, &created.set_layout);
	if (result != VK_SUCCESS) {
		return FailPipe(BackendError::VulkanFailure, "CreateArgsGenPipeline: vkCreateDescriptorSetLayout failed",
		                result);
	}

	VkPushConstantRange push_range{};
	push_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	push_range.offset     = 0;
	push_range.size       = kArgsGenPushConstantSize;
	VkPipelineLayoutCreateInfo layout_info{};
	layout_info.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layout_info.setLayoutCount         = 1;
	layout_info.pSetLayouts            = &created.set_layout;
	layout_info.pushConstantRangeCount = 1;
	layout_info.pPushConstantRanges    = &push_range;
	result = dispatch.create_pipeline_layout(device, &layout_info, nullptr, &created.layout);
	if (result != VK_SUCCESS) {
		DestroyArgsGenPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreateArgsGenPipeline: vkCreatePipelineLayout failed", result);
	}

	VkShaderModule module = VK_NULL_HANDLE;
	VkShaderModuleCreateInfo module_info{};
	module_info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	module_info.codeSize = spirv.size() * sizeof(uint32_t);
	module_info.pCode    = spirv.data();
	result               = dispatch.create_shader_module(device, &module_info, nullptr, &module);
	if (result != VK_SUCCESS) {
		if (module != VK_NULL_HANDLE) dispatch.destroy_shader_module(device, module, nullptr);
		DestroyArgsGenPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreateArgsGenPipeline: vkCreateShaderModule failed", result);
	}

	VkPipelineShaderStageCreateInfo stage{};
	stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
	stage.module = module;
	stage.pName  = "main";
	VkComputePipelineCreateInfo pipeline_info{};
	pipeline_info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	pipeline_info.stage = stage;
	pipeline_info.layout = created.layout;
	result               = dispatch.create_compute_pipelines(device, pipeline_cache, 1, &pipeline_info, nullptr,
	                                                         &created.pipeline);
	dispatch.destroy_shader_module(device, module, nullptr);
	if (result != VK_SUCCESS) {
		DestroyArgsGenPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreateArgsGenPipeline: vkCreateComputePipelines failed",
		                result);
	}

	ArgsGenPipelineResult out;
	out.ok    = true;
	out.value = created;
	return out;
}

void DestroyArgsGenPipeline(VkDevice device, const VulkanDispatch& dispatch,
                            ArgsGenPipeline& pipeline) noexcept {
	if (device == VK_NULL_HANDLE || !CreateDispatchComplete(dispatch)) {
		pipeline = {};
		return;
	}
	if (pipeline.pipeline != VK_NULL_HANDLE) dispatch.destroy_pipeline(device, pipeline.pipeline, nullptr);
	if (pipeline.layout != VK_NULL_HANDLE) dispatch.destroy_pipeline_layout(device, pipeline.layout, nullptr);
	if (pipeline.set_layout != VK_NULL_HANDLE) {
		dispatch.destroy_descriptor_set_layout(device, pipeline.set_layout, nullptr);
	}
	pipeline = {};
}

bool RecordArgsGen(VkCommandBuffer cmd, const VulkanDispatch& dispatch, const ArgsGenPipeline& pipeline,
                   VkDescriptorSet set, const ArgsGenDesc& desc, ArgsGenReject* reject_out) noexcept {
	if (cmd == VK_NULL_HANDLE || set == VK_NULL_HANDLE || !pipeline.valid()) {
		return SetReject(reject_out, ArgsGenReject::InvalidArgument);
	}
	const ArgsGenReject validation = ValidateArgsGenDesc(desc);
	if (validation != ArgsGenReject::None) return SetReject(reject_out, validation);

	if (dispatch.cmd_bind_pipeline == nullptr || dispatch.cmd_bind_descriptor_sets == nullptr ||
	    dispatch.cmd_push_constants == nullptr || dispatch.cmd_dispatch == nullptr ||
	    (desc.barrier_before && dispatch.cmd_pipeline_barrier == nullptr)) {
		return SetReject(reject_out, ArgsGenReject::InvalidArgument);
	}

	uint32_t counter_words_off = 0, flag_words_off = 0, lo_words_off = 0, hi_words_off = 0, draw_words_off = 0;
	OffsetToWords(desc.counter_offset_bytes, counter_words_off);
	OffsetToWords(desc.flag_offset_bytes, flag_words_off);
	OffsetToWords(desc.dispatch_lo_offset_bytes, lo_words_off);
	OffsetToWords(desc.dispatch_hi_offset_bytes, hi_words_off);
	OffsetToWords(desc.draw_offset_bytes, draw_words_off);

	if (desc.barrier_before) {
		std::array<VkBufferMemoryBarrier, 5> barriers{};
		uint32_t barrier_count = 0;
		auto add_barrier = [&](VkBuffer buffer) {
			for (uint32_t i = 0; i < barrier_count; ++i) {
				if (barriers[i].buffer == buffer) return; // deduplicate aliased roles
			}
			VkBufferMemoryBarrier& barrier = barriers[barrier_count++];
			barrier.sType                  = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
			barrier.srcAccessMask          = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
			barrier.dstAccessMask          = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
			barrier.srcQueueFamilyIndex    = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex    = VK_QUEUE_FAMILY_IGNORED;
			barrier.buffer                 = buffer;
			barrier.offset                 = 0;
			barrier.size                   = VK_WHOLE_SIZE;
		};
		if (desc.counter_buffer != VK_NULL_HANDLE) add_barrier(desc.counter_buffer);
		if (desc.flag_buffer != VK_NULL_HANDLE) add_barrier(desc.flag_buffer);
		if (desc.write_lo) add_barrier(desc.dispatch_lo_buffer);
		if (desc.write_hi) add_barrier(desc.dispatch_hi_buffer);
		if (desc.write_draw) add_barrier(desc.draw_buffer);
		dispatch.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, barrier_count, barriers.data(),
		                              0, nullptr);
	}

	uint32_t enables = 0;
	if (desc.write_lo) enables |= kArgsGenEnableWriteLo;
	if (desc.write_hi) enables |= kArgsGenEnableWriteHi;
	if (desc.write_draw) enables |= kArgsGenEnableWriteDraw;
	if (desc.draw_apply_halving) enables |= kArgsGenEnableDrawHalve;

	dispatch.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
	dispatch.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.layout, 0, 1, &set, 0, nullptr);
	const ArgsGenPushConstants push{counter_words_off,
	                                flag_words_off,
	                                lo_words_off,
	                                hi_words_off,
	                                draw_words_off,
	                                desc.draw_instances,
	                                desc.draw_first_vertex,
	                                desc.draw_first_instance,
	                                desc.draw_count_word_index,
	                                enables,
	                                0, 0, 0, 0, 0, 0};
	dispatch.cmd_push_constants(cmd, pipeline.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
	                            static_cast<uint32_t>(sizeof(push)), &push);
	dispatch.cmd_dispatch(cmd, 1, 1, 1);
	if (reject_out != nullptr) *reject_out = ArgsGenReject::None;
	return true;
}

} // namespace Libs::Graphics::NativeBackend
