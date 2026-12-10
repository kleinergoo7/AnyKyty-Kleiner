#include "graphics/native_backend/prefixScan.h"

#include "graphics/native_backend/backend/prefixScanShaders.h"

#include <array>
#include <cstring>
#include <utility>

namespace Libs::Graphics::NativeBackend {
namespace {

constexpr uint32_t kSpirVMagic = 0x07230203u;

bool SetReject(PrefixScanReject* out, PrefixScanReject reject) noexcept {
	if (out != nullptr) *out = reject;
	return false;
}

PrefixScanPipelineResult FailPipe(BackendError error, std::string message, VkResult vk = VK_SUCCESS) {
	PrefixScanPipelineResult result;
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

} // namespace

PrefixScanCountValidation ValidatePrefixScanCount(uint32_t count, PrefixScanCountSource source,
                                                  uint32_t input_capacity_elems,
                                                  uint32_t output_capacity_elems) noexcept {
	switch (source) {
		case PrefixScanCountSource::BufferWord108HostVerified:
		case PrefixScanCountSource::DescriptorNumRecordsProvenEqual:
		case PrefixScanCountSource::HostKnown:
			break;
		case PrefixScanCountSource::Unknown:
		case PrefixScanCountSource::BufferWord108Unverified:
		default:
			return {false, PrefixScanReject::UnprovenCountSource};
	}
	if (count > input_capacity_elems) return {false, PrefixScanReject::CountExceedsInputCapacity};
	if (count > output_capacity_elems) return {false, PrefixScanReject::CountExceedsOutputCapacity};
	return {true, PrefixScanReject::None};
}

PrefixScanPipelineResult CreatePrefixScanPipeline(VkDevice device, const VulkanDispatch& dispatch,
                                                  uint32_t subgroup_size, VkPipelineCache pipeline_cache) {
	if (device == VK_NULL_HANDLE) {
		return FailPipe(BackendError::InvalidArgument, "CreatePrefixScanPipeline: null VkDevice");
	}
	if (subgroup_size != kPrefixScanRequiredSubgroupSize) {
		return FailPipe(BackendError::InvalidArgument,
		                "CreatePrefixScanPipeline: subgroup size must be 64 (Polaris/GFX8 wave64)");
	}
	const std::span<const uint32_t> spirv(kPrefixScanSpirV, kPrefixScanSpirVCount);
	if (spirv.size() < 5 || spirv[0] != kSpirVMagic) {
		return FailPipe(BackendError::InvalidSpirV, "CreatePrefixScanPipeline: embedded SPIR-V has bad header");
	}
	if (!CreateDispatchComplete(dispatch)) {
		return FailPipe(BackendError::MissingDispatch, "CreatePrefixScanPipeline: incomplete Vulkan create dispatch");
	}

	PrefixScanPipeline created;
	created.subgroup_size = subgroup_size;

	std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
	for (uint32_t i = 0; i < 2; ++i) {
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
		return FailPipe(BackendError::VulkanFailure, "CreatePrefixScanPipeline: vkCreateDescriptorSetLayout failed",
		                result);
	}

	VkPushConstantRange push_range{};
	push_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	push_range.offset     = 0;
	push_range.size       = kPrefixScanPushConstantSize;
	VkPipelineLayoutCreateInfo layout_info{};
	layout_info.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layout_info.setLayoutCount         = 1;
	layout_info.pSetLayouts            = &created.set_layout;
	layout_info.pushConstantRangeCount = 1;
	layout_info.pPushConstantRanges    = &push_range;
	result = dispatch.create_pipeline_layout(device, &layout_info, nullptr, &created.layout);
	if (result != VK_SUCCESS) {
		DestroyPrefixScanPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreatePrefixScanPipeline: vkCreatePipelineLayout failed", result);
	}

	VkShaderModule module = VK_NULL_HANDLE;
	VkShaderModuleCreateInfo module_info{};
	module_info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	module_info.codeSize = spirv.size() * sizeof(uint32_t);
	module_info.pCode    = spirv.data();
	result               = dispatch.create_shader_module(device, &module_info, nullptr, &module);
	if (result != VK_SUCCESS) {
		if (module != VK_NULL_HANDLE) dispatch.destroy_shader_module(device, module, nullptr);
		DestroyPrefixScanPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreatePrefixScanPipeline: vkCreateShaderModule failed", result);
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
		DestroyPrefixScanPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreatePrefixScanPipeline: vkCreateComputePipelines failed",
		                result);
	}

	PrefixScanPipelineResult out;
	out.ok    = true;
	out.value = created;
	return out;
}

void DestroyPrefixScanPipeline(VkDevice device, const VulkanDispatch& dispatch,
                               PrefixScanPipeline& pipeline) noexcept {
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

bool RecordPrefixScan(VkCommandBuffer cmd, const VulkanDispatch& dispatch, const PrefixScanPipeline& pipeline,
                      VkDescriptorSet set, const PrefixScanDesc& desc, PrefixScanReject* reject_out) noexcept {
	if (cmd == VK_NULL_HANDLE || set == VK_NULL_HANDLE || !pipeline.valid()) {
		return SetReject(reject_out, PrefixScanReject::InvalidArgument);
	}
	if (desc.input_buffer == VK_NULL_HANDLE || desc.output_buffer == VK_NULL_HANDLE) {
		return SetReject(reject_out, PrefixScanReject::NullBuffer);
	}
	if (desc.subgroup_size != 0 && desc.subgroup_size != kPrefixScanRequiredSubgroupSize) {
		return SetReject(reject_out, PrefixScanReject::InvalidSubgroupSize);
	}
	if ((desc.input_offset_bytes & 3u) != 0 || (desc.output_offset_bytes & 3u) != 0) {
		return SetReject(reject_out, PrefixScanReject::MisalignedOffset);
	}
	const PrefixScanCountValidation validation =
	    ValidatePrefixScanCount(desc.count, desc.count_source, desc.input_capacity_elems, desc.output_capacity_elems);
	if (!validation) return SetReject(reject_out, validation.reject);

	const uint64_t in_offset_elems  = desc.input_offset_bytes / sizeof(uint32_t);
	const uint64_t out_offset_elems = desc.output_offset_bytes / sizeof(uint32_t);
	if (in_offset_elems + desc.count > 0xffffffffull || out_offset_elems + desc.count > 0xffffffffull) {
		return SetReject(reject_out, PrefixScanReject::OffsetOverflow);
	}
	if (desc.input_buffer == desc.output_buffer && desc.input_offset_bytes != desc.output_offset_bytes &&
	    desc.count != 0) {
		const uint64_t in_begin   = in_offset_elems;
		const uint64_t in_end     = in_begin + desc.count;
		const uint64_t out_begin  = out_offset_elems;
		const uint64_t out_end    = out_begin + desc.count;
		if (in_begin < out_end && out_begin < in_end) {
			return SetReject(reject_out, PrefixScanReject::PartialOverlap);
		}
	}

	if (desc.count == 0) {
		if (reject_out != nullptr) *reject_out = PrefixScanReject::None;
		return true;
	}

	if (dispatch.cmd_bind_pipeline == nullptr || dispatch.cmd_bind_descriptor_sets == nullptr ||
	    dispatch.cmd_push_constants == nullptr || dispatch.cmd_dispatch == nullptr ||
	    (desc.barrier_before && dispatch.cmd_pipeline_barrier == nullptr)) {
		return SetReject(reject_out, PrefixScanReject::InvalidArgument);
	}

	if (desc.barrier_before) {
		std::array<VkBufferMemoryBarrier, 2> barriers{};
		uint32_t barrier_count = 0;
		auto add_barrier = [&](VkBuffer buffer) {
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
		add_barrier(desc.input_buffer);
		if (desc.output_buffer != desc.input_buffer) add_barrier(desc.output_buffer);
		dispatch.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, barrier_count, barriers.data(),
		                              0, nullptr);
	}

	dispatch.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
	dispatch.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.layout, 0, 1, &set, 0, nullptr);
	const PrefixScanPushConstants push{desc.count, static_cast<uint32_t>(in_offset_elems),
	                                   static_cast<uint32_t>(out_offset_elems), 0};
	dispatch.cmd_push_constants(cmd, pipeline.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
	                            static_cast<uint32_t>(sizeof(push)), &push);
	dispatch.cmd_dispatch(cmd, 1, 1, 1);
	if (reject_out != nullptr) *reject_out = PrefixScanReject::None;
	return true;
}

const char* PrefixScanRejectName(PrefixScanReject reject) noexcept {
	switch (reject) {
		case PrefixScanReject::None: return "none";
		case PrefixScanReject::UnprovenCountSource: return "unproven-count-source";
		case PrefixScanReject::CountExceedsInputCapacity: return "count-exceeds-input-capacity";
		case PrefixScanReject::CountExceedsOutputCapacity: return "count-exceeds-output-capacity";
		case PrefixScanReject::MisalignedOffset: return "misaligned-offset";
		case PrefixScanReject::PartialOverlap: return "partial-overlap";
		case PrefixScanReject::OffsetOverflow: return "offset-overflow";
		case PrefixScanReject::NullBuffer: return "null-buffer";
		case PrefixScanReject::InvalidSubgroupSize: return "invalid-subgroup-size";
		case PrefixScanReject::InvalidArgument: return "invalid-argument";
		case PrefixScanReject::MagicPairMismatch: return "magic-pair-mismatch";
		case PrefixScanReject::MergeInputNaN: return "merge-input-nan";
		case PrefixScanReject::InvalidPreamblePlan: return "invalid-preamble-plan";
		case PrefixScanReject::MissingCopyDispatch: return "missing-copy-dispatch";
	}
	return "unknown";
}

namespace {

constexpr uint32_t kPosInf     = 0x7f800000u;
constexpr uint32_t kNegInf     = 0xff800000u;
constexpr uint32_t kNegOneBits = 0xffffffffu;

bool IsNaNBits(uint32_t v) noexcept {
	return (v & 0x7f800000u) == 0x7f800000u && (v & 0x007fffffu) != 0;
}
float BitsToFloat(uint32_t v) noexcept {
	float f;
	std::memcpy(&f, &v, sizeof(f));
	return f;
}
// GCN V_MIN_F32/V_MAX_F32 on non-NaN operands (NaN rejected by caller):
// ordinary float compare; +-0 ties resolve to -0 (min) / +0 (max).
uint32_t MinF32Bits(uint32_t a, uint32_t b) noexcept {
	const float fa = BitsToFloat(a);
	const float fb = BitsToFloat(b);
	if (fa < fb) return a;
	if (fb < fa) return b;
	if (fa == 0.0f) { // both zero: either sign combination
		return ((a | b) & 0x80000000u) != 0 ? 0x80000000u : 0u;
	}
	return a;
}
uint32_t MaxF32Bits(uint32_t a, uint32_t b) noexcept {
	const float fa = BitsToFloat(a);
	const float fb = BitsToFloat(b);
	if (fa > fb) return a;
	if (fb > fa) return b;
	if (fa == 0.0f) {
		return (a & b & 0x80000000u) == 0 ? 0u : 0x80000000u; // -0 only if both -0
	}
	return a;
}
uint32_t Min3Bits(uint32_t a, uint32_t b, uint32_t c) noexcept { return MinF32Bits(MinF32Bits(a, b), c); }
uint32_t Max3Bits(uint32_t a, uint32_t b, uint32_t c) noexcept { return MaxF32Bits(MaxF32Bits(a, b), c); }

} // namespace

bool ComputePrefixScanPreamble(const uint32_t* a_words, const uint32_t* b_pre_words,
                               PrefixScanPreamblePlan* out, PrefixScanReject* reject_out) noexcept {
	if (out != nullptr) *out = {};
	if (a_words == nullptr || out == nullptr) {
		return SetReject(reject_out, PrefixScanReject::InvalidPreamblePlan);
	}
	// Capture every input word BEFORE writing the tail image: the tail
	// overwrites A+236 (magic w0, in the A+224 store) and A+240.
	const uint32_t a24_w0   = a_words[24 / 4];
	const uint32_t a144     = a_words[144 / 4];
	const uint32_t a148     = a_words[148 / 4];
	const uint32_t a236_w0  = a_words[236 / 4];
	const uint32_t a240_w1  = a_words[240 / 4];
	const bool     s2       = (a24_w0 & 16u) != 0;
	const uint32_t shifted  = a24_w0 << 20u;
	const bool     init     = static_cast<int32_t>(shifted) > 0;
	if (a236_w0 != a240_w1) return SetReject(reject_out, PrefixScanReject::MagicPairMismatch);
	if (!init && b_pre_words == nullptr) {
		return SetReject(reject_out, PrefixScanReject::InvalidPreamblePlan);
	}

	PrefixScanPreamblePlan plan;
	plan.ok            = true;
	plan.merge         = !init;
	plan.scan_enabled  = s2;
	plan.count         = a_words[kPrefixScanCountWordOffsetBytes / 4];
	std::memcpy(plan.a_out, a_words, sizeof(plan.a_out));

	uint32_t phi144_c2 = kPosInf; // v21
	uint32_t phi144_c3 = kPosInf; // v22
	uint32_t phi160[4] {kPosInf, kNegInf, kNegInf, kNegInf};
	if (init) {
		plan.b_pre_copy_bytes = kPrefixScanPreambleInitBytes;
		auto row = [&](uint32_t word_index, uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3) {
			plan.b_pre_out[word_index + 0] = c0;
			plan.b_pre_out[word_index + 1] = c1;
			plan.b_pre_out[word_index + 2] = c2;
			plan.b_pre_out[word_index + 3] = c3;
		};
		// Effective-row order (idxen +64 already applied by indexing from eff base).
		row(0, kNegOneBits, kNegOneBits, kNegOneBits, kNegOneBits);          // nom0
		row(4, kPosInf, kPosInf, kPosInf, kNegInf);                          // nom16
		row(8, kNegInf, kNegInf, kPosInf, kPosInf);                          // nom32
		row(12, kPosInf, kNegInf, kNegInf, kNegInf);                         // nom48
		row(16, kPosInf, kPosInf, kPosInf, kNegInf);                         // nom64 = nom16
		row(20, kNegInf, kNegInf, kPosInf, kPosInf);                         // nom80 = nom32
		row(24, kPosInf, kNegInf, kNegInf, kNegInf);                         // nom96 = nom48
		row(28, kNegOneBits, kNegOneBits, kNegOneBits, kNegOneBits);         // nom112
	} else {
		plan.b_pre_copy_bytes = kPrefixScanPreambleMergeCopyBytes;
		std::memcpy(plan.b_pre_out, b_pre_words, kPrefixScanPreambleRowsBytes);
		// Only rows eff+16.. (words 4..27) feed MIN3/MAX3; row0 words feed
		// only the integer mask (a masked 0xffffffff would read as NaN).
		for (uint32_t i = 4; i < kPrefixScanPreambleRowsBytes / 4; ++i) {
			if (IsNaNBits(b_pre_words[i])) {
				return SetReject(reject_out, PrefixScanReject::MergeInputNaN);
			}
		}
		// Mask row eff+0 from row eff+0 (nominal row0).
		for (uint32_t c = 0; c < 4; ++c) {
			plan.b_pre_out[c] = b_pre_words[c] != 0 ? b_pre_words[c] : kNegOneBits;
		}
		const uint32_t* r0  = b_pre_words + 0;  // eff+0  (masked above; masks do not feed MIN/MAX)
		const uint32_t* r16 = b_pre_words + 4;
		const uint32_t* r32 = b_pre_words + 8;
		const uint32_t* r48 = b_pre_words + 12;
		const uint32_t* r64 = b_pre_words + 16;
		const uint32_t* r80 = b_pre_words + 20;
		const uint32_t* r96 = b_pre_words + 24;
		(void)r0;
		// Exact guest asm MIN3/MAX3 register flow (0x200-0x28c). Operands
		// are (dst-source, imm-neutral, other) for the first trio.
		const uint32_t m_a = Min3Bits(r48[0], kPosInf, r16[2]); // v12
		const uint32_t m_b = Min3Bits(r32[3], kPosInf, r16[1]); // v19
		const uint32_t m_c = Min3Bits(r32[2], kPosInf, r16[0]); // v18
		const uint32_t x_a = Max3Bits(r48[3], kNegInf, r32[1]); // v15
		const uint32_t x_b = Max3Bits(r48[2], kNegInf, r32[0]); // v14
		const uint32_t x_c = Max3Bits(r48[1], kNegInf, r16[3]); // v13
		phi160[0]          = Min3Bits(r96[0], m_a, r64[2]);     // v0  -> A+160.c0
		phi144_c3          = Min3Bits(r80[3], m_b, r64[1]);     // v22 -> A+156
		phi144_c2          = Min3Bits(r80[2], m_c, r64[0]);     // v21 -> A+152
		phi160[3]          = Max3Bits(r96[3], x_a, r80[1]);     // v3  -> A+160.c3
		phi160[2]          = Max3Bits(r96[2], x_b, r80[0]);     // v2  -> A+160.c2
		phi160[1]          = Max3Bits(r96[1], x_c, r64[3]);     // v1  -> A+160.c1
	}

	// Common tail (values captured above; store order irrelevant host-side).
	plan.a_out[144 / 4 + 0] = 0;
	plan.a_out[144 / 4 + 1] = a144 + a148;
	plan.a_out[144 / 4 + 2] = phi144_c2;
	plan.a_out[144 / 4 + 3] = phi144_c3;
	plan.a_out[24 / 4 + 0]  = (a24_w0 & 0x9fffffffu) | 0x40000000u;
	// A+28 (word 1) unchanged.
	plan.a_out[128 / 4 + 0] = a236_w0 << 2u;
	plan.a_out[128 / 4 + 1] = s2 ? 1u : 0u;
	plan.a_out[128 / 4 + 2] = s2 ? 1u : 0u;
	plan.a_out[160 / 4 + 0] = phi160[0];
	plan.a_out[160 / 4 + 1] = phi160[1];
	plan.a_out[160 / 4 + 2] = phi160[2];
	plan.a_out[160 / 4 + 3] = phi160[3];
	plan.a_out[240 / 4]     = 0;
	plan.a_out[192 / 4 + 0] = 0;
	plan.a_out[192 / 4 + 1] = 37;
	plan.a_out[192 / 4 + 2] = 0;
	plan.a_out[192 / 4 + 3] = 0;
	plan.a_out[224 / 4 + 0] = 0;
	plan.a_out[224 / 4 + 1] = 0;
	plan.a_out[224 / 4 + 2] = 0;
	plan.a_out[224 / 4 + 3] = 0;

	*out = plan;
	if (reject_out != nullptr) *reject_out = PrefixScanReject::None;
	return true;
}

void ApplyPrefixScanPreambleOverlap(PrefixScanPreamblePlan* plan, int64_t bpre_eff_rel_a_bytes) noexcept {
	if (plan == nullptr || !plan->ok) return;
	if ((bpre_eff_rel_a_bytes & 3) != 0) return; // both bases are dword-aligned when overlapping
	// A words written by the guest common tail (after the B_pre stores):
	// A+24 X2, A+128 X3, A+144 X4, A+160 X4, A+192 X4, A+224 X4, A+240.
	constexpr std::array<uint32_t, 22> kTailWords {6, 7, 32, 33, 34, 36, 37, 38, 39, 40, 41,
	                                                42, 43, 48, 49, 50, 51, 56, 57, 58, 59, 60};
	auto tail_written = [&](uint32_t word) noexcept {
		for (uint32_t t : kTailWords) {
			if (t == word) return true;
		}
		return false;
	};
	const int64_t copy_bytes = static_cast<int64_t>(plan->b_pre_copy_bytes);
	for (uint32_t a_word = 0; a_word < kPrefixScanAStructBytes / sizeof(uint32_t); ++a_word) {
		const int64_t b_rel = static_cast<int64_t>(a_word * sizeof(uint32_t)) - bpre_eff_rel_a_bytes;
		if (b_rel < 0 || b_rel >= copy_bytes) continue;
		const uint32_t b_word = static_cast<uint32_t>(b_rel / static_cast<int64_t>(sizeof(uint32_t)));
		// Guest order: B_pre store first, A tail store second.
		const uint32_t final_value = tail_written(a_word) ? plan->a_out[a_word] : plan->b_pre_out[b_word];
		plan->a_out[a_word]        = final_value;
		plan->b_pre_out[b_word]    = final_value;
	}
}

bool RecordPrefixScanCombined(VkCommandBuffer cmd, const VulkanDispatch& dispatch,
                              PFN_vkCmdCopyBuffer cmd_copy_buffer, const PrefixScanPipeline& pipeline,
                              VkDescriptorSet set, const PrefixScanCombinedDesc& desc,
                              PrefixScanReject* reject_out) noexcept {
	const PrefixScanPreamblePlan* plan = desc.plan;
	if (cmd == VK_NULL_HANDLE || plan == nullptr || !plan->ok ||
	    (plan->b_pre_copy_bytes != kPrefixScanPreambleInitBytes &&
	     plan->b_pre_copy_bytes != kPrefixScanPreambleMergeCopyBytes)) {
		return SetReject(reject_out, PrefixScanReject::InvalidPreamblePlan);
	}
	if (cmd_copy_buffer == nullptr) return SetReject(reject_out, PrefixScanReject::MissingCopyDispatch);
	if (desc.a_buffer == VK_NULL_HANDLE || desc.b_pre_buffer == VK_NULL_HANDLE ||
	    desc.staging_buffer == VK_NULL_HANDLE) {
		return SetReject(reject_out, PrefixScanReject::NullBuffer);
	}
	if ((desc.a_offset_bytes & 3u) != 0 || (desc.b_pre_offset_bytes & 3u) != 0 ||
	    (desc.staging_a_offset_bytes & 3u) != 0 || (desc.staging_b_pre_offset_bytes & 3u) != 0) {
		return SetReject(reject_out, PrefixScanReject::MisalignedOffset);
	}
	if (desc.a_offset_bytes > UINT64_MAX - kPrefixScanAStructBytes ||
	    desc.b_pre_offset_bytes > UINT64_MAX - plan->b_pre_copy_bytes ||
	    desc.staging_a_offset_bytes > UINT64_MAX - kPrefixScanAStructBytes ||
	    desc.staging_b_pre_offset_bytes > UINT64_MAX - plan->b_pre_copy_bytes) {
		return SetReject(reject_out, PrefixScanReject::OffsetOverflow);
	}
	if (dispatch.cmd_pipeline_barrier == nullptr) {
		return SetReject(reject_out, PrefixScanReject::InvalidArgument);
	}
	const bool run_scan = plan->scan_enabled && plan->count != 0;
	if (run_scan) {
		// Pre-validate the scan exactly as RecordPrefixScan will, so a
		// scan rejection cannot leave a partially applied preamble.
		if (!pipeline.valid() || set == VK_NULL_HANDLE) {
			return SetReject(reject_out, PrefixScanReject::InvalidArgument);
		}
		PrefixScanReject scan_reject = PrefixScanReject::None;
		PrefixScanDesc   probe       = desc.scan;
		probe.count                  = plan->count;
		probe.barrier_before         = false;
		if (probe.input_buffer == VK_NULL_HANDLE || probe.output_buffer == VK_NULL_HANDLE) {
			return SetReject(reject_out, PrefixScanReject::NullBuffer);
		}
		if (probe.subgroup_size != 0 && probe.subgroup_size != kPrefixScanRequiredSubgroupSize) {
			return SetReject(reject_out, PrefixScanReject::InvalidSubgroupSize);
		}
		if ((probe.input_offset_bytes & 3u) != 0 || (probe.output_offset_bytes & 3u) != 0) {
			return SetReject(reject_out, PrefixScanReject::MisalignedOffset);
		}
		const auto validation = ValidatePrefixScanCount(probe.count, probe.count_source,
		                                                probe.input_capacity_elems, probe.output_capacity_elems);
		if (!validation) return SetReject(reject_out, validation.reject);
		(void)scan_reject;
	}

	std::array<VkBuffer, 5> buffers {};
	uint32_t                count_buffers = 0;
	auto add_buffer = [&](VkBuffer buffer) {
		if (buffer == VK_NULL_HANDLE) return;
		for (uint32_t i = 0; i < count_buffers; ++i) {
			if (buffers[i] == buffer) return;
		}
		buffers[count_buffers++] = buffer;
	};
	add_buffer(desc.staging_buffer);
	add_buffer(desc.a_buffer);
	add_buffer(desc.b_pre_buffer);
	if (run_scan) {
		add_buffer(desc.scan.input_buffer);
		add_buffer(desc.scan.output_buffer);
	}
	auto record_barrier = [&](VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage,
	                          VkAccessFlags src_access, VkAccessFlags dst_access) {
		std::array<VkBufferMemoryBarrier, 5> barriers {};
		for (uint32_t i = 0; i < count_buffers; ++i) {
			VkBufferMemoryBarrier& barrier = barriers[i];
			barrier.sType                  = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
			barrier.srcAccessMask          = src_access;
			barrier.dstAccessMask          = dst_access;
			barrier.srcQueueFamilyIndex    = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex    = VK_QUEUE_FAMILY_IGNORED;
			barrier.buffer                 = buffers[i];
			barrier.offset                 = 0;
			barrier.size                   = VK_WHOLE_SIZE;
		}
		dispatch.cmd_pipeline_barrier(cmd, src_stage, dst_stage, 0, 0, nullptr, count_buffers,
		                              barriers.data(), 0, nullptr);
	};

	if (desc.barrier_before) {
		record_barrier(VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
		                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		               VK_PIPELINE_STAGE_TRANSFER_BIT,
		               VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
		                   VK_ACCESS_SHADER_WRITE_BIT,
		               VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
	}
	VkBufferCopy copy_a {};
	copy_a.srcOffset = desc.staging_a_offset_bytes;
	copy_a.dstOffset = desc.a_offset_bytes;
	copy_a.size      = kPrefixScanAStructBytes;
	cmd_copy_buffer(cmd, desc.staging_buffer, desc.a_buffer, 1, &copy_a);
	VkBufferCopy copy_b {};
	copy_b.srcOffset = desc.staging_b_pre_offset_bytes;
	copy_b.dstOffset = desc.b_pre_offset_bytes; // effective row base (s8+16), caller-computed
	copy_b.size      = plan->b_pre_copy_bytes;
	cmd_copy_buffer(cmd, desc.staging_buffer, desc.b_pre_buffer, 1, &copy_b);

	// TRANSFER writes must be visible to the scan (and to later ops).
	record_barrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
	               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
	               VK_ACCESS_TRANSFER_WRITE_BIT,
	               VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
	if (run_scan) {
		PrefixScanDesc scan = desc.scan;
		scan.count          = plan->count;
		scan.barrier_before = false; // transfer->compute barrier above covers it
		if (!RecordPrefixScan(cmd, dispatch, pipeline, set, scan, reject_out)) return false;
	}
	if (reject_out != nullptr) *reject_out = PrefixScanReject::None;
	return true;
}

void PrefixScanHostReference(const uint32_t* input, uint32_t* output, uint32_t count) noexcept {
	if (input == nullptr || output == nullptr) return;
	uint32_t acc = 0;
	for (uint32_t i = 0; i < count; ++i) {
		const uint32_t v = input[i];
		output[i]        = acc;
		acc += v;
	}
}

void PrefixScanHostChunkedModel(const uint32_t* input, uint32_t* output, uint32_t count) noexcept {
	if (input == nullptr || output == nullptr) return;
	uint32_t carry = 0;
	for (uint32_t base = 0; base < count; base += kPrefixScanWorkgroupSize) {
		std::array<uint32_t, kPrefixScanWorkgroupSize> snapshot{};
		for (uint32_t lane = 0; lane < kPrefixScanWorkgroupSize; ++lane) {
			const uint32_t idx = base + lane;
			snapshot[lane]     = idx < count ? input[idx] : 0;
		}
		std::array<uint32_t, kPrefixScanWorkgroupSize> inclusive = snapshot;
		for (uint32_t off = 1; off < kPrefixScanWorkgroupSize; off <<= 1) {
			const std::array<uint32_t, kPrefixScanWorkgroupSize> prev = inclusive;
			for (uint32_t lane = off; lane < kPrefixScanWorkgroupSize; ++lane) {
				inclusive[lane] = prev[lane] + prev[lane - off];
			}
		}
		const uint32_t block_sum = inclusive[kPrefixScanWorkgroupSize - 1];
		for (uint32_t lane = 0; lane < kPrefixScanWorkgroupSize; ++lane) {
			const uint32_t idx = base + lane;
			if (idx < count) output[idx] = (inclusive[lane] - snapshot[lane]) + carry;
		}
		carry += block_sum;
	}
}

} // namespace Libs::Graphics::NativeBackend
