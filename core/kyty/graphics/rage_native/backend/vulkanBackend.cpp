#include "graphics/rage_native/backend/vulkanBackend.h"

#include <string>
#include <utility>

namespace Libs::Graphics::RageNative {
namespace {

BackendStatus NotImpl(const char* op) {
	return BackendStatus::Failure(BackendError::NotImplemented, std::string(op) + ": not implemented in composite PoC skeleton");
}

template <typename T>
T Proc(PFN_vkGetDeviceProcAddr get_proc, VkDevice device, const char* name) noexcept {
	return reinterpret_cast<T>(get_proc(device, name));
}

std::span<const uint32_t> DefaultVertexSpirV() noexcept {
	return std::span<const uint32_t>(kCompositeVertexSpirV, kCompositeVertexSpirVCount);
}

std::span<const uint32_t> DefaultFragmentSpirV() noexcept {
	return std::span<const uint32_t>(kCompositeFragmentSpirV, kCompositeFragmentSpirVCount);
}

CompositePipelineResult FailPipe(BackendError error, std::string message, VkResult vk = VK_SUCCESS) {
	CompositePipelineResult result;
	result.ok        = false;
	result.error     = error;
	result.vk_result = vk;
	result.message   = std::move(message);
	return result;
}

} // namespace

VulkanDispatch LoadVulkanDispatch(PFN_vkGetDeviceProcAddr get_proc, VkDevice device) noexcept {
	VulkanDispatch dispatch;
	if (get_proc == nullptr) return dispatch;
	dispatch.create_shader_module          = Proc<PFN_vkCreateShaderModule>(get_proc, device, "vkCreateShaderModule");
	dispatch.destroy_shader_module         = Proc<PFN_vkDestroyShaderModule>(get_proc, device, "vkDestroyShaderModule");
	dispatch.create_descriptor_set_layout  = Proc<PFN_vkCreateDescriptorSetLayout>(get_proc, device, "vkCreateDescriptorSetLayout");
	dispatch.destroy_descriptor_set_layout = Proc<PFN_vkDestroyDescriptorSetLayout>(get_proc, device, "vkDestroyDescriptorSetLayout");
	dispatch.create_pipeline_layout        = Proc<PFN_vkCreatePipelineLayout>(get_proc, device, "vkCreatePipelineLayout");
	dispatch.destroy_pipeline_layout       = Proc<PFN_vkDestroyPipelineLayout>(get_proc, device, "vkDestroyPipelineLayout");
	dispatch.create_graphics_pipelines     = Proc<PFN_vkCreateGraphicsPipelines>(get_proc, device, "vkCreateGraphicsPipelines");
	dispatch.destroy_pipeline              = Proc<PFN_vkDestroyPipeline>(get_proc, device, "vkDestroyPipeline");
	dispatch.cmd_bind_pipeline             = Proc<PFN_vkCmdBindPipeline>(get_proc, device, "vkCmdBindPipeline");
	dispatch.cmd_bind_descriptor_sets      = Proc<PFN_vkCmdBindDescriptorSets>(get_proc, device, "vkCmdBindDescriptorSets");
	dispatch.cmd_set_viewport              = Proc<PFN_vkCmdSetViewport>(get_proc, device, "vkCmdSetViewport");
	dispatch.cmd_set_scissor               = Proc<PFN_vkCmdSetScissor>(get_proc, device, "vkCmdSetScissor");
	dispatch.cmd_draw                      = Proc<PFN_vkCmdDraw>(get_proc, device, "vkCmdDraw");
	dispatch.cmd_push_constants            = Proc<PFN_vkCmdPushConstants>(get_proc, device, "vkCmdPushConstants");
	dispatch.cmd_pipeline_barrier          = Proc<PFN_vkCmdPipelineBarrier>(get_proc, device, "vkCmdPipelineBarrier");
	dispatch.cmd_begin_rendering           = Proc<PFN_vkCmdBeginRendering>(get_proc, device, "vkCmdBeginRendering");
	dispatch.cmd_end_rendering             = Proc<PFN_vkCmdEndRendering>(get_proc, device, "vkCmdEndRendering");
	return dispatch;
}

VulkanBackend::VulkanBackend(VkDevice device, VulkanDispatch dispatch, ResourceBroker& broker) noexcept
    : device_(device), dispatch_(dispatch), broker_(broker) {}

VulkanBackend::~VulkanBackend() {
	std::vector<CompositePipeline> owned = std::move(owned_pipelines_);
	owned_pipelines_.clear();
	for (CompositePipeline& pipeline : owned) DestroyCompositePipeline(pipeline);
}

BackendStatus VulkanBackend::RequireDispatch() const noexcept {
	if (device_ == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "VulkanBackend: null VkDevice");
	}
	if (!dispatch_.complete()) {
		return BackendStatus::Failure(BackendError::MissingDispatch, "VulkanBackend: incomplete Vulkan dispatch");
	}
	return BackendStatus::Success();
}

void VulkanBackend::ReleasePassTokensLocked() noexcept {
	for (auto it = tokens_.rbegin(); it != tokens_.rend(); ++it) (void)broker_.Release(*it);
	tokens_.clear();
}

BackendStatus VulkanBackend::BeginPass(const PassDesc& desc) {
	if (in_pass_) return BackendStatus::Failure(BackendError::AlreadyInPass, "BeginPass: pass already active");
	if (!desc.id.valid()) return BackendStatus::Failure(BackendError::InvalidArgument, "BeginPass: invalid PassId");
	bool has_write = false;
	for (const UsageDeclaration& usage : desc.usages) {
		if (!usage.handle.valid() || usage.access == AccessMode::None) {
			return BackendStatus::Failure(BackendError::InvalidArgument, "BeginPass: invalid usage declaration");
		}
		if (HasWrite(usage.access)) has_write = true;
	}
	if (has_write && (desc.write_owner == BackendOwner::Unowned || desc.write_owner == BackendOwner::SharedRead)) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "BeginPass: write_owner must be Native or Fallback");
	}
	if (!desc.usages.empty()) {
		const StatusResult declared = broker_.DeclareUsage(desc.id, desc.usages);
		if (!declared) {
			return BackendStatus::Failure(BackendError::BrokerFailure,
			                               "BeginPass: DeclareUsage failed: " + declared.message, VK_SUCCESS);
		}
	}
	for (const UsageDeclaration& usage : desc.usages) {
		const BackendOwner owner = HasWrite(usage.access) ? desc.write_owner : BackendOwner::SharedRead;
		const auto         acquired = broker_.Acquire(desc.id, usage.handle, owner);
		if (!acquired) {
			ReleasePassTokensLocked();
			(void)broker_.ClearPassUsage(desc.id);
			return BackendStatus::Failure(BackendError::BrokerFailure,
			                               "BeginPass: Acquire failed: " + acquired.message);
		}
		tokens_.push_back(acquired.value);
	}
	pass_id_ = desc.id;
	in_pass_ = true;
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::EndPass() {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "EndPass: no active pass");
	bool        all_released = true;
	for (auto it = tokens_.rbegin(); it != tokens_.rend(); ++it) {
		if (!broker_.Release(*it)) all_released = false;
	}
	tokens_.clear();
	(void)broker_.ClearPassUsage(pass_id_);
	last_sync_point_ = broker_.SignalTimeline();
	in_pass_         = false;
	pass_id_         = {};
	if (!all_released) {
		return BackendStatus::Failure(BackendError::BrokerFailure, "EndPass: a token release failed (already invalidated?)");
	}
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::BindPipeline(VkCommandBuffer cmd, const CompositePipeline& pipeline) {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "BindPipeline: no active pass");
	if (cmd == VK_NULL_HANDLE) return BackendStatus::Failure(BackendError::InvalidArgument, "BindPipeline: null command buffer");
	if (!pipeline.valid()) return BackendStatus::Failure(BackendError::PipelineInvalid, "BindPipeline: invalid pipeline");
	const BackendStatus dispatch_status = RequireDispatch();
	if (!dispatch_status) return dispatch_status;
	dispatch_.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.pipeline);
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::BindResources(VkCommandBuffer cmd, const CompositePipeline& pipeline,
                                           VkDescriptorSet set) {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "BindResources: no active pass");
	if (cmd == VK_NULL_HANDLE) return BackendStatus::Failure(BackendError::InvalidArgument, "BindResources: null command buffer");
	if (!pipeline.valid()) return BackendStatus::Failure(BackendError::PipelineInvalid, "BindResources: invalid pipeline");
	if (set == VK_NULL_HANDLE) return BackendStatus::Failure(BackendError::InvalidArgument, "BindResources: null descriptor set");
	const BackendStatus dispatch_status = RequireDispatch();
	if (!dispatch_status) return dispatch_status;
	dispatch_.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.layout, 0, 1, &set, 0, nullptr);
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::PushConstants(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stage,
                                           uint32_t offset, std::span<const uint8_t> data) {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "PushConstants: no active pass");
	if (cmd == VK_NULL_HANDLE || layout == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "PushConstants: null command buffer or layout");
	}
	if (data.empty() || (data.size() % 4) != 0) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "PushConstants: data size must be a nonzero multiple of 4");
	}
	const BackendStatus dispatch_status = RequireDispatch();
	if (!dispatch_status) return dispatch_status;
	dispatch_.cmd_push_constants(cmd, layout, stage, offset, static_cast<uint32_t>(data.size()), data.data());
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::Draw(VkCommandBuffer cmd, const DrawDesc& draw) {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "Draw: no active pass");
	if (cmd == VK_NULL_HANDLE) return BackendStatus::Failure(BackendError::InvalidArgument, "Draw: null command buffer");
	if (draw.vertex_count == 0 || draw.instance_count == 0) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "Draw: vertex/instance count must be nonzero");
	}
	const BackendStatus dispatch_status = RequireDispatch();
	if (!dispatch_status) return dispatch_status;
	dispatch_.cmd_draw(cmd, draw.vertex_count, draw.instance_count, draw.first_vertex, draw.first_instance);
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::DrawIndirect(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t) {
	return NotImpl("DrawIndirect");
}

BackendStatus VulkanBackend::Dispatch(VkCommandBuffer, uint32_t, uint32_t, uint32_t) {
	return NotImpl("Dispatch");
}

BackendStatus VulkanBackend::DispatchIndirect(VkCommandBuffer, VkBuffer, VkDeviceSize) {
	return NotImpl("DispatchIndirect");
}

BackendStatus VulkanBackend::Barrier(VkCommandBuffer cmd, const ImageBarrierDesc& barrier) {
	if (cmd == VK_NULL_HANDLE) return BackendStatus::Failure(BackendError::InvalidArgument, "Barrier: null command buffer");
	if (barrier.image == VK_NULL_HANDLE) return BackendStatus::Failure(BackendError::InvalidArgument, "Barrier: null image");
	const BackendStatus dispatch_status = RequireDispatch();
	if (!dispatch_status) return dispatch_status;
	VkImageMemoryBarrier image_barrier{};
	image_barrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	image_barrier.srcAccessMask       = barrier.src_access;
	image_barrier.dstAccessMask       = barrier.dst_access;
	image_barrier.oldLayout           = barrier.old_layout;
	image_barrier.newLayout           = barrier.new_layout;
	image_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	image_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	image_barrier.image               = barrier.image;
	image_barrier.subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	dispatch_.cmd_pipeline_barrier(cmd, barrier.src_stage, barrier.dst_stage, 0, 0, nullptr, 0, nullptr, 1,
	                               &image_barrier);
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::Resolve(VkCommandBuffer, VkImage, VkImage) { return NotImpl("Resolve"); }

BackendStatus VulkanBackend::Copy(VkCommandBuffer, VkImage, VkImage) { return NotImpl("Copy"); }

BackendStatus VulkanBackend::Present(VkCommandBuffer) { return NotImpl("Present"); }

BrokerResult<HandoffToken> VulkanBackend::Handoff(const OwnershipToken& token, BackendOwner to_owner,
                                                  const SyncPoint& sync) {
	return broker_.Handoff(token, to_owner, sync);
}

CompositePipelineResult VulkanBackend::CreateCompositePipeline(const CompositePipelineDesc& desc) {
	if (device_ == VK_NULL_HANDLE) {
		return FailPipe(BackendError::InvalidArgument, "CreateCompositePipeline: null VkDevice");
	}
	if (desc.color_format == VK_FORMAT_UNDEFINED) {
		return FailPipe(BackendError::InvalidArgument, "CreateCompositePipeline: color_format is UNDEFINED");
	}
	if (desc.vertex_entry == nullptr || desc.vertex_entry[0] == '\0' || desc.fragment_entry == nullptr ||
	    desc.fragment_entry[0] == '\0') {
		return FailPipe(BackendError::InvalidArgument, "CreateCompositePipeline: empty shader entry point");
	}
	const std::span<const uint32_t> vertex_spirv   = desc.vertex_spirv.empty() ? DefaultVertexSpirV() : desc.vertex_spirv;
	const std::span<const uint32_t> fragment_spirv = desc.fragment_spirv.empty() ? DefaultFragmentSpirV() : desc.fragment_spirv;
	if (!SpirVWordsValid(vertex_spirv)) {
		return FailPipe(BackendError::InvalidSpirV, "CreateCompositePipeline: invalid vertex SPIR-V (size/magic)");
	}
	if (!SpirVWordsValid(fragment_spirv)) {
		return FailPipe(BackendError::InvalidSpirV, "CreateCompositePipeline: invalid fragment SPIR-V (size/magic)");
	}
	if (!dispatch_.complete()) {
		return FailPipe(BackendError::MissingDispatch, "CreateCompositePipeline: incomplete Vulkan dispatch");
	}

	CompositePipeline created;
	created.template_key = MakeCompositeTemplateKey(desc);

	VkDescriptorSetLayoutBinding binding{};
	binding.binding            = 0;
	binding.descriptorType     = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	binding.descriptorCount    = 1;
	binding.stageFlags         = VK_SHADER_STAGE_FRAGMENT_BIT;
	VkDescriptorSetLayoutCreateInfo set_info{};
	set_info.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	set_info.bindingCount = 1;
	set_info.pBindings    = &binding;
	VkResult result = dispatch_.create_descriptor_set_layout(device_, &set_info, nullptr, &created.set_layout);
	if (result != VK_SUCCESS) {
		return FailPipe(BackendError::VulkanFailure, "CreateCompositePipeline: vkCreateDescriptorSetLayout failed", result);
	}

	VkPipelineLayoutCreateInfo layout_info{};
	layout_info.sType            = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layout_info.setLayoutCount   = 1;
	layout_info.pSetLayouts      = &created.set_layout;
	result = dispatch_.create_pipeline_layout(device_, &layout_info, nullptr, &created.layout);
	if (result != VK_SUCCESS) {
		DestroyCompositePipeline(created);
		return FailPipe(BackendError::VulkanFailure, "CreateCompositePipeline: vkCreatePipelineLayout failed", result);
	}

	VkShaderModule vertex_module = VK_NULL_HANDLE;
	VkShaderModule fragment_module = VK_NULL_HANDLE;
	const auto make_module = [&](std::span<const uint32_t> words, VkShaderModule& module) {
		VkShaderModuleCreateInfo info{};
		info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
		info.codeSize = words.size() * sizeof(uint32_t);
		info.pCode    = words.data();
		return dispatch_.create_shader_module(device_, &info, nullptr, &module);
	};
	result = make_module(vertex_spirv, vertex_module);
	if (result == VK_SUCCESS) result = make_module(fragment_spirv, fragment_module);
	if (result != VK_SUCCESS) {
		if (vertex_module != VK_NULL_HANDLE) dispatch_.destroy_shader_module(device_, vertex_module, nullptr);
		if (fragment_module != VK_NULL_HANDLE) dispatch_.destroy_shader_module(device_, fragment_module, nullptr);
		DestroyCompositePipeline(created);
		return FailPipe(BackendError::VulkanFailure, "CreateCompositePipeline: vkCreateShaderModule failed", result);
	}

	VkPipelineShaderStageCreateInfo stages[2]{};
	stages[0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vertex_module;
	stages[0].pName  = desc.vertex_entry;
	stages[1].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = fragment_module;
	stages[1].pName  = desc.fragment_entry;

	VkPipelineVertexInputStateCreateInfo vertex_input{};
	vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	VkPipelineInputAssemblyStateCreateInfo input_assembly{};
	input_assembly.sType    = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkPipelineViewportStateCreateInfo viewport_state{};
	viewport_state.sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	viewport_state.viewportCount = 1;
	viewport_state.scissorCount  = 1;
	VkPipelineRasterizationStateCreateInfo rasterizer{};
	rasterizer.sType              = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rasterizer.polygonMode        = VK_POLYGON_MODE_FILL;
	rasterizer.cullMode           = VK_CULL_MODE_NONE;
	rasterizer.frontFace          = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	rasterizer.lineWidth          = 1.0f;
	VkPipelineMultisampleStateCreateInfo multisample{};
	multisample.sType                = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineColorBlendAttachmentState blend_attachment{};
	blend_attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
	                                  VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	VkPipelineColorBlendStateCreateInfo color_blend{};
	color_blend.sType             = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	color_blend.attachmentCount   = 1;
	color_blend.pAttachments      = &blend_attachment;
	const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineDynamicStateCreateInfo dynamic_state{};
	dynamic_state.sType            = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynamic_state.dynamicStateCount = 2;
	dynamic_state.pDynamicStates   = dynamic_states;
	VkPipelineRenderingCreateInfo rendering_info{};
	rendering_info.sType                   = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
	rendering_info.colorAttachmentCount    = 1;
	rendering_info.pColorAttachmentFormats = &desc.color_format;

	VkGraphicsPipelineCreateInfo pipeline_info{};
	pipeline_info.sType                  = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	pipeline_info.pNext                  = &rendering_info;
	pipeline_info.stageCount             = 2;
	pipeline_info.pStages                = stages;
	pipeline_info.pVertexInputState      = &vertex_input;
	pipeline_info.pInputAssemblyState    = &input_assembly;
	pipeline_info.pViewportState         = &viewport_state;
	pipeline_info.pRasterizationState    = &rasterizer;
	pipeline_info.pMultisampleState      = &multisample;
	pipeline_info.pColorBlendState       = &color_blend;
	pipeline_info.pDynamicState          = &dynamic_state;
	pipeline_info.layout                 = created.layout;
	pipeline_info.renderPass             = VK_NULL_HANDLE;
	result = dispatch_.create_graphics_pipelines(device_, desc.pipeline_cache, 1, &pipeline_info, nullptr,
	                                             &created.pipeline);

	dispatch_.destroy_shader_module(device_, vertex_module, nullptr);
	dispatch_.destroy_shader_module(device_, fragment_module, nullptr);
	if (result != VK_SUCCESS) {
		DestroyCompositePipeline(created);
		return FailPipe(BackendError::VulkanFailure, "CreateCompositePipeline: vkCreateGraphicsPipelines failed", result);
	}

	owned_pipelines_.push_back(created);
	CompositePipelineResult out;
	out.ok    = true;
	out.value = created;
	return out;
}

void VulkanBackend::DestroyCompositePipeline(CompositePipeline& pipeline) noexcept {
	for (size_t i = 0; i < owned_pipelines_.size(); ++i) {
		if (owned_pipelines_[i].pipeline == pipeline.pipeline && pipeline.pipeline != VK_NULL_HANDLE) {
			owned_pipelines_.erase(owned_pipelines_.begin() + static_cast<std::ptrdiff_t>(i));
			break;
		}
	}
	if (device_ == VK_NULL_HANDLE || !dispatch_.complete()) {
		pipeline = {};
		return;
	}
	if (pipeline.pipeline != VK_NULL_HANDLE) dispatch_.destroy_pipeline(device_, pipeline.pipeline, nullptr);
	if (pipeline.layout != VK_NULL_HANDLE) dispatch_.destroy_pipeline_layout(device_, pipeline.layout, nullptr);
	if (pipeline.set_layout != VK_NULL_HANDLE) {
		dispatch_.destroy_descriptor_set_layout(device_, pipeline.set_layout, nullptr);
	}
	pipeline = {};
}

BackendStatus VulkanBackend::RecordCompositeDraw(VkCommandBuffer cmd, const CompositePipeline& pipeline,
                                                  const CompositeDrawDesc& draw) {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "RecordCompositeDraw: no active pass");
	if (cmd == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "RecordCompositeDraw: null command buffer");
	}
	if (!pipeline.valid()) {
		return BackendStatus::Failure(BackendError::PipelineInvalid, "RecordCompositeDraw: invalid pipeline");
	}
	if (draw.target_image == VK_NULL_HANDLE || draw.target_view == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "RecordCompositeDraw: null target image/view");
	}
	if (draw.width == 0 || draw.height == 0) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "RecordCompositeDraw: zero draw extent");
	}
	if (draw.descriptor_set == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "RecordCompositeDraw: null descriptor set");
	}
	const BackendStatus dispatch_status = RequireDispatch();
	if (!dispatch_status) return dispatch_status;

	const BackendStatus entry = Barrier(cmd, ImageBarrierDesc{draw.target_image, draw.target_layout_before,
	                                                          VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	                                                          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
	                                                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
	                                                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT});
	if (!entry) return entry;

	VkRenderingAttachmentInfo attachment{};
	attachment.sType       = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
	attachment.imageView   = draw.target_view;
	attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	attachment.loadOp      = VK_ATTACHMENT_LOAD_OP_LOAD;
	attachment.storeOp     = VK_ATTACHMENT_STORE_OP_STORE;
	VkRenderingInfo rendering{};
	rendering.sType                = VK_STRUCTURE_TYPE_RENDERING_INFO;
	rendering.renderArea           = {{0, 0}, {draw.width, draw.height}};
	rendering.layerCount           = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments    = &attachment;
	dispatch_.cmd_begin_rendering(cmd, &rendering);

	dispatch_.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.pipeline);
	dispatch_.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.layout, 0, 1,
	                                   &draw.descriptor_set, 0, nullptr);
	const VkViewport viewport{0.0f, 0.0f, static_cast<float>(draw.width), static_cast<float>(draw.height), 0.0f, 1.0f};
	const VkRect2D   scissor{{0, 0}, {draw.width, draw.height}};
	dispatch_.cmd_set_viewport(cmd, 0, 1, &viewport);
	dispatch_.cmd_set_scissor(cmd, 0, 1, &scissor);
	dispatch_.cmd_draw(cmd, 3, 1, 0, 0);
	dispatch_.cmd_end_rendering(cmd);

	return Barrier(cmd, ImageBarrierDesc{draw.target_image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	                                     draw.target_layout_after, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                                     VK_ACCESS_MEMORY_READ_BIT});
}

} // namespace Libs::Graphics::RageNative
