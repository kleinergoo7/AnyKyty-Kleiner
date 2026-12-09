#pragma once

// Phase 2 composite PoC + Phase 3 compute PoC backend (plan §3.2/§4):
// pass-scoped native backend interface. No runtime hookup: presentation and
// guest compute still run the frozen path until an integrator wires this in
// behind KYTY_NATIVE_BACKEND_COMPOSITE / KYTY_NATIVE_BACKEND_COMPUTE (see
// docs/dev/experimental/COMPOSITE_POC.md, COMPUTE_POC.md).

#include "graphics/native_backend/resourceBroker/commandTemplate.h"
#include "graphics/native_backend/resourceBroker/resourceBroker.h"
#include "graphics/native_backend/resourceBroker/resourceTypes.h"

#include <vulkan/vulkan_core.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Libs::Graphics::NativeBackend {

enum class BackendError : uint8_t {
	Ok = 0,
	InvalidArgument,
	InvalidSpirV,
	MissingDispatch,
	AlreadyInPass,
	NotInPass,
	PipelineInvalid,
	BrokerFailure,
	VulkanFailure,
	NotImplemented,
};
[[nodiscard]] inline const char* ToString(BackendError error) noexcept {
	switch (error) {
		case BackendError::Ok: return "Ok";
		case BackendError::InvalidArgument: return "InvalidArgument";
		case BackendError::InvalidSpirV: return "InvalidSpirV";
		case BackendError::MissingDispatch: return "MissingDispatch";
		case BackendError::AlreadyInPass: return "AlreadyInPass";
		case BackendError::NotInPass: return "NotInPass";
		case BackendError::PipelineInvalid: return "PipelineInvalid";
		case BackendError::BrokerFailure: return "BrokerFailure";
		case BackendError::VulkanFailure: return "VulkanFailure";
		case BackendError::NotImplemented: return "NotImplemented";
	}
	return "UnknownBackendError";
}

struct BackendStatus {
	bool         ok    = false;
	BackendError error = BackendError::Ok;
	VkResult     vk_result = VK_SUCCESS;
	std::string  message;

	[[nodiscard]] explicit operator bool() const noexcept { return ok; }
	[[nodiscard]] static BackendStatus Success() { return BackendStatus{true, BackendError::Ok, VK_SUCCESS, {}}; }
	[[nodiscard]] static BackendStatus Failure(BackendError err, std::string msg, VkResult vk = VK_SUCCESS) {
		return BackendStatus{false, err, vk, std::move(msg)};
	}
};

struct PassDesc {
	PassId                          id{};
	std::vector<UsageDeclaration>   usages;
	// Exclusive owner for write accesses; read-only usages use SharedRead.
	BackendOwner                    write_owner = BackendOwner::Native;
};

struct CompositePipelineDesc {
	VkFormat                        color_format = VK_FORMAT_UNDEFINED;
	std::span<const uint32_t>       vertex_spirv{};
	std::span<const uint32_t>       fragment_spirv{};
	const char*                     vertex_entry   = "main";
	const char*                     fragment_entry = "main";
	VkPipelineCache                 pipeline_cache = VK_NULL_HANDLE;
	uint32_t                        queue_family   = 0;
	std::string                     device_tag;
	std::string                     driver_tag;
	std::string                     feature_set_tag = "composite-baseline";
	uint64_t                        feature_set_version = 1;
};

struct CompositePipeline {
	VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
	VkPipelineLayout      layout     = VK_NULL_HANDLE;
	VkPipeline            pipeline   = VK_NULL_HANDLE;
	TemplateKey           template_key{};

	[[nodiscard]] bool valid() const noexcept {
		return set_layout != VK_NULL_HANDLE && layout != VK_NULL_HANDLE && pipeline != VK_NULL_HANDLE;
	}
};

struct CompositePipelineResult {
	bool                 ok = false;
	CompositePipeline    value{};
	BackendError         error = BackendError::Ok;
	VkResult             vk_result = VK_SUCCESS;
	std::string          message;

	[[nodiscard]] explicit operator bool() const noexcept { return ok; }
};

struct CompositeDrawDesc {
	VkImage       target_image        = VK_NULL_HANDLE;
	VkImageView   target_view         = VK_NULL_HANDLE;
	VkImageLayout target_layout_before = VK_IMAGE_LAYOUT_UNDEFINED;
	VkImageLayout target_layout_after  = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	uint32_t      width               = 0;
	uint32_t      height              = 0;
	VkDescriptorSet descriptor_set    = VK_NULL_HANDLE;
};

// Compute pipeline creation descriptor. An empty `spirv` span selects the
// embedded generalized fill kernel (computeShaders.h: local_size_x=64,
// unbounded std430 storage buffer at set 0 / binding 0, 8-byte push
// constants {uint count; uint value;} at offset 0) exactly as the composite
// descriptor selects the embedded VS/PS; the created layout therefore always
// declares set 0 / binding 0 as a COMPUTE-stage storage buffer plus ONE
// COMPUTE-stage push-constant range, and any caller SPIR-V must use that
// interface. The push_* fields describe that single range (defaults are the
// embedded kernel's interface and the only values CreateComputePipeline
// accepts); they are hashed explicitly into the TemplateKey binding schema
// so a push-schema change forces a rebuild. `device_tag`/`driver_tag`/
// `feature_set_tag`(+version) and `queue_family` are carried into the
// TemplateKey verbatim (stamps whose change forces a rebuild, §3.4).
struct ComputePipelineDesc {
	std::span<const uint32_t> spirv{};
	const char*               entry                = "main";
	VkPipelineCache           pipeline_cache       = VK_NULL_HANDLE;
	uint32_t                  queue_family         = 0;
	VkShaderStageFlags        push_constant_stage  = VK_SHADER_STAGE_COMPUTE_BIT;
	uint32_t                  push_constant_offset = 0;
	uint32_t                  push_constant_size   = 8;
	std::string               device_tag;
	std::string               driver_tag;
	std::string               feature_set_tag      = "compute-baseline";
	uint64_t                  feature_set_version  = 1;
};

// Push-constant block for the embedded generalized fill kernel (and the
// interface every compute pipeline layout created here declares): `count`
// dwords are filled with `value`. One workgroup covers 64 dwords.
struct ComputeFillPushConstants {
	uint32_t count = 0;
	uint32_t value = 0;
};
inline constexpr uint32_t kComputeFillLocalSizeX      = 64;
inline constexpr uint32_t kComputeFillPushConstantSize = static_cast<uint32_t>(sizeof(ComputeFillPushConstants));
[[nodiscard]] constexpr uint32_t ComputeFillGroupCount(uint32_t elements) noexcept {
	return elements == 0 ? 0 : (elements - 1) / kComputeFillLocalSizeX + 1;
}

// Task-named ComputePipelineHandle{layout,pipeline,template_key}; `set_layout`
// is carried alongside (as in CompositePipeline) because the layout owns it.
struct ComputePipeline {
	VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
	VkPipelineLayout      layout     = VK_NULL_HANDLE;
	VkPipeline            pipeline   = VK_NULL_HANDLE;
	TemplateKey           template_key{};

	[[nodiscard]] bool valid() const noexcept {
		return set_layout != VK_NULL_HANDLE && layout != VK_NULL_HANDLE && pipeline != VK_NULL_HANDLE;
	}
};

struct ComputePipelineResult {
	bool              ok = false;
	ComputePipeline   value{};
	BackendError      error = BackendError::Ok;
	VkResult          vk_result = VK_SUCCESS;
	std::string       message;

	[[nodiscard]] explicit operator bool() const noexcept { return ok; }
};

struct ImageBarrierDesc {
	VkImage         image = VK_NULL_HANDLE;
	VkImageLayout   old_layout = VK_IMAGE_LAYOUT_UNDEFINED;
	VkImageLayout   new_layout = VK_IMAGE_LAYOUT_UNDEFINED;
	VkPipelineStageFlags src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
	VkPipelineStageFlags dst_stage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
	VkAccessFlags   src_access = 0;
	VkAccessFlags   dst_access = 0;
};

struct DrawDesc {
	uint32_t vertex_count   = 0;
	uint32_t instance_count = 1;
	uint32_t first_vertex   = 0;
	uint32_t first_instance = 0;
};

class INativeBackend {
public:
	virtual ~INativeBackend() = default;
	INativeBackend(const INativeBackend&) = delete;
	INativeBackend& operator=(const INativeBackend&) = delete;

	// §3.2 pass-scoped operations. BeginPass declares usages and acquires
	// broker tokens; EndPass releases them and mints the handoff SyncPoint.
	virtual BackendStatus BeginPass(const PassDesc& desc) = 0;
	virtual BackendStatus EndPass() = 0;
	[[nodiscard]] virtual bool InPass() const noexcept = 0;
	// Valid after a successful EndPass: abstract broker timeline point the
	// submitter must map onto a real timeline-semaphore signal (follow-up).
	[[nodiscard]] virtual SyncPoint LastSyncPoint() const noexcept = 0;

	virtual BackendStatus BindPipeline(VkCommandBuffer cmd, const CompositePipeline& pipeline) = 0;
	virtual BackendStatus BindResources(VkCommandBuffer cmd, const CompositePipeline& pipeline,
	                                    VkDescriptorSet set) = 0;
	virtual BackendStatus PushConstants(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stage,
	                                    uint32_t offset, std::span<const uint8_t> data) = 0;
	virtual BackendStatus Draw(VkCommandBuffer cmd, const DrawDesc& draw) = 0;
	virtual BackendStatus DrawIndirect(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset, uint32_t count,
	                                   uint32_t stride) = 0;
	// Compute recording (real, Phase 3 PoC): Dispatch/DispatchIndirect dispatch
	// the compute pipeline most recently bound with BindComputePipeline in this
	// pass, re-recording vkCmdBindPipeline(COMPUTE) immediately before
	// vkCmdDispatch/vkCmdDispatchIndirect. All inputs are validated before
	// anything is recorded; with no pipeline bound they fail PipelineInvalid
	// (never NotImplemented, never a fabricated success). Prefer the one-shot
	// RecordComputeDispatch* forms, which take the pipeline explicitly and
	// validate buffer/dimensions before the bind is recorded.
	virtual BackendStatus Dispatch(VkCommandBuffer cmd, uint32_t x, uint32_t y, uint32_t z) = 0;
	virtual BackendStatus DispatchIndirect(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset) = 0;
	virtual BackendStatus BindComputePipeline(VkCommandBuffer cmd, const ComputePipeline& pipeline) = 0;
	virtual BackendStatus BindComputeResources(VkCommandBuffer cmd, const ComputePipeline& pipeline,
	                                           VkDescriptorSet set) = 0;
	virtual BackendStatus RecordComputeDispatch(VkCommandBuffer cmd, const ComputePipeline& pipeline, uint32_t x,
	                                            uint32_t y, uint32_t z) = 0;
	virtual BackendStatus RecordComputeDispatchIndirect(VkCommandBuffer cmd, const ComputePipeline& pipeline,
	                                                    VkBuffer buffer, VkDeviceSize offset) = 0;
	// One-shot generalized fill for the embedded kernel interface: validates
	// pass/cmd/pipeline/set/elements (elements==0 is InvalidArgument and
	// records nothing) before recording anything, then binds the pipeline
	// (COMPUTE), binds `set` at set 0, pushes {elements, value} (8 bytes,
	// COMPUTE stage, offset 0) and dispatches
	// (ceil(elements/64), 1, 1) groups. Also remembers the pipeline as bound
	// for later pipeline-less Dispatch* calls, like RecordComputeDispatch*.
	virtual BackendStatus RecordComputeFill(VkCommandBuffer cmd, const ComputePipeline& pipeline,
	                                        VkDescriptorSet set, uint32_t elements, uint32_t value) = 0;
	// Stream-replay variant: pass was begun/ended at record time; replay must
	// not re-check pass state. All other validation identical.
	virtual BackendStatus RecordComputeFillReplay(VkCommandBuffer cmd, const ComputePipeline& pipeline,
	                                              VkDescriptorSet set, uint32_t elements, uint32_t value) = 0;
	virtual BackendStatus Barrier(VkCommandBuffer cmd, const ImageBarrierDesc& barrier) = 0;
	virtual BackendStatus Resolve(VkCommandBuffer cmd, VkImage src, VkImage dst) = 0;
	virtual BackendStatus Copy(VkCommandBuffer cmd, VkImage src, VkImage dst) = 0;
	virtual BackendStatus Present(VkCommandBuffer cmd) = 0;

	virtual BrokerResult<HandoffToken> Handoff(const OwnershipToken& token, BackendOwner to_owner,
	                                           const SyncPoint& sync) = 0;

	// Composite PoC: create/reuse the fullscreen-triangle pipeline and record
	// one composite draw (entry barrier, dynamic rendering, draw 3, exit barrier).
	virtual CompositePipelineResult CreateCompositePipeline(const CompositePipelineDesc& desc) = 0;
	virtual void                      DestroyCompositePipeline(CompositePipeline& pipeline) noexcept = 0;
	virtual BackendStatus             RecordCompositeDraw(VkCommandBuffer cmd, const CompositePipeline& pipeline,
	                                                      const CompositeDrawDesc& draw) = 0;

	// Compute PoC: create/reuse a compute pipeline (set 0/binding 0 storage
	// buffer layout + one COMPUTE stage) from caller SPIR-V, or the embedded
	// default kernel when `desc.spirv` is empty. Same injected-dispatch and
	// cleanup-on-failure discipline as CreateCompositePipeline.
	virtual ComputePipelineResult CreateComputePipeline(const ComputePipelineDesc& desc) = 0;
	virtual void                  DestroyComputePipeline(ComputePipeline& pipeline) noexcept = 0;

protected:
	INativeBackend() = default;
};

// Pure helpers (no Vulkan dispatch touched; unit-testable without a GPU).
[[nodiscard]] uint64_t    HashWords(std::span<const uint32_t> words) noexcept;
[[nodiscard]] bool        SpirVWordsValid(std::span<const uint32_t> words) noexcept;
[[nodiscard]] TemplateKey MakeCompositeTemplateKey(const CompositePipelineDesc& desc);
[[nodiscard]] bool        CompositeEnvValueEnabled(const char* value) noexcept;
[[nodiscard]] bool        CompositeEnabledFromEnv() noexcept;
// Compute analogue: resolved SPIR-V (empty span -> embedded default kernel,
// hashed identically to passing the embedded words explicitly), entry point,
// storage-buffer binding schema plus the explicit push-constant schema
// (stage/offset/size from the desc, hashed into binding_schema_hash),
// queue family and device/driver/feature tags.
[[nodiscard]] TemplateKey MakeComputeTemplateKey(const ComputePipelineDesc& desc);
[[nodiscard]] bool        ComputeEnvValueEnabled(const char* value) noexcept;
[[nodiscard]] bool        ComputeEnabledFromEnv() noexcept;

} // namespace Libs::Graphics::NativeBackend
