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

// Caller-created graphics pipeline bundle (adopted, NOT backend-owned).
// Guest pipelines live in PipelineCache::Pipeline
// (core/kyty/graphics/host_gpu/renderer/pipeline/pipelineCache.h:575:
// vk::PipelineLayout + vk::Pipeline + vk::DescriptorSetLayout, owned and
// destroyed by the cache). The backend therefore never creates or destroys
// these handles: AdoptGraphicsPipeline wraps caller handles verbatim plus
// the caller-computed template hashes (the backend cannot recompute guest
// pipeline state; the cache/PipelineKey hash is the source of truth) and
// the per-draw dynamic viewport/scissor the recording ops will set.
// `color_format` is carried for integrator/template checks only: the draw
// ops record into an already-begun render pass/dynamic-rendering scope, so
// no format is needed to record. A bundle with a zero-extent viewport or
// scissor is adoptable but its draw ops reject it (InvalidArgument) until
// the integrator re-adopts with a real extent (adoption is a cheap,
// non-registering struct copy; per-draw viewport changes re-adopt).
struct GraphicsPipelineDesc {
	VkPipeline           pipeline    = VK_NULL_HANDLE;
	VkPipelineLayout     layout      = VK_NULL_HANDLE;
	VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
	VkFormat             color_format = VK_FORMAT_UNDEFINED;
	VkViewport           viewport{};
	VkRect2D             scissor{};
	// Caller-supplied template hashes, carried verbatim into the
	// TemplateKey (see MakeGraphicsTemplateKey). pipeline_state_hash must
	// be nonzero, else adopted templates would silently collide.
	uint64_t             pass_signature_hash   = 0;
	uint64_t             pipeline_state_hash   = 0;
	uint64_t             binding_schema_hash   = 0;
	uint64_t             barrier_pattern_hash  = 0;
	std::string          descriptor_layout_tag;
	uint32_t             queue_family          = 0;
	std::string          device_tag;
	std::string          driver_tag;
	std::string          feature_set_tag       = "guest-adopted";
	uint64_t             feature_set_version   = 1;
};

// Adopted handle bundle. `owned` is always false: every handle stays owned
// by the caller (PipelineCache), ReleaseGraphicsPipeline destroys nothing,
// and the VulkanBackend destructor never touches adopted bundles (they are
// not registered anywhere). `set_layout` is informational (the recorded
// bind uses `layout`); validity requires only pipeline+layout.
struct GraphicsPipeline {
	VkPipeline           pipeline    = VK_NULL_HANDLE;
	VkPipelineLayout     layout      = VK_NULL_HANDLE;
	VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
	VkFormat             color_format = VK_FORMAT_UNDEFINED;
	VkViewport           viewport{};
	VkRect2D             scissor{};
	TemplateKey          template_key{};
	bool                 owned = false;

	[[nodiscard]] bool valid() const noexcept {
		return pipeline != VK_NULL_HANDLE && layout != VK_NULL_HANDLE;
	}
};

struct GraphicsPipelineResult {
	bool               ok = false;
	GraphicsPipeline   value{};
	BackendError       error = BackendError::Ok;
	VkResult           vk_result = VK_SUCCESS;
	std::string        message;

	[[nodiscard]] explicit operator bool() const noexcept { return ok; }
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
	// Graphics draw recording for adopted caller-created pipelines (real,
	// this workstream). BindGraphicsPipeline/BindGraphicsResources are the
	// GraphicsPipeline-bundle analogues of BindPipeline/BindResources
	// (which stay CompositePipeline-specific for the composite PoC). The
	// bundle Draw/DrawIndexed one-shots take the pipeline bundle plus the
	// caller-prepared descriptor set 0 (the PreparedBindings equivalent:
	// the integrator builds/commits the VkDescriptorSet with the frozen
	// path's machinery and hands it over), validate pass/cmd/pipeline/set/
	// counts/viewport-scissor/dispatch BEFORE recording anything, then
	// record bind(GRAPHICS)+bind-set0+viewport+scissor+draw in that order.
	// The legacy pipeline-less Draw(cmd, DrawDesc) above is unchanged (it
	// records vkCmdDraw only, for an already-bound pipeline). The *Replay
	// variants are the stream-replay twins (RecordComputeFillReplay
	// precedent): identical validation/recording except the pass check is
	// skipped, because in stream mode the pass was begun/ended at record
	// time and replay must not re-require it.
	virtual BackendStatus BindGraphicsPipeline(VkCommandBuffer cmd, const GraphicsPipeline& pipeline) = 0;
	virtual BackendStatus BindGraphicsResources(VkCommandBuffer cmd, const GraphicsPipeline& pipeline,
	                                            VkDescriptorSet set) = 0;
	virtual BackendStatus Draw(VkCommandBuffer cmd, const GraphicsPipeline& pipeline, VkDescriptorSet set,
	                           uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
	                           uint32_t first_instance) = 0;
	virtual BackendStatus DrawIndexed(VkCommandBuffer cmd, const GraphicsPipeline& pipeline, VkDescriptorSet set,
	                                  uint32_t index_count, uint32_t instance_count, uint32_t first_index,
	                                  int32_t vertex_offset, uint32_t first_instance) = 0;
	virtual BackendStatus DrawReplay(VkCommandBuffer cmd, const GraphicsPipeline& pipeline, VkDescriptorSet set,
	                                 uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
	                                 uint32_t first_instance) = 0;
	virtual BackendStatus DrawIndexedReplay(VkCommandBuffer cmd, const GraphicsPipeline& pipeline,
	                                        VkDescriptorSet set, uint32_t index_count, uint32_t instance_count,
	                                        uint32_t first_index, int32_t vertex_offset,
	                                        uint32_t first_instance) = 0;
	// Bound-pipeline replay (CP hookup v1): binds the adopted pipeline and
	// draws, nothing else. Descriptors/viewport/scissor are owned by the
	// frozen preparation that already recorded them; pass state is not
	// re-required (stream replay). Inputs are POD so the whole call is
	// trivially copyable into a CommandStream record. When a TemplateStore
	// is configured, a concrete template registered for this (backend-owned)
	// pipeline is re-validated against the broker at this host record time
	// (registry truth only: generation/owner-from-pass are not re-checked);
	// pipelines with no stored concrete template keep the old behavior.
	virtual BackendStatus DrawBoundReplay(VkCommandBuffer cmd, VkPipeline pipeline, VkPipelineLayout layout,
	                                      uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
	                                      uint32_t first_instance) = 0;
	// Indexed bound replay: same contract, draws with the index buffer the
	// caller already bound (type/offset are frozen-owned dynamic state).
	virtual BackendStatus DrawIndexedBoundReplay(VkCommandBuffer cmd, VkPipeline pipeline, VkPipelineLayout layout,
	                                             uint32_t index_count, uint32_t instance_count, uint32_t first_index,
	                                             int32_t vertex_offset, uint32_t first_instance) = 0;
	// Wrap caller-owned handles without ownership (no registration, no
	// destroy, no dispatch/device requirement): validates pipeline+layout
	// and a nonzero caller pipeline_state_hash, carries the template key
	// from MakeGraphicsTemplateKey. ReleaseGraphicsPipeline zeroes the
	// bundle and destroys nothing; PipelineCache lifetime rules apply.
	virtual GraphicsPipelineResult AdoptGraphicsPipeline(const GraphicsPipelineDesc& desc) = 0;
	virtual void                   ReleaseGraphicsPipeline(GraphicsPipeline& pipeline) noexcept = 0;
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
	// not re-check pass state. All other validation identical. Template
	// validation (when a TemplateStore is configured on VulkanBackend) runs
	// in RecordComputeFill at host record time only, never here: the stream
	// record is trusted because validation already happened before it was
	// captured (see docs/dev/experimental/TEMPLATE_WIRING.md).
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
[[nodiscard]] bool        DrawEnabledFromEnv() noexcept;
// Compute analogue: resolved SPIR-V (empty span -> embedded default kernel,
// hashed identically to passing the embedded words explicitly), entry point,
// storage-buffer binding schema plus the explicit push-constant schema
// (stage/offset/size from the desc, hashed into binding_schema_hash),
// queue family and device/driver/feature tags.
[[nodiscard]] TemplateKey MakeComputeTemplateKey(const ComputePipelineDesc& desc);
[[nodiscard]] bool        ComputeEnvValueEnabled(const char* value) noexcept;
[[nodiscard]] bool        ComputeEnabledFromEnv() noexcept;
// Adopted-graphics analogue: caller hashes/tags carried verbatim (a zero
// pass_signature_hash resolves to a fixed adopted-graphics stamp, hashed
// identically every time; all other fields are copied as supplied).
[[nodiscard]] TemplateKey MakeGraphicsTemplateKey(const GraphicsPipelineDesc& desc);

// --- Template binding requirements (Workstream TPL) -----------------------
// Expected set-0/binding-0 requirements for the two backend-owned pipeline
// kinds. BindingRequirement has no stage field (stages live in the key's
// binding_schema_hash and in UsageDeclaration), so the stage each helper
// assumes is exposed as a constant alongside: pass usages for the binding
// must be declared at that stage for record-time validation to find them.
//   Composite: combined sampled image, FRAGMENT stage, AccessMode::Read,
//              required_owner SharedRead (BeginPass read-acquires it).
//   Compute:   storage buffer, COMPUTE stage, AccessMode::ReadWrite,
//              required_owner Native (the fill's exclusive owner).
// `expected_handle` defaults to invalid = schema-only template (no concrete
// resource pinned). A concrete handle (from a validated pass/record) pins
// backing_id+generation; the caller seeding one must also set format_tag to
// the backing resource's format (the descriptor-kind tag here is a schema
// tag, not a resource format). Offset is 0 and view_id is 0 (no view) for
// both embedded layouts.
inline constexpr PipelineStageAbstract kCompositeBindingStage = PipelineStageAbstract::FragmentShader;
inline constexpr PipelineStageAbstract kComputeBindingStage   = PipelineStageAbstract::ComputeShader;
inline constexpr const char*           kCompositeBindingName  = "set0.binding0.sampled_image";
inline constexpr const char*           kComputeBindingName    = "set0.binding0.storage_buffer";
[[nodiscard]] BindingRequirement MakeCompositeBindingRequirement(
    const CompositePipelineDesc& desc, ResourceHandle expected_handle = {}) noexcept;
[[nodiscard]] BindingRequirement MakeComputeBindingRequirement(const ComputePipelineDesc& desc,
                                                               ResourceHandle expected_handle = {}) noexcept;
// Full templates: key from Make*TemplateKey(desc), template_version 1, the
// single set0/binding0 requirement above.
[[nodiscard]] CommandTemplate MakeCompositeCommandTemplate(const CompositePipelineDesc& desc,
                                                           ResourceHandle expected_handle = {});
[[nodiscard]] CommandTemplate MakeComputeCommandTemplate(const ComputePipelineDesc& desc,
                                                         ResourceHandle expected_handle = {});

} // namespace Libs::Graphics::NativeBackend
