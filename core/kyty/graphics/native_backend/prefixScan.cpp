#include "graphics/native_backend/prefixScan.h"

#include "graphics/native_backend/backend/prefixScanShaders.h"

#include <array>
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
