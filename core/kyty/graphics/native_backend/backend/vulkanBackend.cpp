#include "graphics/native_backend/backend/vulkanBackend.h"

#include <atomic>
#include <cstdio>
#include <string>
#include <utility>

namespace Libs::Graphics::NativeBackend {
namespace {

BackendStatus NotImpl(const char* op) {
	return BackendStatus::Failure(BackendError::NotImplemented, std::string(op) + ": not implemented in native-backend PoC skeleton");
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

std::span<const uint32_t> DefaultComputeSpirV() noexcept {
	return std::span<const uint32_t>(kComputeFillSpirV, kComputeFillSpirVCount);
}

CompositePipelineResult FailPipe(BackendError error, std::string message, VkResult vk = VK_SUCCESS) {
	CompositePipelineResult result;
	result.ok        = false;
	result.error     = error;
	result.vk_result = vk;
	result.message   = std::move(message);
	return result;
}

ComputePipelineResult FailComputePipe(BackendError error, std::string message, VkResult vk = VK_SUCCESS) {
	ComputePipelineResult result;
	result.ok        = false;
	result.error     = error;
	result.vk_result = vk;
	result.message   = std::move(message);
	return result;
}

GraphicsPipelineResult FailGraphicsPipe(BackendError error, std::string message) {
	GraphicsPipelineResult result;
	result.ok    = false;
	result.error = error;
	result.message = std::move(message);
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
	dispatch.cmd_draw_indexed              = Proc<PFN_vkCmdDrawIndexed>(get_proc, device, "vkCmdDrawIndexed");
	dispatch.cmd_push_constants            = Proc<PFN_vkCmdPushConstants>(get_proc, device, "vkCmdPushConstants");
	dispatch.cmd_pipeline_barrier          = Proc<PFN_vkCmdPipelineBarrier>(get_proc, device, "vkCmdPipelineBarrier");
	dispatch.cmd_begin_rendering           = Proc<PFN_vkCmdBeginRendering>(get_proc, device, "vkCmdBeginRendering");
	dispatch.cmd_end_rendering             = Proc<PFN_vkCmdEndRendering>(get_proc, device, "vkCmdEndRendering");
	dispatch.create_compute_pipelines      = Proc<PFN_vkCreateComputePipelines>(get_proc, device, "vkCreateComputePipelines");
	dispatch.cmd_dispatch                  = Proc<PFN_vkCmdDispatch>(get_proc, device, "vkCmdDispatch");
	dispatch.cmd_dispatch_indirect         = Proc<PFN_vkCmdDispatchIndirect>(get_proc, device, "vkCmdDispatchIndirect");
	return dispatch;
}

VulkanBackend::VulkanBackend(VkDevice device, VulkanDispatch dispatch, ResourceBroker& broker) noexcept
    : device_(device), dispatch_(dispatch), broker_(broker) {}

VulkanBackend::~VulkanBackend() {
	std::vector<CompositePipeline> owned = std::move(owned_pipelines_);
	owned_pipelines_.clear();
	for (CompositePipeline& pipeline : owned) DestroyCompositePipeline(pipeline);
	std::vector<ComputePipeline> owned_compute = std::move(owned_compute_pipelines_);
	owned_compute_pipelines_.clear();
	for (ComputePipeline& pipeline : owned_compute) DestroyComputePipeline(pipeline);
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

BackendStatus VulkanBackend::RequireDrawDispatch() const noexcept {
	if (device_ == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "VulkanBackend: null VkDevice");
	}
	if (!dispatch_.draw_complete()) {
		return BackendStatus::Failure(BackendError::MissingDispatch,
		                              "VulkanBackend: incomplete Vulkan draw-recording dispatch");
	}
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::RequireComputeDispatch() const noexcept {
	if (device_ == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "VulkanBackend: null VkDevice");
	}
	if (!dispatch_.compute_complete()) {
		return BackendStatus::Failure(BackendError::MissingDispatch, "VulkanBackend: incomplete Vulkan compute dispatch");
	}
	return BackendStatus::Success();
}

void VulkanBackend::ReleasePassTokensLocked() noexcept {
	for (auto it = tokens_.rbegin(); it != tokens_.rend(); ++it) (void)broker_.Release(*it);
	tokens_.clear();
}

void VulkanBackend::SetTemplateStore(TemplateStore* store, std::filesystem::path path,
                                     uint64_t recompiler_stamp) {
	// Stamp=0 footgun guard (TEMPLATE-STAMP): a non-empty path with a zero
	// stamp would save a store that any real config fingerprint rejects on
	// load (whole-store mismatch). Warn once, loudly, but keep operating:
	// existing callers may rely on the current behavior. stderr (not LOGF):
	// this TU deliberately has no logging dependency so the GPU-free tests
	// can link it without common/logging/fmt (cf. renderGraph.cpp).
	if (store != nullptr && !path.empty() && recompiler_stamp == 0) {
		static std::atomic<bool> warned{false};
		if (!warned.exchange(true, std::memory_order_relaxed)) {
			std::fprintf(stderr,
			             "WARNING: VulkanBackend::SetTemplateStore: non-empty template-store path "
			             "'%s' with recompiler_stamp=0 -- saves will be stamped 0 and rejected on "
			             "load by any config with a nonzero fingerprint; pass the integrator's "
			             "ShaderStoreBuildStamp.\n",
			             path.string().c_str());
			std::fflush(stderr);
		}
	}
	template_store_       = store;
	template_store_path_  = store != nullptr ? std::move(path) : std::filesystem::path{};
	template_store_stamp_ = store != nullptr ? recompiler_stamp : 0;
	last_template_save_   = TemplateStoreResult{};
}

void VulkanBackend::PersistPipelineTemplate(CommandTemplate tmpl) {
	if (template_store_ == nullptr) return;
	// Preserve a pre-seeded concrete binding (valid handle + its
	// format/offset/view/access/owner and template_version) for the same
	// key: the schema template built from the desc has no resource pinned,
	// and replacing it would silently drop the generation expectation.
	// TEMPLATE-FIX-A: only preserve when the seeded handle is still LIVE
	// in the broker; a stale (bumped/vanished) concrete binding must
	// degrade to the schema binding from the desc so the next save
	// self-heals instead of perpetuating a poisoned expectation.
	if (const auto existing = template_store_->FindCopy(tmpl.key)) {
		bool                     preserved = false;
		for (BindingRequirement& binding : tmpl.bindings) {
			if (binding.expected_handle.valid()) continue;
			for (const BindingRequirement& seeded : existing->bindings) {
				if (seeded.name == binding.name && seeded.expected_handle.valid() && // TEMPLATE-FIX-A
				    broker_.Lookup(seeded.expected_handle).has_value()) { // TEMPLATE-FIX-A: live-only preserve guard
					binding.expected_handle = seeded.expected_handle;
					binding.offset          = seeded.offset;
					binding.format_tag      = seeded.format_tag;
					binding.view_id         = seeded.view_id;
					binding.access          = seeded.access;
					binding.required_owner  = seeded.required_owner;
					preserved               = true;
				}
			}
		}
		if (preserved) tmpl.template_version = existing->template_version;
	}
	template_store_->Upsert(std::move(tmpl));
	if (!template_store_path_.empty()) {
		last_template_save_ = template_store_->SaveToDisk(template_store_path_, template_store_stamp_);
	}
}

BackendStatus VulkanBackend::ValidateStoredTemplate(const char* op, const TemplateKey& current_key,
                                                    PipelineStageAbstract binding_stage) const {
	if (template_store_ == nullptr) return BackendStatus::Success();
	const std::string prefix = std::string(op) + ": ";
	const auto stored = template_store_->FindCopy(current_key);
	if (!stored) {
		return BackendStatus::Failure(BackendError::BrokerFailure,
		                              prefix + "template validation failed: no stored template for pipeline key "
		                                       "(configure the store before creating the pipeline or seed it)");
	}
	CommandTemplate tmpl = std::move(*stored); // FindCopy copies under the store lock
	std::vector<DynamicBinding> dynamics;
	dynamics.reserve(tmpl.bindings.size());
	for (size_t i = 0; i < tmpl.bindings.size(); ++i) {
		BindingRequirement& req = tmpl.bindings[i];
		// The pass usage feeding this binding: prefer exact stage+access,
		// then stage alone (an access difference is then reported by
		// ValidateTemplate as AccessMismatch, not silently re-targeted).
		const UsageDeclaration* chosen = nullptr;
		for (const UsageDeclaration& usage : pass_usages_) {
			if (usage.stage == binding_stage && usage.access == req.access) {
				chosen = &usage;
				break;
			}
		}
		if (chosen == nullptr) {
			for (const UsageDeclaration& usage : pass_usages_) {
				if (usage.stage == binding_stage) {
					chosen = &usage;
					break;
				}
			}
		}
		if (chosen == nullptr) {
			BindingMismatch missing;
			missing.binding_index = i;
			missing.binding_name  = req.name;
			missing.reason        = MismatchReason::MissingBinding;
			missing.expected      = std::to_string(req.expected_handle.backing_id) + ":" +
			                  std::to_string(req.expected_handle.generation);
			missing.actual = "<no pass usage at expected stage>";
			return BackendStatus::Failure(BackendError::BrokerFailure,
			                              prefix + "template validation failed: " + DescribeMismatch(missing));
		}
		std::string backing_format;
		if (const auto info = broker_.backing_store().QueryResource(chosen->handle.backing_id)) {
			backing_format = info->format_tag;
		}
		if (!req.expected_handle.valid()) {
			// Schema-only template: instantiate the expectation from the
			// current pass usage. Key fields, access and required_owner
			// still come from the stored template, and ValidateTemplate
			// re-checks the handle against the broker registry (attached?
			// backing alive? owner as required?).
			req.expected_handle = chosen->handle;
			if (!backing_format.empty()) req.format_tag = backing_format;
		}
		DynamicBinding dynamic;
		dynamic.name       = req.name;
		dynamic.handle     = chosen->handle;
		dynamic.offset     = req.offset;
		dynamic.format_tag = !backing_format.empty() ? backing_format : req.format_tag;
		dynamic.view_id    = req.view_id;
		dynamic.access     = chosen->access;
		dynamics.push_back(std::move(dynamic));
	}
	const ValidationResult validation = broker_.ValidateTemplate(tmpl, current_key, dynamics);
	if (validation.valid()) return BackendStatus::Success();
	std::string message = prefix + "template validation failed: " + DescribeMismatch(validation.mismatches.front());
	if (validation.mismatches.size() > 1) {
		message += " (+" + std::to_string(validation.mismatches.size() - 1) + " more)";
	}
	return BackendStatus::Failure(BackendError::BrokerFailure, std::move(message));
}

BackendStatus VulkanBackend::ValidateBoundReplayTemplate(const char* op, VkPipeline pipeline) const {
	if (template_store_ == nullptr) return BackendStatus::Success();
	const CompositePipeline* owned = nullptr;
	for (const CompositePipeline& candidate : owned_pipelines_) {
		if (candidate.pipeline == pipeline) {
			owned = &candidate;
			break;
		}
	}
	if (owned == nullptr) return BackendStatus::Success(); // guest pipeline: not wired, old behavior
	const auto stored = template_store_->FindCopy(owned->template_key);
	if (!stored) return BackendStatus::Success(); // no template opted in for this pipeline
	CommandTemplate tmpl = std::move(*stored);
	bool            concrete = false;
	for (const BindingRequirement& binding : tmpl.bindings) concrete = concrete || binding.expected_handle.valid();
	if (!concrete) return BackendStatus::Success(); // schema-only: nothing pinnable at replay time
	// Registry-truth check at host record time: dynamics are the template's
	// own expectations, so ValidateTemplate's classification reports a
	// bumped/vanished generation as StaleGeneration/UnknownResource.
	// required_owner is dropped: ownership was checked against the active
	// pass at host record time (RecordCompositeDraw); at stream replay the
	// pass has ended and no owner is held.
	std::vector<DynamicBinding> dynamics;
	dynamics.reserve(tmpl.bindings.size());
	for (BindingRequirement& req : tmpl.bindings) {
		req.required_owner = BackendOwner::Unowned;
		dynamics.push_back(DynamicBinding{req.name, req.expected_handle, req.offset, req.format_tag, req.view_id,
		                                  req.access});
	}
	const ValidationResult validation = broker_.ValidateTemplate(tmpl, owned->template_key, dynamics);
	if (validation.valid()) return BackendStatus::Success();
	const std::string prefix = std::string(op) + ": ";
	std::string         message =
	    prefix + "template validation failed: " + DescribeMismatch(validation.mismatches.front());
	if (validation.mismatches.size() > 1) {
		message += " (+" + std::to_string(validation.mismatches.size() - 1) + " more)";
	}
	return BackendStatus::Failure(BackendError::BrokerFailure, std::move(message));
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
			pass_usages_.clear();
			(void)broker_.ClearPassUsage(desc.id);
			return BackendStatus::Failure(BackendError::BrokerFailure,
			                               "BeginPass: Acquire failed: " + acquired.message);
		}
		tokens_.push_back(acquired.value);
	}
	pass_id_                = desc.id;
	pass_usages_            = desc.usages;
	bound_compute_pipeline_ = {};
	in_pass_                = true;
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::EndPass() {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "EndPass: no active pass");
	bool        all_released = true;
	for (auto it = tokens_.rbegin(); it != tokens_.rend(); ++it) {
		if (!broker_.Release(*it)) all_released = false;
	}
	tokens_.clear();
	pass_usages_.clear();
	(void)broker_.ClearPassUsage(pass_id_);
	last_sync_point_        = broker_.SignalTimeline();
	bound_compute_pipeline_ = {};
	in_pass_                = false;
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

BackendStatus VulkanBackend::BindGraphicsPipeline(VkCommandBuffer cmd, const GraphicsPipeline& pipeline) {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "BindGraphicsPipeline: no active pass");
	if (cmd == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "BindGraphicsPipeline: null command buffer");
	}
	if (!pipeline.valid()) {
		return BackendStatus::Failure(BackendError::PipelineInvalid, "BindGraphicsPipeline: invalid pipeline");
	}
	const BackendStatus dispatch_status = RequireDrawDispatch();
	if (!dispatch_status) return dispatch_status;
	dispatch_.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.pipeline);
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::BindGraphicsResources(VkCommandBuffer cmd, const GraphicsPipeline& pipeline,
                                                   VkDescriptorSet set) {
	if (!in_pass_) {
		return BackendStatus::Failure(BackendError::NotInPass, "BindGraphicsResources: no active pass");
	}
	if (cmd == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "BindGraphicsResources: null command buffer");
	}
	if (!pipeline.valid()) {
		return BackendStatus::Failure(BackendError::PipelineInvalid, "BindGraphicsResources: invalid pipeline");
	}
	if (set == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "BindGraphicsResources: null descriptor set");
	}
	const BackendStatus dispatch_status = RequireDrawDispatch();
	if (!dispatch_status) return dispatch_status;
	dispatch_.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.layout, 0, 1, &set, 0,
	                                   nullptr);
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::Draw(VkCommandBuffer cmd, const GraphicsPipeline& pipeline, VkDescriptorSet set,
                                  uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
                                  uint32_t first_instance) {
	return RecordGraphicsDrawImpl("Draw", cmd, pipeline, set, vertex_count, instance_count, first_vertex, 0,
	                              first_instance, false, true);
}

BackendStatus VulkanBackend::DrawIndexed(VkCommandBuffer cmd, const GraphicsPipeline& pipeline,
                                         VkDescriptorSet set, uint32_t index_count, uint32_t instance_count,
                                         uint32_t first_index, int32_t vertex_offset, uint32_t first_instance) {
	return RecordGraphicsDrawImpl("DrawIndexed", cmd, pipeline, set, index_count, instance_count, first_index,
	                              vertex_offset, first_instance, true, true);
}

BackendStatus VulkanBackend::DrawBoundReplay(VkCommandBuffer cmd, VkPipeline pipeline, VkPipelineLayout layout,
                                             uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
                                             uint32_t first_instance) {
	if (cmd == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "DrawBoundReplay: null command buffer");
	}
	if (pipeline == VK_NULL_HANDLE || layout == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::PipelineInvalid, "DrawBoundReplay: invalid pipeline/layout");
	}
	if (vertex_count == 0 || instance_count == 0) {
		return BackendStatus::Failure(BackendError::InvalidArgument,
		                              "DrawBoundReplay: vertex/instance count must be nonzero");
	}
	if (dispatch_.cmd_bind_pipeline == nullptr || dispatch_.cmd_draw == nullptr) {
		return BackendStatus::Failure(BackendError::MissingDispatch,
		                              "DrawBoundReplay: incomplete Vulkan draw dispatch (bind-pipeline/draw)");
	}
	const BackendStatus template_status = ValidateBoundReplayTemplate("DrawBoundReplay", pipeline);
	if (!template_status) return template_status;
	dispatch_.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
	dispatch_.cmd_draw(cmd, vertex_count, instance_count, first_vertex, first_instance);
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::DrawIndexedBoundReplay(VkCommandBuffer cmd, VkPipeline pipeline, VkPipelineLayout layout,
                                                    uint32_t index_count, uint32_t instance_count, uint32_t first_index,
                                                    int32_t vertex_offset, uint32_t first_instance) {
	if (cmd == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "DrawIndexedBoundReplay: null command buffer");
	}
	if (pipeline == VK_NULL_HANDLE || layout == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::PipelineInvalid, "DrawIndexedBoundReplay: invalid pipeline/layout");
	}
	if (index_count == 0 || instance_count == 0) {
		return BackendStatus::Failure(BackendError::InvalidArgument,
		                              "DrawIndexedBoundReplay: index/instance count must be nonzero");
	}
	if (dispatch_.cmd_bind_pipeline == nullptr || dispatch_.cmd_draw == nullptr ||
	    dispatch_.cmd_draw_indexed == nullptr) {
		return BackendStatus::Failure(BackendError::MissingDispatch,
		                              "DrawIndexedBoundReplay: incomplete Vulkan draw dispatch (bind-pipeline/draw-indexed)");
	}
	const BackendStatus template_status = ValidateBoundReplayTemplate("DrawIndexedBoundReplay", pipeline);
	if (!template_status) return template_status;
	dispatch_.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
	dispatch_.cmd_draw_indexed(cmd, index_count, instance_count, first_index, vertex_offset, first_instance);
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::DrawReplay(VkCommandBuffer cmd, const GraphicsPipeline& pipeline, VkDescriptorSet set,
                                        uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
                                        uint32_t first_instance) {
	return RecordGraphicsDrawImpl("DrawReplay", cmd, pipeline, set, vertex_count, instance_count, first_vertex, 0,
	                              first_instance, false, false);
}

BackendStatus VulkanBackend::DrawIndexedReplay(VkCommandBuffer cmd, const GraphicsPipeline& pipeline,
                                               VkDescriptorSet set, uint32_t index_count, uint32_t instance_count,
                                               uint32_t first_index, int32_t vertex_offset,
                                               uint32_t first_instance) {
	return RecordGraphicsDrawImpl("DrawIndexedReplay", cmd, pipeline, set, index_count, instance_count, first_index,
	                              vertex_offset, first_instance, true, false);
}

BackendStatus VulkanBackend::RecordGraphicsDrawImpl(const char* op, VkCommandBuffer cmd,
                                                    const GraphicsPipeline& pipeline, VkDescriptorSet set,
                                                    uint32_t count, uint32_t instance_count, uint32_t first,
                                                    int32_t vertex_offset, uint32_t first_instance, bool indexed,
                                                    bool require_pass) {
	const std::string prefix = std::string(op) + ": ";
	if (require_pass && !in_pass_) {
		return BackendStatus::Failure(BackendError::NotInPass, prefix + "no active pass");
	}
	if (cmd == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, prefix + "null command buffer");
	}
	if (!pipeline.valid()) {
		return BackendStatus::Failure(BackendError::PipelineInvalid, prefix + "invalid pipeline");
	}
	if (set == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, prefix + "null descriptor set");
	}
	if (count == 0 || instance_count == 0) {
		return BackendStatus::Failure(BackendError::InvalidArgument,
		                              prefix + (indexed ? "index/instance count must be nonzero"
		                                                : "vertex/instance count must be nonzero"));
	}
	// Negative viewport width/height are legal Vulkan (axis flip); only a
	// zero extent is unrecordable dynamic state.
	if (pipeline.viewport.width == 0.0f || pipeline.viewport.height == 0.0f ||
	    pipeline.scissor.extent.width == 0 || pipeline.scissor.extent.height == 0) {
		return BackendStatus::Failure(BackendError::InvalidArgument,
		                              prefix + "zero viewport/scissor extent in pipeline bundle");
	}
	const BackendStatus dispatch_status = RequireDrawDispatch();
	if (!dispatch_status) return dispatch_status;
	if (indexed && dispatch_.cmd_draw_indexed == nullptr) {
		return BackendStatus::Failure(BackendError::MissingDispatch,
		                              prefix + "incomplete Vulkan draw dispatch (vkCmdDrawIndexed)");
	}
	dispatch_.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.pipeline);
	dispatch_.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.layout, 0, 1, &set, 0,
	                                   nullptr);
	dispatch_.cmd_set_viewport(cmd, 0, 1, &pipeline.viewport);
	dispatch_.cmd_set_scissor(cmd, 0, 1, &pipeline.scissor);
	if (indexed) {
		dispatch_.cmd_draw_indexed(cmd, count, instance_count, first, vertex_offset, first_instance);
	} else {
		dispatch_.cmd_draw(cmd, count, instance_count, first, first_instance);
	}
	return BackendStatus::Success();
}

GraphicsPipelineResult VulkanBackend::AdoptGraphicsPipeline(const GraphicsPipelineDesc& desc) {
	// Pure wrap: no device/dispatch requirement, no registration, no
	// ownership. Handles stay PipelineCache-owned; see ReleaseGraphicsPipeline.
	if (desc.pipeline == VK_NULL_HANDLE || desc.layout == VK_NULL_HANDLE) {
		return FailGraphicsPipe(BackendError::PipelineInvalid,
		                        "AdoptGraphicsPipeline: null pipeline or pipeline layout");
	}
	if (desc.pipeline_state_hash == 0) {
		return FailGraphicsPipe(BackendError::InvalidArgument,
		                        "AdoptGraphicsPipeline: caller pipeline_state_hash must be nonzero");
	}
	GraphicsPipelineResult result;
	result.ok                    = true;
	result.value.pipeline        = desc.pipeline;
	result.value.layout          = desc.layout;
	result.value.set_layout      = desc.set_layout;
	result.value.color_format    = desc.color_format;
	result.value.viewport        = desc.viewport;
	result.value.scissor         = desc.scissor;
	result.value.template_key    = MakeGraphicsTemplateKey(desc);
	result.value.owned           = false;
	return result;
}

void VulkanBackend::ReleaseGraphicsPipeline(GraphicsPipeline& pipeline) noexcept {
	// Deliberately NOT a Vulkan destroy: adopted handles are owned by the
	// caller (PipelineCache) and may outlive this bundle. Just zero it.
	pipeline = {};
}

BackendStatus VulkanBackend::BindComputePipeline(VkCommandBuffer cmd, const ComputePipeline& pipeline) {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "BindComputePipeline: no active pass");
	if (cmd == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "BindComputePipeline: null command buffer");
	}
	if (!pipeline.valid()) {
		return BackendStatus::Failure(BackendError::PipelineInvalid, "BindComputePipeline: invalid pipeline");
	}
	const BackendStatus dispatch_status = RequireComputeDispatch();
	if (!dispatch_status) return dispatch_status;
	dispatch_.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
	bound_compute_pipeline_ = pipeline;
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::BindComputeResources(VkCommandBuffer cmd, const ComputePipeline& pipeline,
                                                  VkDescriptorSet set) {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "BindComputeResources: no active pass");
	if (cmd == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "BindComputeResources: null command buffer");
	}
	if (!pipeline.valid()) {
		return BackendStatus::Failure(BackendError::PipelineInvalid, "BindComputeResources: invalid pipeline");
	}
	if (set == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "BindComputeResources: null descriptor set");
	}
	const BackendStatus dispatch_status = RequireComputeDispatch();
	if (!dispatch_status) return dispatch_status;
	dispatch_.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.layout, 0, 1, &set, 0, nullptr);
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::Dispatch(VkCommandBuffer cmd, uint32_t x, uint32_t y, uint32_t z) {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "Dispatch: no active pass");
	if (cmd == VK_NULL_HANDLE) return BackendStatus::Failure(BackendError::InvalidArgument, "Dispatch: null command buffer");
	if (x == 0 || y == 0 || z == 0) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "Dispatch: group count must be nonzero");
	}
	if (!bound_compute_pipeline_.valid()) {
		return BackendStatus::Failure(BackendError::PipelineInvalid,
		                              "Dispatch: no compute pipeline bound (call BindComputePipeline first)");
	}
	const BackendStatus dispatch_status = RequireComputeDispatch();
	if (!dispatch_status) return dispatch_status;
	dispatch_.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bound_compute_pipeline_.pipeline);
	dispatch_.cmd_dispatch(cmd, x, y, z);
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::DispatchIndirect(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset) {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "DispatchIndirect: no active pass");
	if (cmd == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "DispatchIndirect: null command buffer");
	}
	if (buffer == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "DispatchIndirect: null buffer");
	}
	if ((offset % 4) != 0) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "DispatchIndirect: offset must be 4-byte aligned");
	}
	if (!bound_compute_pipeline_.valid()) {
		return BackendStatus::Failure(BackendError::PipelineInvalid,
		                              "DispatchIndirect: no compute pipeline bound (call BindComputePipeline first)");
	}
	const BackendStatus dispatch_status = RequireComputeDispatch();
	if (!dispatch_status) return dispatch_status;
	dispatch_.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bound_compute_pipeline_.pipeline);
	dispatch_.cmd_dispatch_indirect(cmd, buffer, offset);
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::RecordComputeDispatch(VkCommandBuffer cmd, const ComputePipeline& pipeline, uint32_t x,
                                                   uint32_t y, uint32_t z) {
	if (!in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "RecordComputeDispatch: no active pass");
	if (cmd == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "RecordComputeDispatch: null command buffer");
	}
	if (!pipeline.valid()) {
		return BackendStatus::Failure(BackendError::PipelineInvalid, "RecordComputeDispatch: invalid pipeline");
	}
	if (x == 0 || y == 0 || z == 0) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "RecordComputeDispatch: group count must be nonzero");
	}
	const BackendStatus dispatch_status = RequireComputeDispatch();
	if (!dispatch_status) return dispatch_status;
	dispatch_.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
	bound_compute_pipeline_ = pipeline;
	dispatch_.cmd_dispatch(cmd, x, y, z);
	return BackendStatus::Success();
}

BackendStatus VulkanBackend::RecordComputeDispatchIndirect(VkCommandBuffer cmd, const ComputePipeline& pipeline,
                                                           VkBuffer buffer, VkDeviceSize offset) {
	if (!in_pass_) {
		return BackendStatus::Failure(BackendError::NotInPass, "RecordComputeDispatchIndirect: no active pass");
	}
	if (cmd == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "RecordComputeDispatchIndirect: null command buffer");
	}
	if (!pipeline.valid()) {
		return BackendStatus::Failure(BackendError::PipelineInvalid, "RecordComputeDispatchIndirect: invalid pipeline");
	}
	if (buffer == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "RecordComputeDispatchIndirect: null buffer");
	}
	if ((offset % 4) != 0) {
		return BackendStatus::Failure(BackendError::InvalidArgument,
		                              "RecordComputeDispatchIndirect: offset must be 4-byte aligned");
	}
	const BackendStatus dispatch_status = RequireComputeDispatch();
	if (!dispatch_status) return dispatch_status;
	dispatch_.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
	bound_compute_pipeline_ = pipeline;
	dispatch_.cmd_dispatch_indirect(cmd, buffer, offset);
	return BackendStatus::Success();
}

// TEMPLATE-FIX-A: public pass-scoped validation wrapper for deferred
// record paths (renderCompute.cpp NativeComputeRecordFill) that call
// BeginPass at host record time but record via RecordComputeFillReplay
// after EndPass; the replay twin deliberately skips validation. Callers
// must invoke this while the pass is active (pass_usages_ populated).
// With template_store_==nullptr, ValidateStoredTemplate is a no-op
// success, preserving the pre-existing behavior exactly.
BackendStatus VulkanBackend::ValidateComputeFillTemplate(const ComputePipeline& pipeline) const {
	// TEMPLATE-FIX-A2: defensive guards mirroring RecordComputeFillImpl's
	// pass/pipeline preconditions, so a direct caller cannot silently
	// validate against empty pass usages or a default template key.
	if (!in_pass_) { // TEMPLATE-FIX-A2
		return BackendStatus::Failure(BackendError::NotInPass, "RecordComputeFill: no active pass"); // TEMPLATE-FIX-A2
	} // TEMPLATE-FIX-A2
	if (!pipeline.valid()) { // TEMPLATE-FIX-A2
		return BackendStatus::Failure(BackendError::PipelineInvalid, "RecordComputeFill: invalid pipeline"); // TEMPLATE-FIX-A2
	} // TEMPLATE-FIX-A2
	return ValidateStoredTemplate("RecordComputeFill", pipeline.template_key, kComputeBindingStage);
}

BackendStatus VulkanBackend::RecordComputeFill(VkCommandBuffer cmd, const ComputePipeline& pipeline,
                                               VkDescriptorSet set, uint32_t elements, uint32_t value) {
	return RecordComputeFillImpl(cmd, pipeline, set, elements, value, true);
}

BackendStatus VulkanBackend::RecordComputeFillReplay(VkCommandBuffer cmd, const ComputePipeline& pipeline,
                                                     VkDescriptorSet set, uint32_t elements, uint32_t value) {
	return RecordComputeFillImpl(cmd, pipeline, set, elements, value, false);
}

BackendStatus VulkanBackend::RecordComputeFillImpl(VkCommandBuffer cmd, const ComputePipeline& pipeline, VkDescriptorSet set,
                                                   uint32_t elements, uint32_t value, bool require_pass) {
	if (require_pass && !in_pass_) return BackendStatus::Failure(BackendError::NotInPass, "RecordComputeFill: no active pass");
	if (cmd == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "RecordComputeFill: null command buffer");
	}
	if (!pipeline.valid()) {
		return BackendStatus::Failure(BackendError::PipelineInvalid, "RecordComputeFill: invalid pipeline");
	}
	if (set == VK_NULL_HANDLE) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "RecordComputeFill: null descriptor set");
	}
	if (elements == 0) {
		return BackendStatus::Failure(BackendError::InvalidArgument, "RecordComputeFill: element count must be nonzero");
	}
	const BackendStatus dispatch_status = RequireComputeDispatch();
	if (!dispatch_status) return dispatch_status;
	if (dispatch_.cmd_bind_descriptor_sets == nullptr || dispatch_.cmd_push_constants == nullptr) {
		return BackendStatus::Failure(BackendError::MissingDispatch,
		                              "RecordComputeFill: incomplete Vulkan compute dispatch (bind-resources/push-constants)");
	}
	// Template validation is a host record-time gate: it runs here (the
	// pass-scoped twin) against the active pass's usages, never in the
	// stream-replay twin (require_pass==false), which runs after EndPass.
	if (require_pass) {
		const BackendStatus template_status =
		    ValidateStoredTemplate("RecordComputeFill", pipeline.template_key, kComputeBindingStage);
		if (!template_status) return template_status;
	}
	dispatch_.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
	bound_compute_pipeline_ = pipeline;
	dispatch_.cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.layout, 0, 1, &set, 0, nullptr);
	const ComputeFillPushConstants push{elements, value};
	dispatch_.cmd_push_constants(cmd, pipeline.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
	                             static_cast<uint32_t>(sizeof(push)), &push);
	dispatch_.cmd_dispatch(cmd, ComputeFillGroupCount(elements), 1, 1);
	return BackendStatus::Success();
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
	PersistPipelineTemplate(MakeCompositeCommandTemplate(desc));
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

	const BackendStatus template_status =
	    ValidateStoredTemplate("RecordCompositeDraw", pipeline.template_key, kCompositeBindingStage);
	if (!template_status) return template_status;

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

ComputePipelineResult VulkanBackend::CreateComputePipeline(const ComputePipelineDesc& desc) {
	if (device_ == VK_NULL_HANDLE) {
		return FailComputePipe(BackendError::InvalidArgument, "CreateComputePipeline: null VkDevice");
	}
	if (desc.entry == nullptr || desc.entry[0] == '\0') {
		return FailComputePipe(BackendError::InvalidArgument, "CreateComputePipeline: empty shader entry point");
	}
	if (desc.push_constant_stage != VK_SHADER_STAGE_COMPUTE_BIT || desc.push_constant_offset != 0 ||
	    desc.push_constant_size != kComputeFillPushConstantSize) {
		return FailComputePipe(BackendError::InvalidArgument,
		                       "CreateComputePipeline: push-constant schema must be one COMPUTE range at offset 0, 8 bytes");
	}
	const std::span<const uint32_t> spirv = desc.spirv.empty() ? DefaultComputeSpirV() : desc.spirv;
	if (!SpirVWordsValid(spirv)) {
		return FailComputePipe(BackendError::InvalidSpirV, "CreateComputePipeline: invalid SPIR-V (size/magic)");
	}
	if (!dispatch_.compute_complete()) {
		return FailComputePipe(BackendError::MissingDispatch, "CreateComputePipeline: incomplete Vulkan compute dispatch");
	}

	ComputePipeline created;
	created.template_key = MakeComputeTemplateKey(desc);

	VkDescriptorSetLayoutBinding binding{};
	binding.binding            = 0;
	binding.descriptorType     = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	binding.descriptorCount    = 1;
	binding.stageFlags         = VK_SHADER_STAGE_COMPUTE_BIT;
	VkDescriptorSetLayoutCreateInfo set_info{};
	set_info.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	set_info.bindingCount = 1;
	set_info.pBindings    = &binding;
	VkResult result = dispatch_.create_descriptor_set_layout(device_, &set_info, nullptr, &created.set_layout);
	if (result != VK_SUCCESS) {
		return FailComputePipe(BackendError::VulkanFailure, "CreateComputePipeline: vkCreateDescriptorSetLayout failed", result);
	}

	VkPushConstantRange push_range{};
	push_range.stageFlags = desc.push_constant_stage;
	push_range.offset     = desc.push_constant_offset;
	push_range.size       = desc.push_constant_size;
	VkPipelineLayoutCreateInfo layout_info{};
	layout_info.sType                   = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layout_info.setLayoutCount          = 1;
	layout_info.pSetLayouts             = &created.set_layout;
	layout_info.pushConstantRangeCount  = 1;
	layout_info.pPushConstantRanges     = &push_range;
	result = dispatch_.create_pipeline_layout(device_, &layout_info, nullptr, &created.layout);
	if (result != VK_SUCCESS) {
		DestroyComputePipeline(created);
		return FailComputePipe(BackendError::VulkanFailure, "CreateComputePipeline: vkCreatePipelineLayout failed", result);
	}

	VkShaderModule module = VK_NULL_HANDLE;
	VkShaderModuleCreateInfo module_info{};
	module_info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	module_info.codeSize = spirv.size() * sizeof(uint32_t);
	module_info.pCode    = spirv.data();
	result               = dispatch_.create_shader_module(device_, &module_info, nullptr, &module);
	if (result != VK_SUCCESS) {
		if (module != VK_NULL_HANDLE) dispatch_.destroy_shader_module(device_, module, nullptr);
		DestroyComputePipeline(created);
		return FailComputePipe(BackendError::VulkanFailure, "CreateComputePipeline: vkCreateShaderModule failed", result);
	}

	VkPipelineShaderStageCreateInfo stage{};
	stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
	stage.module = module;
	stage.pName  = desc.entry;
	VkComputePipelineCreateInfo pipeline_info{};
	pipeline_info.sType   = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	pipeline_info.stage   = stage;
	pipeline_info.layout  = created.layout;
	result                = dispatch_.create_compute_pipelines(device_, desc.pipeline_cache, 1, &pipeline_info, nullptr,
	                                                           &created.pipeline);

	dispatch_.destroy_shader_module(device_, module, nullptr);
	if (result != VK_SUCCESS) {
		DestroyComputePipeline(created);
		return FailComputePipe(BackendError::VulkanFailure, "CreateComputePipeline: vkCreateComputePipelines failed", result);
	}

	owned_compute_pipelines_.push_back(created);
	PersistPipelineTemplate(MakeComputeCommandTemplate(desc));
	ComputePipelineResult out;
	out.ok    = true;
	out.value = created;
	return out;
}

void VulkanBackend::DestroyComputePipeline(ComputePipeline& pipeline) noexcept {
	for (size_t i = 0; i < owned_compute_pipelines_.size(); ++i) {
		if (owned_compute_pipelines_[i].pipeline == pipeline.pipeline && pipeline.pipeline != VK_NULL_HANDLE) {
			owned_compute_pipelines_.erase(owned_compute_pipelines_.begin() + static_cast<std::ptrdiff_t>(i));
			break;
		}
	}
	if (bound_compute_pipeline_.pipeline == pipeline.pipeline && pipeline.pipeline != VK_NULL_HANDLE) {
		bound_compute_pipeline_ = {};
	}
	if (device_ == VK_NULL_HANDLE || !dispatch_.compute_complete()) {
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

} // namespace Libs::Graphics::NativeBackend
