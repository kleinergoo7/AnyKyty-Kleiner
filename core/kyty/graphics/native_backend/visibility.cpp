#include "graphics/native_backend/visibility.h"

#include "graphics/native_backend/backend/visibilityShaders.h"

#include <array>
#include <cstring>
#include <utility>

namespace Libs::Graphics::NativeBackend {
namespace {

constexpr uint32_t kSpirVMagic = 0x07230203u;

struct RoleRange {
	VkBuffer buffer  = VK_NULL_HANDLE;
	uint64_t begin   = 0;
	uint64_t end     = 0;
	bool     present = false;
};

bool SetReject(VisibilityReject* out, VisibilityReject reject) noexcept {
	if (out != nullptr) *out = reject;
	return false;
}

VisibilityPipelineResult FailPipe(BackendError error, std::string message, VkResult vk = VK_SUCCESS) {
	VisibilityPipelineResult result;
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

bool AnyLiveNaN(const VisibilityHostInput& in) noexcept {
	for (uint32_t i = 0; i < in.candidate_count; ++i) {
		if (in.live_words[i] == 0) continue;
		for (uint32_t c = 0; c < kVisibilityRecordWords; ++c) {
			if (VisibilityIsNaNBits(in.candidates[static_cast<size_t>(i) * kVisibilityRecordWords + c])) {
				return true;
			}
		}
	}
	return false;
}

bool HostInputProven(const VisibilityHostInput& in) noexcept {
	if (in.header_count == nullptr || in.merged_out == nullptr) return false;
	if (in.candidate_count > in.output_capacity_records) return false;
	if (in.candidate_count != 0 &&
	    (in.candidates == nullptr || in.live_words == nullptr || in.out_records == nullptr)) {
		return false;
	}
	if (in.candidates == nullptr || in.live_words == nullptr) {
		if (in.candidate_count != 0) return false;
	}
	return !AnyLiveNaN(in);
}

void MergedIdentity(uint32_t merged[kVisibilityRecordWords]) noexcept {
	merged[0] = kVisibilityPosInfBits;
	merged[1] = kVisibilityPosInfBits;
	merged[2] = kVisibilityPosInfBits;
	merged[3] = kVisibilityNegInfBits;
	merged[4] = kVisibilityNegInfBits;
	merged[5] = kVisibilityNegInfBits;
}

void FoldRecord(uint32_t merged[kVisibilityRecordWords], const uint32_t* rec) noexcept {
	for (uint32_t c = 0; c < 3; ++c) merged[c] = VisibilityMinBits(merged[c], rec[c]);
	for (uint32_t c = 3; c < kVisibilityRecordWords; ++c) merged[c] = VisibilityMaxBits(merged[c], rec[c]);
}

} // namespace

VisibilityCountValidation ValidateVisibilityCount(uint32_t count, VisibilityCountSource source,
                                                  uint32_t candidate_capacity_records, uint32_t mask_capacity_words,
                                                  uint32_t output_capacity_records) noexcept {
	switch (source) {
		case VisibilityCountSource::BufferWordHostVerified:
		case VisibilityCountSource::DescriptorNumRecordsProvenEqual:
		case VisibilityCountSource::HostKnown:
			break;
		case VisibilityCountSource::Unknown:
		case VisibilityCountSource::BufferWordUnverified:
		default:
			return {false, VisibilityReject::UnprovenCountSource};
	}
	if (count > candidate_capacity_records) return {false, VisibilityReject::CountExceedsCandidateCapacity};
	if (count > mask_capacity_words) return {false, VisibilityReject::CountExceedsMaskCapacity};
	if (count > output_capacity_records) return {false, VisibilityReject::CountExceedsOutputCapacity};
	return {true, VisibilityReject::None};
}

VisibilityDescEvidence ExplainVisibilityDesc(const VisibilityDesc& desc, const uint32_t* live_words,
                                             const uint32_t* candidates) noexcept {
	VisibilityDescEvidence evidence;
	evidence.count                      = desc.count;
	evidence.count_source               = desc.count_source;
	evidence.candidate_capacity_records = desc.candidate_capacity_records;
	evidence.live_mask_capacity_words   = desc.live_mask_capacity_words;
	evidence.output_capacity_records    = desc.output_capacity_records;
	evidence.header_capacity_words      = desc.header_capacity_words;
	evidence.live_source                = desc.live_source;
	evidence.subgroup_size_declared     = desc.subgroup_size;
	evidence.subgroup_size_used =
	    desc.subgroup_size != 0 ? desc.subgroup_size : kVisibilityRequiredSubgroupSize;
	evidence.subgroup_size_required = kVisibilityRequiredSubgroupSize;
	evidence.chunk_count            = VisibilityChunkCount(desc.count);
	evidence.subgroup_proven =
	    desc.subgroup_size == 0 || desc.subgroup_size == kVisibilityRequiredSubgroupSize;
	evidence.live_nan_screened_proven = desc.live_nan_screened_proven;
	evidence.live_source_proven       = desc.live_source == VisibilityLiveSource::GuestLivePredicateProvenEqual ||
	                                      desc.live_source == VisibilityLiveSource::HostKnown;
	evidence.count_source_proven      = desc.count_source == VisibilityCountSource::BufferWordHostVerified ||
	                                      desc.count_source == VisibilityCountSource::DescriptorNumRecordsProvenEqual ||
	                                      desc.count_source == VisibilityCountSource::HostKnown;
	evidence.count_within_candidate_capacity = desc.count <= desc.candidate_capacity_records;
	evidence.count_within_mask_capacity      = desc.count <= desc.live_mask_capacity_words;
	evidence.count_within_output_capacity    = desc.count <= desc.output_capacity_records;
	evidence.count_proven = evidence.count_source_proven && evidence.count_within_candidate_capacity &&
	                        evidence.count_within_mask_capacity && evidence.count_within_output_capacity;

	// Supplementary host screens (never affect reject; see header).
	evidence.live_mask_popcount_valid = live_words != nullptr || desc.count == 0;
	if (live_words != nullptr) {
		for (uint32_t i = 0; i < desc.count; ++i) {
			if (live_words[i] != 0) ++evidence.live_mask_popcount;
		}
	}
	evidence.live_nan_screen_valid =
	    desc.count == 0 || (live_words != nullptr && candidates != nullptr);
	if (evidence.live_nan_screen_valid && desc.count != 0) {
		for (uint32_t i = 0; i < desc.count; ++i) {
			if (live_words[i] == 0) continue;
			bool record_nan = false;
			for (uint32_t c = 0; c < kVisibilityRecordWords; ++c) {
				if (!VisibilityIsNaNBits(candidates[static_cast<size_t>(i) * kVisibilityRecordWords + c])) {
					continue;
				}
				++evidence.live_nan_component_count;
				record_nan = true;
				if (evidence.first_live_nan_candidate < 0) {
					evidence.first_live_nan_candidate = static_cast<int64_t>(i);
					evidence.first_live_nan_component = c;
				}
			}
			if (record_nan) ++evidence.live_nan_record_count;
		}
		evidence.any_live_nan = evidence.live_nan_record_count != 0;
	}

	const auto fail = [&evidence](VisibilityReject reject) noexcept {
		evidence.reject  = reject;
		evidence.proven  = false;
		return evidence;
	};

	if (!evidence.subgroup_proven) {
		return fail(VisibilityReject::InvalidSubgroupSize);
	}
	if (!desc.live_nan_screened_proven) return fail(VisibilityReject::LiveNaNUnscreened);
	if (!evidence.live_source_proven) {
		return fail(VisibilityReject::UnprovenLiveSource);
	}

	uint32_t cand_words_off = 0, mask_words_off = 0, out_words_off = 0, count_words_off = 0, merged_words_off = 0;
	if (!OffsetToWords(desc.candidate_offset_bytes, cand_words_off) ||
	    !OffsetToWords(desc.live_mask_offset_bytes, mask_words_off) ||
	    !OffsetToWords(desc.output_offset_bytes, out_words_off) ||
	    !OffsetToWords(desc.count_offset_bytes, count_words_off) ||
	    !OffsetToWords(desc.merged_offset_bytes, merged_words_off)) {
		return fail(VisibilityReject::MisalignedOffset);
	}
	evidence.offsets_word_aligned = true;
	if ((desc.candidate_offset_bytes % kVisibilityRecordBytes) != 0 ||
	    (desc.output_offset_bytes % kVisibilityRecordBytes) != 0) {
		return fail(VisibilityReject::RecordMisalignedOffset);
	}
	evidence.offsets_record_aligned = true;

	if (desc.candidate_buffer == VK_NULL_HANDLE || desc.live_mask_buffer == VK_NULL_HANDLE ||
	    desc.output_buffer == VK_NULL_HANDLE || desc.header_buffer == VK_NULL_HANDLE) {
		return fail(VisibilityReject::NullBuffer);
	}
	evidence.buffers_present = true;

	const VisibilityCountValidation validation =
	    ValidateVisibilityCount(desc.count, desc.count_source, desc.candidate_capacity_records,
	                            desc.live_mask_capacity_words, desc.output_capacity_records);
	evidence.count_proven = validation.proven;
	if (!validation) return fail(validation.reject);

	const uint64_t cand_records_bytes = static_cast<uint64_t>(desc.count) * kVisibilityRecordBytes;
	if (cand_records_bytes > 0xffffffffull * sizeof(uint32_t) ||
	    static_cast<uint64_t>(cand_words_off) + cand_records_bytes / sizeof(uint32_t) > 0xffffffffull ||
	    static_cast<uint64_t>(out_words_off) + cand_records_bytes / sizeof(uint32_t) > 0xffffffffull ||
	    static_cast<uint64_t>(mask_words_off) + desc.count > 0xffffffffull) {
		return fail(VisibilityReject::OffsetOverflow);
	}
	evidence.offset_no_overflow = true;
	if (static_cast<uint64_t>(count_words_off) + 1 > desc.header_capacity_words) {
		return fail(VisibilityReject::HeaderCountOutOfRange);
	}
	evidence.header_count_in_range = true;
	if (static_cast<uint64_t>(merged_words_off) + kVisibilityRecordWords > desc.header_capacity_words) {
		return fail(VisibilityReject::HeaderMergedOutOfRange);
	}
	evidence.header_merged_in_range = true;

	std::array<RoleRange, 5> ranges{};
	uint32_t range_count = 0;
	auto push_range = [&](VkBuffer buffer, uint32_t words_off, uint64_t length_words) {
		RoleRange& r   = ranges[range_count++];
		r.buffer       = buffer;
		r.begin        = words_off;
		r.end            = static_cast<uint64_t>(words_off) + length_words;
		r.present      = true;
	};
	push_range(desc.candidate_buffer, cand_words_off, cand_records_bytes / sizeof(uint32_t));
	push_range(desc.live_mask_buffer, mask_words_off, desc.count);
	push_range(desc.output_buffer, out_words_off, cand_records_bytes / sizeof(uint32_t));
	push_range(desc.header_buffer, count_words_off, 1);
	push_range(desc.header_buffer, merged_words_off, kVisibilityRecordWords);
	for (uint32_t i = 0; i < range_count; ++i) {
		if (!ranges[i].present || ranges[i].begin == ranges[i].end) continue;
		for (uint32_t j = i + 1; j < range_count; ++j) {
			if (!ranges[j].present || ranges[j].begin == ranges[j].end) continue;
			if (ranges[i].buffer != ranges[j].buffer) continue;
			if (ranges[i].begin < ranges[j].end && ranges[j].begin < ranges[i].end) {
				return fail(VisibilityReject::PartialOverlap);
			}
		}
	}
	evidence.ranges_disjoint = true;
	evidence.reject          = VisibilityReject::None;
	evidence.proven          = true;
	return evidence;
}

VisibilityReject ValidateVisibilityDesc(const VisibilityDesc& desc) noexcept {
	return ExplainVisibilityDesc(desc).reject;
}

VisibilityDescEvidence ValidateVisibilityDescEx(const VisibilityDesc& desc, const uint32_t* live_words,
                                                const uint32_t* candidates) noexcept {
	return ExplainVisibilityDesc(desc, live_words, candidates);
}

VisibilityPipelineResult CreateVisibilityPipeline(VkDevice device, const VulkanDispatch& dispatch,
                                                  uint32_t subgroup_size, VkPipelineCache pipeline_cache) {
	if (device == VK_NULL_HANDLE) {
		return FailPipe(BackendError::InvalidArgument, "CreateVisibilityPipeline: null VkDevice");
	}
	if (subgroup_size != kVisibilityRequiredSubgroupSize) {
		return FailPipe(BackendError::InvalidArgument,
		                "CreateVisibilityPipeline: subgroup size must be 64 (Polaris/GFX8 wave64)");
	}
	const std::span<const uint32_t> spirv(kVisibilitySpirV, kVisibilitySpirVCount);
	if (spirv.size() < 5 || spirv[0] != kSpirVMagic) {
		return FailPipe(BackendError::InvalidSpirV, "CreateVisibilityPipeline: embedded SPIR-V has bad header");
	}
	if (!CreateDispatchComplete(dispatch)) {
		return FailPipe(BackendError::MissingDispatch, "CreateVisibilityPipeline: incomplete Vulkan create dispatch");
	}

	VisibilityPipeline created;
	created.subgroup_size = subgroup_size;

	std::array<VkDescriptorSetLayoutBinding, 4> bindings{};
	for (uint32_t i = 0; i < 4; ++i) {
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
		return FailPipe(BackendError::VulkanFailure, "CreateVisibilityPipeline: vkCreateDescriptorSetLayout failed",
		                result);
	}

	VkPushConstantRange push_range{};
	push_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	push_range.offset     = 0;
	push_range.size       = kVisibilityPushConstantSize;
	VkPipelineLayoutCreateInfo layout_info{};
	layout_info.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layout_info.setLayoutCount         = 1;
	layout_info.pSetLayouts            = &created.set_layout;
	layout_info.pushConstantRangeCount = 1;
	layout_info.pPushConstantRanges    = &push_range;
	result = dispatch.create_pipeline_layout(device, &layout_info, nullptr, &created.layout);
	if (result != VK_SUCCESS) {
		DestroyVisibilityPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreateVisibilityPipeline: vkCreatePipelineLayout failed", result);
	}

	VkShaderModule module = VK_NULL_HANDLE;
	VkShaderModuleCreateInfo module_info{};
	module_info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	module_info.codeSize = spirv.size() * sizeof(uint32_t);
	module_info.pCode    = spirv.data();
	result               = dispatch.create_shader_module(device, &module_info, nullptr, &module);
	if (result != VK_SUCCESS) {
		if (module != VK_NULL_HANDLE) dispatch.destroy_shader_module(device, module, nullptr);
		DestroyVisibilityPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreateVisibilityPipeline: vkCreateShaderModule failed", result);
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
		DestroyVisibilityPipeline(device, dispatch, created);
		return FailPipe(BackendError::VulkanFailure, "CreateVisibilityPipeline: vkCreateComputePipelines failed", result);
	}

	VisibilityPipelineResult out;
	out.ok    = true;
	out.value = created;
	return out;
}

void DestroyVisibilityPipeline(VkDevice device, const VulkanDispatch& dispatch,
                               VisibilityPipeline& pipeline) noexcept {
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

bool RecordVisibilityCompact(VkCommandBuffer cmd, const VulkanDispatch& dispatch,
                             const VisibilityPipeline& pipeline, VkDescriptorSet set, const VisibilityDesc& desc,
                             VisibilityReject* reject_out) noexcept {
	if (cmd == VK_NULL_HANDLE || set == VK_NULL_HANDLE || !pipeline.valid()) {
		return SetReject(reject_out, VisibilityReject::InvalidArgument);
	}
	const VisibilityReject validation = ValidateVisibilityDesc(desc);
	if (validation != VisibilityReject::None) return SetReject(reject_out, validation);

	if (dispatch.cmd_bind_pipeline == nullptr || dispatch.cmd_bind_descriptor_sets == nullptr ||
	    dispatch.cmd_push_constants == nullptr || dispatch.cmd_dispatch == nullptr ||
	    (desc.barrier_before && dispatch.cmd_pipeline_barrier == nullptr)) {
		return SetReject(reject_out, VisibilityReject::InvalidArgument);
	}

	uint32_t cand_words_off = 0, mask_words_off = 0, out_words_off = 0, count_words_off = 0, merged_words_off = 0;
	OffsetToWords(desc.candidate_offset_bytes, cand_words_off);
	OffsetToWords(desc.live_mask_offset_bytes, mask_words_off);
	OffsetToWords(desc.output_offset_bytes, out_words_off);
	OffsetToWords(desc.count_offset_bytes, count_words_off);
	OffsetToWords(desc.merged_offset_bytes, merged_words_off);

	if (desc.barrier_before) {
		std::array<VkBufferMemoryBarrier, 4> barriers{};
		uint32_t barrier_count = 0;
		auto add_barrier = [&](VkBuffer buffer) {
			for (uint32_t i = 0; i < barrier_count; ++i) {
				if (barriers[i].buffer == buffer) return;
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
		add_barrier(desc.candidate_buffer);
		add_barrier(desc.live_mask_buffer);
		add_barrier(desc.output_buffer);
		add_barrier(desc.header_buffer);
		dispatch.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, barrier_count, barriers.data(),
		                              0, nullptr);
	}

	dispatch.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
	dispatch.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.layout, 0, 1, &set, 0, nullptr);
	const VisibilityPushConstants push{desc.count, cand_words_off, mask_words_off, out_words_off, count_words_off,
	                                   merged_words_off, 0, 0};
	dispatch.cmd_push_constants(cmd, pipeline.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
	                            static_cast<uint32_t>(sizeof(push)), &push);
	dispatch.cmd_dispatch(cmd, 1, 1, 1);
	if (reject_out != nullptr) *reject_out = VisibilityReject::None;
	return true;
}

const char* VisibilityRejectName(VisibilityReject reject) noexcept {
	switch (reject) {
		case VisibilityReject::None: return "none";
		case VisibilityReject::UnprovenCountSource: return "unproven-count-source";
		case VisibilityReject::UnprovenLiveSource: return "unproven-live-source";
		case VisibilityReject::LiveNaNUnscreened: return "live-nan-unscreened";
		case VisibilityReject::CountExceedsCandidateCapacity: return "count-exceeds-candidate-capacity";
		case VisibilityReject::CountExceedsMaskCapacity: return "count-exceeds-mask-capacity";
		case VisibilityReject::CountExceedsOutputCapacity: return "count-exceeds-output-capacity";
		case VisibilityReject::HeaderCountOutOfRange: return "header-count-out-of-range";
		case VisibilityReject::HeaderMergedOutOfRange: return "header-merged-out-of-range";
		case VisibilityReject::MisalignedOffset: return "misaligned-offset";
		case VisibilityReject::RecordMisalignedOffset: return "record-misaligned-offset";
		case VisibilityReject::PartialOverlap: return "partial-overlap";
		case VisibilityReject::OffsetOverflow: return "offset-overflow";
		case VisibilityReject::NullBuffer: return "null-buffer";
		case VisibilityReject::InvalidSubgroupSize: return "invalid-subgroup-size";
		case VisibilityReject::InvalidArgument: return "invalid-argument";
	}
	return "unknown";
}

const char* VisibilityCountSourceName(VisibilityCountSource source) noexcept {
	switch (source) {
		case VisibilityCountSource::Unknown: return "unknown";
		case VisibilityCountSource::BufferWordUnverified: return "buffer-word-unverified";
		case VisibilityCountSource::BufferWordHostVerified: return "buffer-word-host-verified";
		case VisibilityCountSource::DescriptorNumRecordsProvenEqual: return "descriptor-num-records-proven-equal";
		case VisibilityCountSource::HostKnown: return "host-known";
	}
	return "unknown";
}

const char* VisibilityLiveSourceName(VisibilityLiveSource source) noexcept {
	switch (source) {
		case VisibilityLiveSource::Unknown: return "unknown";
		case VisibilityLiveSource::DerivedUnproven: return "derived-unproven";
		case VisibilityLiveSource::GuestLivePredicateProvenEqual: return "guest-live-predicate-proven-equal";
		case VisibilityLiveSource::HostKnown: return "host-known";
	}
	return "unknown";
}

bool VisibilityGuestReference(const VisibilityHostInput& in) noexcept {
	if (!HostInputProven(in)) return false;
	uint32_t merged[kVisibilityRecordWords];
	MergedIdentity(merged);
	uint32_t cursor = 0;
	for (uint32_t i = 0; i < in.candidate_count; ++i) {
		if (in.live_words[i] == 0) continue;
		const uint32_t* rec = in.candidates + static_cast<size_t>(i) * kVisibilityRecordWords;
		std::memcpy(in.out_records + static_cast<size_t>(cursor) * kVisibilityRecordWords, rec,
		            kVisibilityRecordWords * sizeof(uint32_t));
		++cursor;
		FoldRecord(merged, rec);
	}
	*in.header_count = cursor;
	std::memcpy(in.merged_out, merged, sizeof(merged));
	return true;
}

bool VisibilityNativeHostModel(const VisibilityHostInput& in) noexcept {
	if (!HostInputProven(in)) return false;
	uint32_t acc[kVisibilityRecordWords];
	MergedIdentity(acc);
	uint32_t total = 0;
	std::array<uint32_t, kVisibilityWorkgroupSize> prefix{};
	for (uint32_t base = 0; base < in.candidate_count; base += kVisibilityWorkgroupSize) {
		std::array<bool, kVisibilityWorkgroupSize> live{};
		uint32_t chunk_count = 0;
		for (uint32_t lane = 0; lane < kVisibilityWorkgroupSize; ++lane) {
			const uint32_t idx = base + lane;
			live[lane]         = idx < in.candidate_count && in.live_words[idx] != 0;
			if (live[lane]) ++chunk_count;
		}
		uint32_t running = 0;
		for (uint32_t lane = 0; lane < kVisibilityWorkgroupSize; ++lane) {
			prefix[lane] = running;
			if (live[lane]) ++running;
		}
		for (uint32_t lane = 0; lane < kVisibilityWorkgroupSize; ++lane) {
			if (!live[lane]) continue;
			const size_t src = static_cast<size_t>(base + lane) * kVisibilityRecordWords;
			const size_t dst = static_cast<size_t>(total + prefix[lane]) * kVisibilityRecordWords;
			std::memcpy(in.out_records + dst, in.candidates + src, kVisibilityRecordWords * sizeof(uint32_t));
		}
		uint32_t chunk[kVisibilityWorkgroupSize][kVisibilityRecordWords];
		for (uint32_t lane = 0; lane < kVisibilityWorkgroupSize; ++lane) {
			for (uint32_t c = 0; c < kVisibilityRecordWords; ++c) {
				uint32_t identity = c < 3 ? kVisibilityPosInfBits : kVisibilityNegInfBits;
				chunk[lane][c]    = live[lane] ? in.candidates[static_cast<size_t>(base + lane) * kVisibilityRecordWords + c]
				                              : identity;
			}
		}
		for (uint32_t off = 1; off < kVisibilityWorkgroupSize; off <<= 1) {
			for (uint32_t lane = 0; lane < kVisibilityWorkgroupSize; ++lane) {
				for (uint32_t c = 0; c < kVisibilityRecordWords; ++c) {
					const uint32_t other = chunk[lane ^ off][c];
					chunk[lane][c]       = c < 3 ? VisibilityMinBits(chunk[lane][c], other)
					                             : VisibilityMaxBits(chunk[lane][c], other);
				}
			}
		}
		for (uint32_t c = 0; c < kVisibilityRecordWords; ++c) {
			acc[c] = c < 3 ? VisibilityMinBits(acc[c], chunk[0][c]) : VisibilityMaxBits(acc[c], chunk[0][c]);
		}
		total += chunk_count;
	}
	*in.header_count = total;
	std::memcpy(in.merged_out, acc, sizeof(acc));
	return true;
}

VisibilitySlotProbe ProbeVisibilitySlotLayout(const uint32_t* words, uint32_t word_count,
                                              const VisibilitySlotLayout& layout) noexcept {
	VisibilitySlotProbe probe;
	const uint64_t record_end =
	    static_cast<uint64_t>(layout.record_word_offset) + kVisibilityRecordWords;
	if (layout.stride_words == 0 || record_end > layout.stride_words ||
	    layout.sentinel_word_offset >= layout.stride_words ||
	    (layout.sentinel_word_offset >= layout.record_word_offset && layout.sentinel_word_offset < record_end)) {
		probe.classification = VisibilitySlotLayoutClass::InvalidLayout;
		return probe;
	}
	if (words == nullptr && word_count != 0) {
		probe.classification = VisibilitySlotLayoutClass::InvalidInput;
		return probe;
	}
	probe.trailing_words = word_count % layout.stride_words;
	if (word_count < layout.stride_words) {
		probe.classification = VisibilitySlotLayoutClass::NoCompleteSlot;
		return probe;
	}

	for (uint32_t slot = 0;; ++slot) {
		const uint64_t base64 = static_cast<uint64_t>(slot) * layout.stride_words;
		if (base64 + layout.stride_words > word_count) break;
		const size_t        base     = static_cast<size_t>(base64);
		const uint32_t      word0    = words[base + layout.sentinel_word_offset];
		const uint32_t*     rec      = words + base + layout.record_word_offset;
		const bool          sentinel = word0 == kVisibilitySlotSentinel30 || word0 == kVisibilitySlotSentinelMinusOne;
		const bool          inf_identity =
		    rec[0] == kVisibilityPosInfBits && rec[1] == kVisibilityPosInfBits &&
		    rec[2] == kVisibilityPosInfBits && rec[3] == kVisibilityNegInfBits &&
		    rec[4] == kVisibilityNegInfBits && rec[5] == kVisibilityNegInfBits;
		if (slot == 0) {
			probe.first_slot_present       = true;
			probe.first_slot_sentinel_word = word0;
			probe.first_slot_is_sentinel   = sentinel;
			probe.first_slot_is_live       = !sentinel;
		}
		++probe.slots_scanned;
		if (sentinel && inf_identity) {
			probe.any_live_nan   = probe.live_nan_record_count != 0;
			probe.classification = VisibilitySlotLayoutClass::Terminated;
			probe.terminated     = true;
			probe.terminator_slot = static_cast<int64_t>(slot);
			return probe;
		}
		++probe.candidate_count;
		if (sentinel) {
			++probe.sentinel_popcount;
			continue;
		}
		++probe.live_popcount;
		bool record_nan = false;
		for (uint32_t c = 0; c < kVisibilityRecordWords; ++c) {
			if (!VisibilityIsNaNBits(rec[c])) continue;
			++probe.live_nan_component_count;
			record_nan = true;
			if (probe.first_live_nan_slot < 0) {
				probe.first_live_nan_slot      = static_cast<int64_t>(slot);
				probe.first_live_nan_component = c;
			}
		}
		if (record_nan) ++probe.live_nan_record_count;
	}
	probe.any_live_nan   = probe.live_nan_record_count != 0;
	probe.classification = VisibilitySlotLayoutClass::NoTerminator;
	return probe;
}

const char* VisibilitySlotLayoutClassName(VisibilitySlotLayoutClass classification) noexcept {
	switch (classification) {
		case VisibilitySlotLayoutClass::InvalidInput: return "invalid-input";
		case VisibilitySlotLayoutClass::InvalidLayout: return "invalid-layout";
		case VisibilitySlotLayoutClass::NoCompleteSlot: return "no-complete-slot";
		case VisibilitySlotLayoutClass::NoTerminator: return "no-terminator";
		case VisibilitySlotLayoutClass::Terminated: return "terminated";
	}
	return "unknown";
}

} // namespace Libs::Graphics::NativeBackend
