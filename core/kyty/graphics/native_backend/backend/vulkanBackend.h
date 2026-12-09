#pragma once

// Vulkan implementation of the composite + compute PoC backends. All Vulkan
// entry points go through an injected dispatch table so the GPU-free test can
// exercise every validation/failure path without linking the loader.
// LoadVulkanDispatch() fills the table from a PFN_vkGetDeviceProcAddr.

#include "graphics/native_backend/backend/compositeShaders.h"
#include "graphics/native_backend/backend/computeShaders.h"
#include "graphics/native_backend/backend/nativeBackend.h"

#include <vulkan/vulkan_core.h>

#include <vector>

namespace Libs::Graphics::NativeBackend {

struct VulkanDispatch {
	PFN_vkCreateShaderModule        create_shader_module        = nullptr;
	PFN_vkDestroyShaderModule       destroy_shader_module       = nullptr;
	PFN_vkCreateDescriptorSetLayout create_descriptor_set_layout = nullptr;
	PFN_vkDestroyDescriptorSetLayout destroy_descriptor_set_layout = nullptr;
	PFN_vkCreatePipelineLayout      create_pipeline_layout      = nullptr;
	PFN_vkDestroyPipelineLayout     destroy_pipeline_layout     = nullptr;
	PFN_vkCreateGraphicsPipelines   create_graphics_pipelines   = nullptr;
	PFN_vkDestroyPipeline           destroy_pipeline            = nullptr;
	PFN_vkCmdBindPipeline           cmd_bind_pipeline           = nullptr;
	PFN_vkCmdBindDescriptorSets     cmd_bind_descriptor_sets    = nullptr;
	PFN_vkCmdSetViewport            cmd_set_viewport            = nullptr;
	PFN_vkCmdSetScissor             cmd_set_scissor             = nullptr;
	PFN_vkCmdDraw                   cmd_draw                    = nullptr;
	PFN_vkCmdDrawIndexed            cmd_draw_indexed            = nullptr;
	PFN_vkCmdPushConstants          cmd_push_constants          = nullptr;
	PFN_vkCmdPipelineBarrier        cmd_pipeline_barrier        = nullptr;
	PFN_vkCmdBeginRendering         cmd_begin_rendering         = nullptr;
	PFN_vkCmdEndRendering           cmd_end_rendering           = nullptr;
	PFN_vkCreateComputePipelines    create_compute_pipelines    = nullptr;
	PFN_vkCmdDispatch               cmd_dispatch                = nullptr;
	PFN_vkCmdDispatchIndirect       cmd_dispatch_indirect       = nullptr;

	[[nodiscard]] bool complete() const noexcept {
		return create_shader_module != nullptr && destroy_shader_module != nullptr &&
		       create_descriptor_set_layout != nullptr && destroy_descriptor_set_layout != nullptr &&
		       create_pipeline_layout != nullptr && destroy_pipeline_layout != nullptr &&
		       create_graphics_pipelines != nullptr && destroy_pipeline != nullptr &&
		       cmd_bind_pipeline != nullptr && cmd_bind_descriptor_sets != nullptr &&
		       cmd_set_viewport != nullptr && cmd_set_scissor != nullptr && cmd_draw != nullptr &&
		       cmd_push_constants != nullptr && cmd_pipeline_barrier != nullptr &&
		       cmd_begin_rendering != nullptr && cmd_end_rendering != nullptr;
	}

	// Compute-only completeness: deliberately independent of the graphics-only
	// entries above, so a graphics-complete table that lacks the compute
	// entry points fails compute creation/recording as MissingDispatch
	// instead of dereferencing null (and vice versa).
	[[nodiscard]] bool compute_complete() const noexcept {
		return create_shader_module != nullptr && destroy_shader_module != nullptr &&
		       create_descriptor_set_layout != nullptr && destroy_descriptor_set_layout != nullptr &&
		       create_pipeline_layout != nullptr && destroy_pipeline_layout != nullptr &&
		       create_compute_pipelines != nullptr && destroy_pipeline != nullptr &&
		       cmd_bind_pipeline != nullptr && cmd_dispatch != nullptr && cmd_dispatch_indirect != nullptr;
	}

	// Draw-recording completeness for ADOPTED pipelines: deliberately
	// independent of every create/destroy entry (adopted guest pipelines
	// need no creation dispatch) and of cmd_draw_indexed, which only the
	// indexed ops require and check additionally per-op (the
	// RecordComputeFill bind/push precedent). complete() above is
	// unchanged, so composite creation keeps its existing strictness.
	[[nodiscard]] bool draw_complete() const noexcept {
		return cmd_bind_pipeline != nullptr && cmd_bind_descriptor_sets != nullptr &&
		       cmd_set_viewport != nullptr && cmd_set_scissor != nullptr && cmd_draw != nullptr;
	}
};

[[nodiscard]] VulkanDispatch LoadVulkanDispatch(PFN_vkGetDeviceProcAddr get_proc, VkDevice device) noexcept;

class VulkanBackend final : public INativeBackend {
public:
	VulkanBackend(VkDevice device, VulkanDispatch dispatch, ResourceBroker& broker) noexcept;
	~VulkanBackend() override;

	BackendStatus BeginPass(const PassDesc& desc) override;
	BackendStatus EndPass() override;
	[[nodiscard]] bool      InPass() const noexcept override { return in_pass_; }
	[[nodiscard]] SyncPoint LastSyncPoint() const noexcept override { return last_sync_point_; }

	BackendStatus BindPipeline(VkCommandBuffer cmd, const CompositePipeline& pipeline) override;
	BackendStatus BindResources(VkCommandBuffer cmd, const CompositePipeline& pipeline,
	                            VkDescriptorSet set) override;
	BackendStatus PushConstants(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stage,
	                            uint32_t offset, std::span<const uint8_t> data) override;
	BackendStatus Draw(VkCommandBuffer cmd, const DrawDesc& draw) override;
	BackendStatus BindGraphicsPipeline(VkCommandBuffer cmd, const GraphicsPipeline& pipeline) override;
	BackendStatus BindGraphicsResources(VkCommandBuffer cmd, const GraphicsPipeline& pipeline,
	                                    VkDescriptorSet set) override;
	BackendStatus Draw(VkCommandBuffer cmd, const GraphicsPipeline& pipeline, VkDescriptorSet set,
	                   uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
	                   uint32_t first_instance) override;
	BackendStatus DrawIndexed(VkCommandBuffer cmd, const GraphicsPipeline& pipeline, VkDescriptorSet set,
	                          uint32_t index_count, uint32_t instance_count, uint32_t first_index,
	                          int32_t vertex_offset, uint32_t first_instance) override;
	BackendStatus DrawReplay(VkCommandBuffer cmd, const GraphicsPipeline& pipeline, VkDescriptorSet set,
	                         uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
	                         uint32_t first_instance) override;
	BackendStatus DrawIndexedReplay(VkCommandBuffer cmd, const GraphicsPipeline& pipeline,
	                                VkDescriptorSet set, uint32_t index_count, uint32_t instance_count,
	                                uint32_t first_index, int32_t vertex_offset,
	                                uint32_t first_instance) override;
	BackendStatus DrawBoundReplay(VkCommandBuffer cmd, VkPipeline pipeline, VkPipelineLayout layout,
	                              uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
	                              uint32_t first_instance) override;
	GraphicsPipelineResult AdoptGraphicsPipeline(const GraphicsPipelineDesc& desc) override;
	void                   ReleaseGraphicsPipeline(GraphicsPipeline& pipeline) noexcept override;
	BackendStatus DrawIndirect(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset, uint32_t count,
	                           uint32_t stride) override;
	BackendStatus Dispatch(VkCommandBuffer cmd, uint32_t x, uint32_t y, uint32_t z) override;
	BackendStatus DispatchIndirect(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset) override;
	BackendStatus BindComputePipeline(VkCommandBuffer cmd, const ComputePipeline& pipeline) override;
	BackendStatus BindComputeResources(VkCommandBuffer cmd, const ComputePipeline& pipeline,
	                                   VkDescriptorSet set) override;
	BackendStatus RecordComputeDispatch(VkCommandBuffer cmd, const ComputePipeline& pipeline, uint32_t x,
	                                    uint32_t y, uint32_t z) override;
	BackendStatus RecordComputeDispatchIndirect(VkCommandBuffer cmd, const ComputePipeline& pipeline,
	                                            VkBuffer buffer, VkDeviceSize offset) override;
	BackendStatus RecordComputeFill(VkCommandBuffer cmd, const ComputePipeline& pipeline, VkDescriptorSet set,
	                                uint32_t elements, uint32_t value) override;
	BackendStatus RecordComputeFillReplay(VkCommandBuffer cmd, const ComputePipeline& pipeline, VkDescriptorSet set,
	                                      uint32_t elements, uint32_t value) override;
	BackendStatus Barrier(VkCommandBuffer cmd, const ImageBarrierDesc& barrier) override;
	BackendStatus Resolve(VkCommandBuffer cmd, VkImage src, VkImage dst) override;
	BackendStatus Copy(VkCommandBuffer cmd, VkImage src, VkImage dst) override;
	BackendStatus Present(VkCommandBuffer cmd) override;

	BrokerResult<HandoffToken> Handoff(const OwnershipToken& token, BackendOwner to_owner,
	                                   const SyncPoint& sync) override;

	CompositePipelineResult CreateCompositePipeline(const CompositePipelineDesc& desc) override;
	void                      DestroyCompositePipeline(CompositePipeline& pipeline) noexcept override;
	BackendStatus             RecordCompositeDraw(VkCommandBuffer cmd, const CompositePipeline& pipeline,
	                                              const CompositeDrawDesc& draw) override;

	ComputePipelineResult CreateComputePipeline(const ComputePipelineDesc& desc) override;
	void                  DestroyComputePipeline(ComputePipeline& pipeline) noexcept override;

private:
	BackendStatus RecordComputeFillImpl(VkCommandBuffer cmd, const ComputePipeline& pipeline, VkDescriptorSet set,
	                                    uint32_t elements, uint32_t value, bool require_pass);
	// Shared one-shot bundle draw: `count` is the vertex (non-indexed) or
	// index (indexed) count; `vertex_offset` is recorded only when indexed.
	BackendStatus RecordGraphicsDrawImpl(const char* op, VkCommandBuffer cmd, const GraphicsPipeline& pipeline,
	                                     VkDescriptorSet set, uint32_t count, uint32_t instance_count,
	                                     uint32_t first, int32_t vertex_offset, uint32_t first_instance,
	                                     bool indexed, bool require_pass);
	[[nodiscard]] BackendStatus RequireDispatch() const noexcept;
	[[nodiscard]] BackendStatus RequireComputeDispatch() const noexcept;
	[[nodiscard]] BackendStatus RequireDrawDispatch() const noexcept;
	void                        ReleasePassTokensLocked() noexcept;

	VkDevice                  device_;
	VulkanDispatch            dispatch_;
	ResourceBroker&           broker_;
	bool                      in_pass_ = false;
	PassId                    pass_id_{};
	std::vector<OwnershipToken> tokens_;
	SyncPoint                 last_sync_point_{};
	std::vector<CompositePipeline> owned_pipelines_;
	std::vector<ComputePipeline>   owned_compute_pipelines_;
	// Pipeline bound by BindComputePipeline/RecordComputeDispatch* in the
	// active pass; consumed by the pipeline-less Dispatch/DispatchIndirect.
	// Cleared on BeginPass/EndPass and when that pipeline is destroyed.
	ComputePipeline bound_compute_pipeline_{};
};

} // namespace Libs::Graphics::NativeBackend
