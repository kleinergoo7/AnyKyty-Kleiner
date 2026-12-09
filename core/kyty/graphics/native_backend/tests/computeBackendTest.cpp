// GPU-free unit tests for the Phase 3 native-compute backend PoC.
// A recording fake dispatch table stands in for the Vulkan loader/device:
// every check exercises input validation, broker ownership around a pass,
// template-key stability, cleanup-on-failure, or the exact recorded
// bind/dispatch call sequence, without ever touching a real driver.
//
// Guarded by NATIVE_BACKEND_COMPUTE_BACKEND_TEST_MAIN for the same reason as
// backendTest.cpp: core/kyty/CMakeLists.txt globs graphics/**/*.cpp into
// kyty_gpu, and without the guard this TU would add a second main().
//
// Wiring needed (integrator, tests/CMakeLists.txt is not edited here): add a
// `native_backend_compute_backend_tests` target mirroring the backend one in
// COMPOSITE_POC.md §4 (this TU + nativeBackend.cpp + vulkanBackend.cpp +
// resourceBroker.cpp + commandTemplate.cpp, NATIVE_BACKEND_COMPUTE_BACKEND_TEST_MAIN=1).
// NOTE: tests/backendTest.cpp lines 209-215 still assert Dispatch/
// DispatchIndirect == NotImplemented; that expectation is superseded by this
// file (Dispatch now fails PipelineInvalid/InvalidArgument/MissingDispatch
// before recording, or records for real) and must be updated by its owner.

#include "graphics/native_backend/backend/computeShaders.h"
#include "graphics/native_backend/backend/vulkanBackend.h"

#ifdef NATIVE_BACKEND_COMPUTE_BACKEND_TEST_MAIN

#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using namespace Libs::Graphics::NativeBackend;

int g_checks   = 0;
int g_failures = 0;

void Check(bool condition, const char* what) {
	g_checks += 1;
	if (!condition) {
		g_failures += 1;
		std::fprintf(stderr, "native_backend_compute_backend: FAIL: %s\n", what);
	}
}

// ---------------------------------------------------------------------------
// Recording fake Vulkan dispatch (compute entry points only; never a driver).
// ---------------------------------------------------------------------------

enum class FailStage { None, SetLayout, PipelineLayout, ShaderModule, ComputePipeline };

using VkDeviceSizedHandle = void*;

struct FakeVk {
	FailStage     fail = FailStage::None;
	uintptr_t     next = 0x9000;
	int           sequence = 0;
	int           create_set_layout = 0, destroy_set_layout = 0;
	int           create_layout = 0, destroy_layout = 0;
	int           create_module = 0, destroy_module = 0;
	int           create_compute = 0, destroy_pipeline = 0;
	int           bind_pipeline = 0, bind_sets = 0, dispatch = 0, dispatch_indirect = 0, push_constants = 0;
	VkPipelineBindPoint last_bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS;
	VkPipelineBindPoint last_bind_sets_point = VK_PIPELINE_BIND_POINT_GRAPHICS;
	VkPipeline    bound_pipeline = VK_NULL_HANDLE;
	VkPipeline    created_pipeline = VK_NULL_HANDLE;
	VkPipelineCache last_cache = VK_NULL_HANDLE;
	uint32_t      last_stage_count = 0;
	VkShaderStageFlagBits last_stage = VkShaderStageFlagBits(0);
	std::array<uint32_t, 3> last_dims{};
	VkBuffer      last_indirect_buffer = VK_NULL_HANDLE;
	VkDeviceSize  last_indirect_offset = 0;
	int           bind_seq = -1, dispatch_seq = -1, indirect_seq = -1, bind_sets_seq = -1, push_seq = -1;
	uint32_t      last_layout_push_count = 0, last_layout_push_offset = 0xFFFFFFFFu, last_layout_push_size = 0;
	VkShaderStageFlags last_layout_push_stage = 0;
	VkPipelineLayout last_push_layout = VK_NULL_HANDLE;
	VkShaderStageFlags last_push_stage = 0;
	uint32_t      last_push_offset = 0xFFFFFFFFu, last_push_size = 0, last_push_count = 0, last_push_value = 0;

	[[nodiscard]] int recorded_calls() const {
		return bind_pipeline + bind_sets + dispatch + dispatch_indirect + push_constants;
	}
	VkDeviceSizedHandle NextHandle() { return reinterpret_cast<VkDeviceSizedHandle>(static_cast<uintptr_t>(next += 0x1000)); }
};

FakeVk g_fake;

VkResult FakeCreateSetLayout(VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*,
                             VkDescriptorSetLayout* out) {
	g_fake.create_set_layout += 1;
	if (g_fake.fail == FailStage::SetLayout) return VK_ERROR_INITIALIZATION_FAILED;
	*out = reinterpret_cast<VkDescriptorSetLayout>(g_fake.NextHandle());
	return VK_SUCCESS;
}
void FakeDestroySetLayout(VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks*) { g_fake.destroy_set_layout += 1; }
VkResult FakeCreateLayout(VkDevice, const VkPipelineLayoutCreateInfo* infos, const VkAllocationCallbacks*,
                          VkPipelineLayout* out) {
	g_fake.create_layout += 1;
	g_fake.last_layout_push_count = infos != nullptr ? infos->pushConstantRangeCount : 0;
	if (infos != nullptr && infos->pushConstantRangeCount > 0 && infos->pPushConstantRanges != nullptr) {
		g_fake.last_layout_push_stage = infos->pPushConstantRanges[0].stageFlags;
		g_fake.last_layout_push_offset = infos->pPushConstantRanges[0].offset;
		g_fake.last_layout_push_size = infos->pPushConstantRanges[0].size;
	}
	if (g_fake.fail == FailStage::PipelineLayout) return VK_ERROR_INITIALIZATION_FAILED;
	*out = reinterpret_cast<VkPipelineLayout>(g_fake.NextHandle());
	return VK_SUCCESS;
}
void FakeDestroyLayout(VkDevice, VkPipelineLayout, const VkAllocationCallbacks*) { g_fake.destroy_layout += 1; }
VkResult FakeCreateModule(VkDevice, const VkShaderModuleCreateInfo*, const VkAllocationCallbacks*, VkShaderModule* out) {
	g_fake.create_module += 1;
	if (g_fake.fail == FailStage::ShaderModule) return VK_ERROR_INITIALIZATION_FAILED;
	*out = reinterpret_cast<VkShaderModule>(g_fake.NextHandle());
	return VK_SUCCESS;
}
void FakeDestroyModule(VkDevice, VkShaderModule, const VkAllocationCallbacks*) { g_fake.destroy_module += 1; }
VkResult FakeCreateCompute(VkDevice, VkPipelineCache cache, uint32_t count,
                           const VkComputePipelineCreateInfo* infos, const VkAllocationCallbacks*, VkPipeline* out) {
	g_fake.create_compute += 1;
	g_fake.last_cache = cache;
	g_fake.last_stage_count = count;
	g_fake.last_stage = infos != nullptr ? infos[0].stage.stage : VkShaderStageFlagBits(0);
	if (g_fake.fail == FailStage::ComputePipeline) return VK_ERROR_INITIALIZATION_FAILED;
	*out = reinterpret_cast<VkPipeline>(g_fake.NextHandle());
	g_fake.created_pipeline = *out;
	return VK_SUCCESS;
}
void FakeDestroyPipeline(VkDevice, VkPipeline, const VkAllocationCallbacks*) { g_fake.destroy_pipeline += 1; }
void FakeBindPipeline(VkCommandBuffer, VkPipelineBindPoint point, VkPipeline pipeline) {
	g_fake.bind_pipeline += 1;
	g_fake.bind_seq = ++g_fake.sequence;
	g_fake.last_bind_point = point;
	g_fake.bound_pipeline = pipeline;
}
void FakeBindSets(VkCommandBuffer, VkPipelineBindPoint point, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet*,
                  uint32_t, const uint32_t*) {
	g_fake.bind_sets += 1;
	g_fake.bind_sets_seq = ++g_fake.sequence;
	g_fake.last_bind_sets_point = point;
}
void FakePushConstants(VkCommandBuffer, VkPipelineLayout layout, VkShaderStageFlags stage, uint32_t offset,
                       uint32_t size, const void* values) {
	g_fake.push_constants += 1;
	g_fake.push_seq = ++g_fake.sequence;
	g_fake.last_push_layout = layout;
	g_fake.last_push_stage = stage;
	g_fake.last_push_offset = offset;
	g_fake.last_push_size = size;
	g_fake.last_push_count = 0;
	g_fake.last_push_value = 0;
	if (values != nullptr && size >= 8) {
		const uint32_t* words = static_cast<const uint32_t*>(values);
		g_fake.last_push_count = words[0];
		g_fake.last_push_value = words[1];
	}
}
void FakeDispatch(VkCommandBuffer, uint32_t x, uint32_t y, uint32_t z) {
	g_fake.dispatch += 1;
	g_fake.dispatch_seq = ++g_fake.sequence;
	g_fake.last_dims = {x, y, z};
}
void FakeDispatchIndirect(VkCommandBuffer, VkBuffer buffer, VkDeviceSize offset) {
	g_fake.dispatch_indirect += 1;
	g_fake.indirect_seq = ++g_fake.sequence;
	g_fake.last_indirect_buffer = buffer;
	g_fake.last_indirect_offset = offset;
}
void FakeNoop() {}

template <typename T>
T AsFakePtr() {
	// Filler for graphics-only slots in the "graphics-complete" table below;
	// these are only null-checked by VulkanDispatch::complete(), never called.
	return reinterpret_cast<T>(reinterpret_cast<uintptr_t>(&FakeNoop));
}

VulkanDispatch FakeComputeDispatch() {
	VulkanDispatch d;
	d.create_shader_module = &FakeCreateModule;
	d.destroy_shader_module = &FakeDestroyModule;
	d.create_descriptor_set_layout = &FakeCreateSetLayout;
	d.destroy_descriptor_set_layout = &FakeDestroySetLayout;
	d.create_pipeline_layout = &FakeCreateLayout;
	d.destroy_pipeline_layout = &FakeDestroyLayout;
	d.create_compute_pipelines = &FakeCreateCompute;
	d.destroy_pipeline = &FakeDestroyPipeline;
	d.cmd_bind_pipeline = &FakeBindPipeline;
	d.cmd_bind_descriptor_sets = &FakeBindSets;
	d.cmd_push_constants = &FakePushConstants;
	d.cmd_dispatch = &FakeDispatch;
	d.cmd_dispatch_indirect = &FakeDispatchIndirect;
	return d;
}

VulkanDispatch GraphicsOnlyDispatch() {
	VulkanDispatch d = FakeComputeDispatch();
	d.create_compute_pipelines = nullptr;
	d.cmd_dispatch = nullptr;
	d.cmd_dispatch_indirect = nullptr;
	d.create_graphics_pipelines = AsFakePtr<PFN_vkCreateGraphicsPipelines>();
	d.cmd_set_viewport = AsFakePtr<PFN_vkCmdSetViewport>();
	d.cmd_set_scissor = AsFakePtr<PFN_vkCmdSetScissor>();
	d.cmd_draw = AsFakePtr<PFN_vkCmdDraw>();
	d.cmd_push_constants = AsFakePtr<PFN_vkCmdPushConstants>();
	d.cmd_pipeline_barrier = AsFakePtr<PFN_vkCmdPipelineBarrier>();
	d.cmd_begin_rendering = AsFakePtr<PFN_vkCmdBeginRendering>();
	d.cmd_end_rendering = AsFakePtr<PFN_vkCmdEndRendering>();
	return d;
}

// ---------------------------------------------------------------------------
// Broker fakes (mirrors backendTest.cpp).
// ---------------------------------------------------------------------------

class FakeBackingStore final : public IResourceBackingStore {
public:
	std::unordered_map<uint64_t, BackingResourceInfo> resources;
	[[nodiscard]] std::optional<BackingResourceInfo> QueryResource(uint64_t backing_id) const override {
		const auto it = resources.find(backing_id);
		if (it == resources.end()) return std::nullopt;
		return it->second;
	}
	void Add(BackingResourceInfo info) { resources[info.backing_id] = std::move(info); }
};

BackingResourceInfo MakeInfo(uint64_t id, const char* name, ResourceKind kind, const char* format) {
	BackingResourceInfo info;
	info.backing_id = id;
	info.name = name;
	info.kind = kind;
	info.size_bytes = 4096;
	info.format_tag = format;
	return info;
}

ComputePipelineDesc BaseDesc() {
	ComputePipelineDesc desc;
	desc.device_tag = "device-uuid-A";
	desc.driver_tag = "driver-1";
	return desc;
}

VkDevice FakeDevice() { return reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x1000)); }
VkCommandBuffer FakeCmd() { return reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x2000)); }
VkBuffer FakeBuffer() { return reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(0x3000)); }
VkDescriptorSet FakeSet() { return reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(0x5000)); }
VkPipelineCache FakeCache() { return reinterpret_cast<VkPipelineCache>(static_cast<uintptr_t>(0x6000)); }

ComputePipeline FakePipeline() {
	ComputePipeline pipeline;
	pipeline.set_layout = reinterpret_cast<VkDescriptorSetLayout>(static_cast<uintptr_t>(0x6000));
	pipeline.layout = reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(0x7000));
	pipeline.pipeline = reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(0x8000));
	return pipeline;
}

bool PipeFailsWith(const ComputePipelineResult& result, BackendError error) {
	return !result.ok && result.error == error && !result.value.valid();
}

} // namespace

int main() {
	// Embedded SPIR-V validity.
	Check(SpirVWordsValid(std::span<const uint32_t>(kComputeFillSpirV, kComputeFillSpirVCount)),
	      "embedded compute SPIR-V has valid header");
	Check(kComputeFillSpirVCount > 5, "embedded compute SPIR-V non-trivial size");
	Check(kComputeFillSpirVCount == 253, "generalized embedded compute SPIR-V word count (253, glslang-verified)");
	Check(ComputeFillGroupCount(0) == 0 && ComputeFillGroupCount(1) == 1 &&
	              ComputeFillGroupCount(kComputeFillLocalSizeX) == 1 &&
	              ComputeFillGroupCount(kComputeFillLocalSizeX + 1) == 2 &&
	              kComputeFillPushConstantSize == 8,
	      "ComputeFillGroupCount math (0->0, 1->1, 64->1, 65->2) and 8-byte push block");
	Check(HashWords(std::span<const uint32_t>(kComputeFillSpirV, kComputeFillSpirVCount)) !=
	              HashWords(std::span<const uint32_t>(kCompositeVertexSpirV, kCompositeVertexSpirVCount)),
	      "embedded compute SPIR-V differs from composite vertex SPIR-V");
	Check(HashWords(std::span<const uint32_t>(kComputeFillSpirV, kComputeFillSpirVCount)) ==
	              HashWords(std::span<const uint32_t>(kComputeFillSpirV, kComputeFillSpirVCount)),
	      "compute SPIR-V hash stable");
	Check(!SpirVWordsValid({}), "empty compute SPIR-V rejected by header check");
	Check(!SpirVWordsValid(std::array<uint32_t, 5>{0xdeadbeefu, 0, 0, 0, 0}), "bad-magic compute SPIR-V rejected");

	Check(!ComputeEnvValueEnabled(nullptr) && !ComputeEnvValueEnabled("") &&
	              !ComputeEnvValueEnabled("0") && ComputeEnvValueEnabled("1"),
	      "compute env gate default off, nonzero enables");

	// Template key: stability and sensitivity (resolved-SPIR-V hashing).
	{
		const TemplateKey a = MakeComputeTemplateKey(BaseDesc());
		Check(a == MakeComputeTemplateKey(BaseDesc()), "compute template key stable for identical desc");
		ComputePipelineDesc with_words = BaseDesc();
		with_words.spirv = std::span<const uint32_t>(kComputeFillSpirV, kComputeFillSpirVCount);
		Check(MakeComputeTemplateKey(with_words).pipeline_state_hash == a.pipeline_state_hash &&
		              MakeComputeTemplateKey(with_words) == a,
		      "empty SPIR-V span (embedded default) hashes identically to explicit embedded words");
		ComputePipelineDesc changed = BaseDesc();
		changed.entry = "cs_main";
		Check(MakeComputeTemplateKey(changed).pipeline_state_hash != a.pipeline_state_hash,
		      "compute template key reacts to entry point");
		changed = BaseDesc();
		changed.device_tag = "device-uuid-B";
		const TemplateKey device_changed = MakeComputeTemplateKey(changed);
		Check(device_changed.pipeline_state_hash == a.pipeline_state_hash && device_changed.device_tag != a.device_tag,
		      "device tag is a key field, not hashed into pipeline state");
		changed = BaseDesc();
		changed.queue_family = 2;
		Check(MakeComputeTemplateKey(changed).queue_family == 2 &&
		              MakeComputeTemplateKey(changed).pipeline_state_hash == a.pipeline_state_hash,
		      "queue family carried in key, not hashed into pipeline state");
		changed = BaseDesc();
		changed.feature_set_version += 1;
		Check(MakeComputeTemplateKey(changed).feature_set_version == a.feature_set_version + 1,
		      "compute feature-set version carried in key");
		std::vector<uint32_t> mutated(kComputeFillSpirV, kComputeFillSpirV + kComputeFillSpirVCount);
		mutated.back() ^= 0x1u;
		changed = BaseDesc();
		changed.spirv = mutated;
		Check(MakeComputeTemplateKey(changed).pipeline_state_hash != a.pipeline_state_hash,
		      "compute template key reacts to SPIR-V words");
		changed = BaseDesc();
		changed.push_constant_size = 16;
		const TemplateKey push_size_changed = MakeComputeTemplateKey(changed);
		Check(push_size_changed != a && push_size_changed.binding_schema_hash != a.binding_schema_hash,
		      "compute template key reacts to push-constant size (binding schema)");
		changed = BaseDesc();
		changed.push_constant_offset = 4;
		changed.push_constant_stage = VK_SHADER_STAGE_FRAGMENT_BIT;
		const TemplateKey push_layout_changed = MakeComputeTemplateKey(changed);
		Check(push_layout_changed != a && push_layout_changed.binding_schema_hash != a.binding_schema_hash,
		      "compute template key reacts to push-constant offset/stage (binding schema)");
	}

	FakeBackingStore backing;
	backing.Add(MakeInfo(40, "dst_ssbo", ResourceKind::Buffer, "R32_UINT"));
	backing.Add(MakeInfo(41, "src_buffer", ResourceKind::Buffer, "R32_UINT"));
	ResourceBroker broker(backing);
	const auto dst_attached = broker.AttachResource(40);
	const auto src_attached = broker.AttachResource(41);
	Check(dst_attached.ok && src_attached.ok, "attach compute dst/src buffers");
	const ResourceHandle dst = dst_attached.value;
	const ResourceHandle src = src_attached.value;

	VulkanBackend backend(FakeDevice(), VulkanDispatch{}, broker);
	VulkanBackend no_device_backend(VK_NULL_HANDLE, FakeComputeDispatch(), broker);
	Check(PipeFailsWith(no_device_backend.CreateComputePipeline(BaseDesc()), BackendError::InvalidArgument),
	      "compute creation with null device rejected");
	{
		ComputePipelineDesc bad = BaseDesc();
		bad.entry = "";
		Check(PipeFailsWith(backend.CreateComputePipeline(bad), BackendError::InvalidArgument),
		      "compute creation with empty entry rejected");
		bad.entry = nullptr;
		Check(PipeFailsWith(backend.CreateComputePipeline(bad), BackendError::InvalidArgument),
		      "compute creation with null entry rejected");
		constexpr std::array<uint32_t, 5> bad_words{1, 0, 0, 0, 0};
		bad = BaseDesc();
		bad.spirv = bad_words;
		Check(PipeFailsWith(backend.CreateComputePipeline(bad), BackendError::InvalidSpirV),
		      "compute creation with bad SPIR-V magic rejected");
		bad = BaseDesc();
		bad.push_constant_size = 16;
		Check(PipeFailsWith(backend.CreateComputePipeline(bad), BackendError::InvalidArgument),
		      "compute creation with non-8-byte push-constant size rejected");
		bad = BaseDesc();
		bad.push_constant_stage = VK_SHADER_STAGE_FRAGMENT_BIT;
		Check(PipeFailsWith(backend.CreateComputePipeline(bad), BackendError::InvalidArgument),
		      "compute creation with non-COMPUTE push-constant stage rejected");
	}
	Check(PipeFailsWith(backend.CreateComputePipeline(BaseDesc()), BackendError::MissingDispatch),
	      "valid compute inputs with empty dispatch fail as MissingDispatch before any Vulkan call");
	{
		VulkanBackend partial_backend(FakeDevice(), GraphicsOnlyDispatch(), broker);
		VulkanDispatch graphics_only = GraphicsOnlyDispatch();
		Check(graphics_only.complete() && !graphics_only.compute_complete(),
		      "graphics-complete table is not compute-complete");
		Check(PipeFailsWith(partial_backend.CreateComputePipeline(BaseDesc()), BackendError::MissingDispatch),
		      "graphics-complete/compute-missing dispatch fails compute creation as MissingDispatch");
		VulkanDispatch almost = FakeComputeDispatch();
		almost.cmd_dispatch = nullptr;
		VulkanBackend almost_backend(FakeDevice(), almost, broker);
		Check(PipeFailsWith(almost_backend.CreateComputePipeline(BaseDesc()), BackendError::MissingDispatch),
		      "compute table missing vkCmdDispatch fails creation as MissingDispatch");
	}

	// Fake-dispatch success path + cleanup on failure.
	VulkanBackend fake_backend(FakeDevice(), FakeComputeDispatch(), broker);
	ComputePipeline created_pipeline;
	{
		g_fake = FakeVk{};
		ComputePipelineDesc desc = BaseDesc();
		desc.pipeline_cache = FakeCache();
		const ComputePipelineResult created = fake_backend.CreateComputePipeline(desc);
		created_pipeline = created.value;
		Check(created.ok && created.value.valid(), "fake-dispatch compute creation succeeds");
		Check(created.value.template_key == MakeComputeTemplateKey(desc), "created pipeline carries compute template key");
		Check(g_fake.create_set_layout == 1 && g_fake.create_layout == 1 && g_fake.create_module == 1 &&
		              g_fake.create_compute == 1,
		      "creation recorded set-layout/layout/module/compute-pipeline calls");
		Check(g_fake.destroy_module == 1, "shader module destroyed after pipeline creation");
		Check(g_fake.last_cache == FakeCache() && g_fake.last_stage_count == 1 &&
		              g_fake.last_stage == VK_SHADER_STAGE_COMPUTE_BIT,
		      "vkCreateComputePipelines received cache, one COMPUTE stage");
		Check(g_fake.created_pipeline == created.value.pipeline, "created pipeline handle recorded");
		Check(g_fake.last_layout_push_count == 1 &&
	              g_fake.last_layout_push_stage == VK_SHADER_STAGE_COMPUTE_BIT &&
	              g_fake.last_layout_push_offset == 0 && g_fake.last_layout_push_size == 8,
		      "compute pipeline layout declares ONE COMPUTE push range (offset 0, 8 bytes)");
	}
	{
		const int modules_before = g_fake.destroy_module;
		const int layouts_before = g_fake.destroy_layout;
		const int sets_before = g_fake.destroy_set_layout;
		const int pipelines_before = g_fake.destroy_pipeline;
		g_fake.fail = FailStage::ComputePipeline;
		const ComputePipelineResult failed = fake_backend.CreateComputePipeline(BaseDesc());
		g_fake.fail = FailStage::None;
		Check(PipeFailsWith(failed, BackendError::VulkanFailure) && failed.vk_result != VK_SUCCESS,
		      "vkCreateComputePipelines failure surfaces as VulkanFailure");
		Check(g_fake.destroy_module == modules_before + 1 && g_fake.destroy_layout == layouts_before + 1 &&
		              g_fake.destroy_set_layout == sets_before + 1 && g_fake.destroy_pipeline == pipelines_before,
		      "compute-creation failure cleans up module/layout/set-layout, destroys no pipeline");
	}
	{
		const int sets_before = g_fake.destroy_set_layout;
		g_fake.fail = FailStage::PipelineLayout;
		const ComputePipelineResult failed = fake_backend.CreateComputePipeline(BaseDesc());
		g_fake.fail = FailStage::None;
		Check(PipeFailsWith(failed, BackendError::VulkanFailure) && g_fake.destroy_set_layout == sets_before + 1,
		      "pipeline-layout failure cleans up set layout");
	}
	{
		ComputePipeline invalid;
		const int destroys_before = g_fake.destroy_pipeline + g_fake.destroy_layout + g_fake.destroy_set_layout;
		fake_backend.DestroyComputePipeline(invalid);
		Check(!invalid.valid() &&
		              g_fake.destroy_pipeline + g_fake.destroy_layout + g_fake.destroy_set_layout == destroys_before,
		      "destroying an invalid compute pipeline is a no-op");
	}

	// Missing-dispatch recording rejection on a separate broker/backend.
	FakeBackingStore backing2;
	backing2.Add(MakeInfo(40, "dst2", ResourceKind::Buffer, "R32_UINT"));
	ResourceBroker broker2(backing2);
	const auto dst2 = broker2.AttachResource(40);
	VulkanBackend empty_dispatch_backend(FakeDevice(), VulkanDispatch{}, broker2);
	{
		PassDesc pass2;
		pass2.id = PassId{21};
		pass2.usages = {UsageDeclaration{dst2.value, AccessMode::ReadWrite, PipelineStageAbstract::ComputeShader}};
		Check(empty_dispatch_backend.BeginPass(pass2).ok, "empty-dispatch backend can still BeginPass (broker-only)");
		Check(empty_dispatch_backend.RecordComputeDispatch(FakeCmd(), FakePipeline(), 1, 1, 1).error ==
		              BackendError::MissingDispatch,
		      "RecordComputeDispatch with empty dispatch fails MissingDispatch recording nothing");
		Check(empty_dispatch_backend.RecordComputeFill(FakeCmd(), FakePipeline(), FakeSet(), 1, 0).error ==
		              BackendError::MissingDispatch,
		      "RecordComputeFill with empty dispatch fails MissingDispatch recording nothing");
		Check(empty_dispatch_backend.EndPass().ok, "empty-dispatch backend EndPass");
	}

	// Pass lifecycle + pre-record rejections + real recording (fake dispatch).
	Check(!fake_backend.InPass() && fake_backend.EndPass().error == BackendError::NotInPass,
	      "compute EndPass without BeginPass rejected");
	{
		const int recorded_before = g_fake.recorded_calls();
		Check(fake_backend.Dispatch(FakeCmd(), 1, 1, 1).error == BackendError::NotInPass &&
		              fake_backend.RecordComputeDispatch(FakeCmd(), created_pipeline, 1, 1, 1).error ==
		                  BackendError::NotInPass &&
		              fake_backend.RecordComputeFill(FakeCmd(), created_pipeline, FakeSet(), 64, 0).error ==
		                  BackendError::NotInPass &&
		              g_fake.recorded_calls() == recorded_before,
		      "compute dispatch outside a pass rejected, nothing recorded");
	}
	{
		PassDesc bad_owner;
		bad_owner.id = PassId{22};
		bad_owner.write_owner = BackendOwner::SharedRead;
		bad_owner.usages = {UsageDeclaration{dst, AccessMode::ReadWrite, PipelineStageAbstract::ComputeShader}};
		Check(fake_backend.BeginPass(bad_owner).error == BackendError::InvalidArgument && !fake_backend.InPass(),
		      "write usage with SharedRead write_owner rejected");
		(void)broker.ClearPassUsage(bad_owner.id);
	}

	PassDesc pass;
	pass.id = PassId{23};
	pass.usages = {
	    UsageDeclaration{dst, AccessMode::ReadWrite, PipelineStageAbstract::ComputeShader},
	    UsageDeclaration{src, AccessMode::Read, PipelineStageAbstract::ComputeShader},
	};
	Check(fake_backend.BeginPass(pass).ok && fake_backend.InPass(),
	      "BeginPass acquires compute buffers (ReadWrite dst, Read src)");
	Check(!fake_backend.BeginPass(pass).ok, "second BeginPass while active rejected");
	{
		const auto dst_info = broker.Lookup(dst);
		const auto src_info = broker.Lookup(src);
		Check(dst_info.has_value() && dst_info->owner == BackendOwner::Native && dst_info->ref_count == 1,
		      "dst SSBO held Native-exclusive during compute pass");
		Check(src_info.has_value() && src_info->owner == BackendOwner::SharedRead && src_info->ref_count == 1,
		      "src buffer held SharedRead during compute pass");
		const auto clash = broker.Acquire(pass.id, dst, BackendOwner::Fallback);
		Check(!clash.ok && clash.error == BrokerError::DoubleOwnership, "fallback cannot take dst mid-pass");
	}

	{
		const int recorded_before = g_fake.recorded_calls();
		const BackendStatus s1 = fake_backend.Dispatch(nullptr, 1, 1, 1);
		const BackendStatus s2 = fake_backend.Dispatch(FakeCmd(), 0, 1, 1);
		const BackendStatus s3 = fake_backend.Dispatch(FakeCmd(), 1, 1, 1);
		const BackendStatus s4 = fake_backend.DispatchIndirect(FakeCmd(), VK_NULL_HANDLE, 0);
		const BackendStatus s5 = fake_backend.DispatchIndirect(FakeCmd(), FakeBuffer(), 2);
		const BackendStatus s6 = fake_backend.DispatchIndirect(FakeCmd(), FakeBuffer(), 0);
		const BackendStatus s7 = fake_backend.RecordComputeDispatch(FakeCmd(), ComputePipeline{}, 1, 1, 1);
		const BackendStatus s8 = fake_backend.RecordComputeDispatch(FakeCmd(), created_pipeline, 1, 0, 1);
		const BackendStatus s9 =
		    fake_backend.RecordComputeDispatchIndirect(FakeCmd(), created_pipeline, VK_NULL_HANDLE, 0);
		const BackendStatus s10 =
		    fake_backend.RecordComputeDispatchIndirect(FakeCmd(), created_pipeline, FakeBuffer(), 2);
		const BackendStatus s11 = fake_backend.BindComputePipeline(nullptr, created_pipeline);
		const BackendStatus s12 = fake_backend.BindComputeResources(FakeCmd(), created_pipeline, VK_NULL_HANDLE);
		const BackendStatus s13 = fake_backend.RecordComputeFill(nullptr, created_pipeline, FakeSet(), 1, 0);
		const BackendStatus s14 = fake_backend.RecordComputeFill(FakeCmd(), ComputePipeline{}, FakeSet(), 1, 0);
		const BackendStatus s15 = fake_backend.RecordComputeFill(FakeCmd(), created_pipeline, VK_NULL_HANDLE, 1, 0);
		const BackendStatus s16 = fake_backend.RecordComputeFill(FakeCmd(), created_pipeline, FakeSet(), 0, 0);
		Check(s1.error == BackendError::InvalidArgument && s2.error == BackendError::InvalidArgument &&
		              s3.error == BackendError::PipelineInvalid && s4.error == BackendError::InvalidArgument &&
		              s5.error == BackendError::InvalidArgument && s6.error == BackendError::PipelineInvalid &&
		              s7.error == BackendError::PipelineInvalid && s8.error == BackendError::InvalidArgument &&
		              s9.error == BackendError::InvalidArgument && s10.error == BackendError::InvalidArgument &&
		              s11.error == BackendError::InvalidArgument && s12.error == BackendError::InvalidArgument &&
		              s13.error == BackendError::InvalidArgument && s14.error == BackendError::PipelineInvalid &&
		              s15.error == BackendError::InvalidArgument && s16.error == BackendError::InvalidArgument,
		      "compute pre-record rejections: null cmd/buffer/set, zero elements/groups, misaligned, unbound/invalid pipeline");
		Check(g_fake.recorded_calls() == recorded_before, "every rejected compute op recorded nothing");
		Check(s3.error != BackendError::NotImplemented && s7.error != BackendError::NotImplemented,
		      "Dispatch/RecordComputeDispatch no longer report NotImplemented");
	}

	{
		Check(fake_backend.RecordComputeDispatch(FakeCmd(), created_pipeline, 2, 3, 4).ok &&
		              g_fake.last_bind_point == VK_PIPELINE_BIND_POINT_COMPUTE &&
		              g_fake.bound_pipeline == created_pipeline.pipeline &&
		              g_fake.last_dims == std::array<uint32_t, 3>{2, 3, 4} && g_fake.bind_seq < g_fake.dispatch_seq,
		      "RecordComputeDispatch binds COMPUTE then dispatches (2,3,4)");
		Check(fake_backend.BindComputePipeline(FakeCmd(), created_pipeline).ok &&
		              fake_backend.Dispatch(FakeCmd(), 1, 1, 1).ok &&
		              g_fake.last_dims == std::array<uint32_t, 3>{1, 1, 1},
		      "BindComputePipeline + pipeline-less Dispatch records (1,1,1)");
		Check(fake_backend.DispatchIndirect(FakeCmd(), FakeBuffer(), 8).ok &&
		              g_fake.last_indirect_buffer == FakeBuffer() && g_fake.last_indirect_offset == 8 &&
		              g_fake.bind_seq < g_fake.indirect_seq,
		      "pipeline-less DispatchIndirect rebinds COMPUTE then dispatches indirectly");
		Check(fake_backend.RecordComputeDispatchIndirect(FakeCmd(), created_pipeline, FakeBuffer(), 16).ok &&
		              g_fake.last_indirect_offset == 16,
		      "RecordComputeDispatchIndirect records buffer/offset 16");
		Check(fake_backend.BindComputeResources(FakeCmd(), created_pipeline, FakeSet()).ok &&
		              g_fake.last_bind_sets_point == VK_PIPELINE_BIND_POINT_COMPUTE,
		      "BindComputeResources binds descriptor set at COMPUTE point");
		Check(fake_backend.RecordComputeFill(FakeCmd(), created_pipeline, FakeSet(), 1, 0x11111111u).ok &&
		              g_fake.last_dims == std::array<uint32_t, 3>{1, 1, 1} &&
		              g_fake.last_push_count == 1 && g_fake.last_push_value == 0x11111111u &&
		              g_fake.last_push_stage == VK_SHADER_STAGE_COMPUTE_BIT && g_fake.last_push_offset == 0 &&
		              g_fake.last_push_size == 8 && g_fake.last_push_layout == created_pipeline.layout &&
		              g_fake.last_bind_sets_point == VK_PIPELINE_BIND_POINT_COMPUTE &&
		              g_fake.bind_seq < g_fake.bind_sets_seq && g_fake.bind_sets_seq < g_fake.push_seq &&
		              g_fake.push_seq < g_fake.dispatch_seq,
		      "RecordComputeFill(1 elem) binds pipeline+set, pushes {1,value}, dispatches (1,1,1) in order");
		Check(fake_backend.RecordComputeFill(FakeCmd(), created_pipeline, FakeSet(), 64, 0).ok &&
		              g_fake.last_dims == std::array<uint32_t, 3>{1, 1, 1} && g_fake.last_push_count == 64 &&
		              g_fake.last_push_value == 0,
		      "RecordComputeFill(64 elems) dispatches (1,1,1) pushing {64,0}");
		Check(fake_backend.RecordComputeFill(FakeCmd(), created_pipeline, FakeSet(), 65, 0xDEADBEEFu).ok &&
		              g_fake.last_dims == std::array<uint32_t, 3>{2, 1, 1} && g_fake.last_push_count == 65 &&
		              g_fake.last_push_value == 0xDEADBEEFu,
		      "RecordComputeFill(65 elems) dispatches (2,1,1) pushing {65,value}");
		Check(fake_backend.RecordComputeFill(FakeCmd(), created_pipeline, FakeSet(), 0x3000u, 0xABCDEF01u).ok &&
		              g_fake.last_dims == std::array<uint32_t, 3>{192, 1, 1} &&
		              g_fake.last_push_count == 0x3000u && g_fake.last_push_value == 0xABCDEF01u &&
		              fake_backend.Dispatch(FakeCmd(), 1, 1, 1).ok,
		      "RecordComputeFill(0xC000 bytes = 0x3000 elems) dispatches 192 groups and leaves pipeline bound");
	}

	Check(fake_backend.DrawIndirect(FakeCmd(), FakeBuffer(), 0, 1, 16).error == BackendError::NotImplemented &&
	              fake_backend.Resolve(FakeCmd(), VK_NULL_HANDLE, VK_NULL_HANDLE).error == BackendError::NotImplemented &&
	              fake_backend.Copy(FakeCmd(), VK_NULL_HANDLE, VK_NULL_HANDLE).error == BackendError::NotImplemented &&
	              fake_backend.Present(FakeCmd()).error == BackendError::NotImplemented,
	      "non-compute ops still report NotImplemented");

	Check(fake_backend.EndPass().ok && !fake_backend.InPass(), "EndPass releases compute buffers");
	Check(fake_backend.LastSyncPoint().valid(), "compute EndPass mints a handoff SyncPoint");
	{
		const auto dst_info = broker.Lookup(dst);
		const auto src_info = broker.Lookup(src);
		Check(dst_info.has_value() && dst_info->owner == BackendOwner::Unowned && dst_info->ref_count == 0,
		      "dst released back to Unowned");
		Check(src_info.has_value() && src_info->owner == BackendOwner::Unowned && src_info->ref_count == 0,
		      "src released back to Unowned");
	}
	{
		PassDesc again;
		again.id = PassId{24};
		again.usages = {UsageDeclaration{dst, AccessMode::ReadWrite, PipelineStageAbstract::ComputeShader}};
		Check(fake_backend.BeginPass(again).ok &&
		              fake_backend.Dispatch(FakeCmd(), 1, 1, 1).error == BackendError::PipelineInvalid &&
		              fake_backend.EndPass().ok,
		      "bound compute pipeline cleared across passes (new pass has none bound)");
	}

	// Rollback: later acquire fails -> earlier token released, no pass held.
	{
		const PassId holder_pass{25};
		Check(broker.DeclareUsage(holder_pass,
		                          UsageDeclaration{dst, AccessMode::ReadWrite, PipelineStageAbstract::ComputeShader})
		              .ok,
		      "declare holder usage on dst");
		const auto held = broker.Acquire(holder_pass, dst, BackendOwner::Fallback);
		Check(held.ok, "external holder acquires dst");
		PassDesc colliding;
		colliding.id = PassId{26};
		colliding.usages = {
		    UsageDeclaration{src, AccessMode::Read, PipelineStageAbstract::ComputeShader},
		    UsageDeclaration{dst, AccessMode::ReadWrite, PipelineStageAbstract::ComputeShader},
		};
		const BackendStatus status = fake_backend.BeginPass(colliding);
		Check(!status.ok && status.error == BackendError::BrokerFailure && !fake_backend.InPass(),
		      "compute BeginPass rolls back when a later acquire fails");
		const auto src_info = broker.Lookup(src);
		Check(src_info.has_value() && src_info->owner == BackendOwner::Unowned && src_info->ref_count == 0,
		      "rolled-back compute pass released the src token it had taken");
		Check(broker.Release(held.value).ok, "release external holder");
		(void)broker.ClearPassUsage(holder_pass);
	}

	{
		const int destroys_before = g_fake.destroy_pipeline;
		ComputePipeline to_destroy = created_pipeline;
		fake_backend.DestroyComputePipeline(to_destroy);
		Check(!to_destroy.valid() && g_fake.destroy_pipeline == destroys_before + 1,
		      "DestroyComputePipeline destroys the pipeline once and zeroes the handle");
	}

	std::printf("native_backend_compute_backend: %s (%d checks, %d failures)\n", g_failures == 0 ? "ok" : "FAILED",
	            g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_COMPUTE_BACKEND_TEST_MAIN
