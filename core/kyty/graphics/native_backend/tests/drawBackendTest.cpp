// GPU-free unit tests for adopted-graphics-pipeline draw recording
// (Draw / DrawIndexed bundle one-shots + *Replay stream twins).
// A recording fake dispatch table stands in for the Vulkan loader/device:
// every check exercises adoption validation, template-key carriage,
// pass-state requirements, pre-record rejection (recorded-call counter
// unchanged), or the exact recorded bind/viewport/scissor/draw sequence,
// without ever touching a real driver.
//
// Guarded by NATIVE_BACKEND_DRAW_BACKEND_TEST_MAIN for the same reason as
// backendTest.cpp / computeBackendTest.cpp: core/kyty/CMakeLists.txt globs
// graphics/**/*.cpp into kyty_gpu, and without the guard this TU would add
// a second main().
//
// Wiring needed (integrator; tests/CMakeLists.txt is NOT edited here): add
// a `native_backend_draw_backend_tests` target mirroring the compute one
// (this TU + nativeBackend.cpp + vulkanBackend.cpp + resourceBroker.cpp +
// commandTemplate.cpp, NATIVE_BACKEND_DRAW_BACKEND_TEST_MAIN=1, PASS regex
// "native_backend_draw_backend: ok"). See docs/dev/experimental/DRAW_BACKEND.md §5.

#include "graphics/native_backend/backend/vulkanBackend.h"

#ifdef NATIVE_BACKEND_DRAW_BACKEND_TEST_MAIN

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
		std::fprintf(stderr, "native_backend_draw_backend: FAIL: %s\n", what);
	}
}

// ---------------------------------------------------------------------------
// Recording fake Vulkan dispatch (draw-recording entry points only).
// ---------------------------------------------------------------------------

struct FakeVk {
	int sequence = 0;
	int bind_pipeline = 0, bind_sets = 0, set_viewport = 0, set_scissor = 0;
	int draw = 0, draw_indexed = 0;
	int destroy_pipeline = 0, destroy_layout = 0, destroy_set_layout = 0;
	VkPipelineBindPoint last_bind_point = VK_PIPELINE_BIND_POINT_COMPUTE;
	VkPipelineBindPoint last_bind_sets_point = VK_PIPELINE_BIND_POINT_COMPUTE;
	VkPipeline bound_pipeline = VK_NULL_HANDLE;
	VkPipelineLayout last_bind_layout = VK_NULL_HANDLE;
	VkDescriptorSet last_set = VK_NULL_HANDLE;
	uint32_t last_set_first = 0xFFFFFFFFu, last_set_count = 0;
	VkViewport last_viewport{};
	uint32_t last_viewport_first = 0xFFFFFFFFu, last_viewport_count = 0;
	VkRect2D last_scissor{};
	uint32_t last_scissor_first = 0xFFFFFFFFu, last_scissor_count = 0;
	std::array<uint32_t, 4> last_draw{};          // count, instance, first, first_instance
	std::array<uint32_t, 4> last_draw_indexed{};  // count, instance, first_index, first_instance
	int32_t last_vertex_offset = 0;
	int bind_seq = -1, bind_sets_seq = -1, viewport_seq = -1, scissor_seq = -1;
	int draw_seq = -1, draw_indexed_seq = -1;

	[[nodiscard]] int recorded_calls() const {
		return bind_pipeline + bind_sets + set_viewport + set_scissor + draw + draw_indexed;
	}
	[[nodiscard]] int destroy_calls() const {
		return destroy_pipeline + destroy_layout + destroy_set_layout;
	}
};

FakeVk g_fake;

void FakeBindPipeline(VkCommandBuffer, VkPipelineBindPoint point, VkPipeline pipeline) {
	g_fake.bind_pipeline += 1;
	g_fake.bind_seq = ++g_fake.sequence;
	g_fake.last_bind_point = point;
	g_fake.bound_pipeline = pipeline;
}
void FakeBindSets(VkCommandBuffer, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t first,
                  uint32_t count, const VkDescriptorSet* sets, uint32_t, const uint32_t*) {
	g_fake.bind_sets += 1;
	g_fake.bind_sets_seq = ++g_fake.sequence;
	g_fake.last_bind_sets_point = point;
	g_fake.last_bind_layout = layout;
	g_fake.last_set_first = first;
	g_fake.last_set_count = count;
	g_fake.last_set = (sets != nullptr && count > 0) ? sets[0] : VK_NULL_HANDLE;
}
void FakeSetViewport(VkCommandBuffer, uint32_t first, uint32_t count, const VkViewport* viewports) {
	g_fake.set_viewport += 1;
	g_fake.viewport_seq = ++g_fake.sequence;
	g_fake.last_viewport_first = first;
	g_fake.last_viewport_count = count;
	if (viewports != nullptr && count > 0) g_fake.last_viewport = viewports[0];
}
void FakeSetScissor(VkCommandBuffer, uint32_t first, uint32_t count, const VkRect2D* scissors) {
	g_fake.set_scissor += 1;
	g_fake.scissor_seq = ++g_fake.sequence;
	g_fake.last_scissor_first = first;
	g_fake.last_scissor_count = count;
	if (scissors != nullptr && count > 0) g_fake.last_scissor = scissors[0];
}
void FakeDraw(VkCommandBuffer, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
              uint32_t first_instance) {
	g_fake.draw += 1;
	g_fake.draw_seq = ++g_fake.sequence;
	g_fake.last_draw = {vertex_count, instance_count, first_vertex, first_instance};
}
void FakeDrawIndexed(VkCommandBuffer, uint32_t index_count, uint32_t instance_count, uint32_t first_index,
                     int32_t vertex_offset, uint32_t first_instance) {
	g_fake.draw_indexed += 1;
	g_fake.draw_indexed_seq = ++g_fake.sequence;
	g_fake.last_draw_indexed = {index_count, instance_count, first_index, first_instance};
	g_fake.last_vertex_offset = vertex_offset;
}
void FakeDestroyPipeline(VkDevice, VkPipeline, const VkAllocationCallbacks*) { g_fake.destroy_pipeline += 1; }
void FakeDestroyLayout(VkDevice, VkPipelineLayout, const VkAllocationCallbacks*) { g_fake.destroy_layout += 1; }
void FakeDestroySetLayout(VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks*) {
	g_fake.destroy_set_layout += 1;
}
void FakeNoop() {}

template <typename T>
T AsFakePtr() {
	// Filler for creation-only slots (satisfies VulkanDispatch::complete()
	// null checks; never called by the draw paths under test).
	return reinterpret_cast<T>(reinterpret_cast<uintptr_t>(&FakeNoop));
}

// Draw-recording subset only: draw_complete() true, complete() false
// (no creation entries -- adopted pipelines must not need them).
VulkanDispatch DrawRecordingDispatch() {
	VulkanDispatch d;
	d.cmd_bind_pipeline = &FakeBindPipeline;
	d.cmd_bind_descriptor_sets = &FakeBindSets;
	d.cmd_set_viewport = &FakeSetViewport;
	d.cmd_set_scissor = &FakeSetScissor;
	d.cmd_draw = &FakeDraw;
	d.cmd_draw_indexed = &FakeDrawIndexed;
	d.destroy_pipeline = &FakeDestroyPipeline;
	d.destroy_pipeline_layout = &FakeDestroyLayout;
	d.destroy_descriptor_set_layout = &FakeDestroySetLayout;
	return d;
}

// Full graphics table (complete() true) for the legacy pipeline-less Draw.
VulkanDispatch FullGraphicsDispatch() {
	VulkanDispatch d = DrawRecordingDispatch();
	d.create_shader_module = AsFakePtr<PFN_vkCreateShaderModule>();
	d.destroy_shader_module = AsFakePtr<PFN_vkDestroyShaderModule>();
	d.create_descriptor_set_layout = AsFakePtr<PFN_vkCreateDescriptorSetLayout>();
	d.create_pipeline_layout = AsFakePtr<PFN_vkCreatePipelineLayout>();
	d.create_graphics_pipelines = AsFakePtr<PFN_vkCreateGraphicsPipelines>();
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

VkDevice FakeDevice() { return reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x1000)); }
VkCommandBuffer FakeCmd() { return reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x2000)); }
VkDescriptorSet FakeSet() { return reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(0x5000)); }
VkPipeline FakePipelineHandle() { return reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(0x8000)); }
VkPipelineLayout FakeLayoutHandle() { return reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(0x7000)); }
VkDescriptorSetLayout FakeSetLayoutHandle() {
	return reinterpret_cast<VkDescriptorSetLayout>(static_cast<uintptr_t>(0x6000));
}

GraphicsPipelineDesc BaseDesc() {
	GraphicsPipelineDesc desc;
	desc.pipeline = FakePipelineHandle();
	desc.layout = FakeLayoutHandle();
	desc.set_layout = FakeSetLayoutHandle();
	desc.color_format = VK_FORMAT_B8G8R8A8_SRGB;
	desc.viewport = VkViewport{0.0f, 0.0f, 640.0f, 480.0f, 0.0f, 1.0f};
	desc.scissor = VkRect2D{{0, 0}, {640, 480}};
	desc.pipeline_state_hash = 0xA11CE5ull;
	desc.binding_schema_hash = 0xB1D1D6ull;
	desc.device_tag = "device-uuid-A";
	desc.driver_tag = "driver-1";
	return desc;
}

// Adopt through a throwaway empty-dispatch backend (adoption needs no Vulkan).
GraphicsPipeline Adopted(const GraphicsPipelineDesc& desc = BaseDesc()) {
	FakeBackingStore backing;
	ResourceBroker broker(backing);
	VulkanBackend backend(FakeDevice(), VulkanDispatch{}, broker);
	return backend.AdoptGraphicsPipeline(desc).value;
}

} // namespace

int main() {
	// --- Template key: caller hashes carried verbatim, deterministic. ---
	{
		const TemplateKey a = MakeGraphicsTemplateKey(BaseDesc());
		Check(a == MakeGraphicsTemplateKey(BaseDesc()), "graphics template key stable for identical desc");
		Check(a.pipeline_state_hash == 0xA11CE5ull && a.binding_schema_hash == 0xB1D1D6ull,
		      "caller pipeline/binding hashes carried verbatim");
		Check(a.pass_signature_hash != 0, "zero pass hash resolves to a fixed nonzero adopted stamp");
		GraphicsPipelineDesc changed = BaseDesc();
		changed.pipeline_state_hash = 0xBEEFull;
		Check(MakeGraphicsTemplateKey(changed).pipeline_state_hash != a.pipeline_state_hash,
		      "graphics template key reacts to caller pipeline_state_hash");
		changed = BaseDesc();
		changed.device_tag = "device-uuid-B";
		const TemplateKey device_changed = MakeGraphicsTemplateKey(changed);
		Check(device_changed.pipeline_state_hash == a.pipeline_state_hash &&
		              device_changed.device_tag != a.device_tag,
		      "device tag is a key field, not hashed into pipeline state");
		changed = BaseDesc();
		changed.pass_signature_hash = 0x9A55ull;
		Check(MakeGraphicsTemplateKey(changed).pass_signature_hash == 0x9A55ull,
		      "caller pass_signature_hash wins over the adopted stamp");
	}

	// LoadVulkanDispatch fetches vkCmdDrawIndexed by name.
	{
		const auto fake_get_proc = [](VkDevice, const char* name) -> PFN_vkVoidFunction {
			if (name != nullptr && std::string(name) == "vkCmdDrawIndexed") {
				return reinterpret_cast<PFN_vkVoidFunction>(&FakeDrawIndexed);
			}
			return reinterpret_cast<PFN_vkVoidFunction>(&FakeNoop);
		};
		const VulkanDispatch loaded = LoadVulkanDispatch(fake_get_proc, FakeDevice());
		Check(loaded.cmd_draw_indexed == &FakeDrawIndexed && loaded.cmd_draw != nullptr &&
		          !LoadVulkanDispatch(nullptr, FakeDevice()).draw_complete(),
		      "LoadVulkanDispatch loads vkCmdDrawIndexed by name; null get_proc stays empty");
	}

	FakeBackingStore backing;
	backing.Add(MakeInfo(60, "draw_src", ResourceKind::Image, "B8G8R8A8_SRGB"));
	backing.Add(MakeInfo(61, "draw_dst", ResourceKind::Image, "B8G8R8A8_SRGB"));
	ResourceBroker broker(backing);
	const auto src_attached = broker.AttachResource(60);
	const auto dst_attached = broker.AttachResource(61);
	Check(src_attached.ok && dst_attached.ok, "attach draw src/dst");
	const ResourceHandle src = src_attached.value;
	const ResourceHandle dst = dst_attached.value;

	PassDesc pass;
	pass.id = PassId{31};
	pass.usages = {
	    UsageDeclaration{src, AccessMode::Read, PipelineStageAbstract::FragmentShader},
	    UsageDeclaration{dst, AccessMode::Write, PipelineStageAbstract::ColorAttachmentOutput},
	};

	// --- AdoptGraphicsPipeline: pure wrap, no dispatch/device needed. ---
	{
		VulkanBackend empty_backend(FakeDevice(), VulkanDispatch{}, broker);
		const GraphicsPipelineResult adopted = empty_backend.AdoptGraphicsPipeline(BaseDesc());
		Check(adopted.ok && adopted.value.valid() && !adopted.value.owned,
		      "adopt succeeds with empty dispatch, bundle valid and unowned");
		Check(adopted.value.pipeline == FakePipelineHandle() && adopted.value.layout == FakeLayoutHandle() &&
		              adopted.value.set_layout == FakeSetLayoutHandle() &&
		              adopted.value.color_format == VK_FORMAT_B8G8R8A8_SRGB &&
		              adopted.value.viewport.width == 640.0f && adopted.value.scissor.extent.height == 480,
		      "adopted bundle carries caller handles/format/viewport/scissor verbatim");
		Check(adopted.value.template_key == MakeGraphicsTemplateKey(BaseDesc()),
		      "adopted bundle carries MakeGraphicsTemplateKey verbatim");
		GraphicsPipelineDesc bad = BaseDesc();
		bad.pipeline = VK_NULL_HANDLE;
		const GraphicsPipelineResult r1 = empty_backend.AdoptGraphicsPipeline(bad);
		Check(!r1.ok && r1.error == BackendError::PipelineInvalid && !r1.value.valid(),
		      "adopt with null pipeline rejected as PipelineInvalid");
		bad = BaseDesc();
		bad.layout = VK_NULL_HANDLE;
		Check(empty_backend.AdoptGraphicsPipeline(bad).error == BackendError::PipelineInvalid,
		      "adopt with null layout rejected as PipelineInvalid");
		bad = BaseDesc();
		bad.set_layout = VK_NULL_HANDLE;
		Check(empty_backend.AdoptGraphicsPipeline(bad).ok,
		      "adopt tolerates null set_layout (informational; bind uses layout)");
		bad = BaseDesc();
		bad.pipeline_state_hash = 0;
		Check(empty_backend.AdoptGraphicsPipeline(bad).error == BackendError::InvalidArgument,
		      "adopt with zero caller pipeline_state_hash rejected");
		VulkanBackend no_device_backend(VK_NULL_HANDLE, VulkanDispatch{}, broker);
		Check(no_device_backend.AdoptGraphicsPipeline(BaseDesc()).ok,
		      "adopt needs no device either (pure struct wrap)");
	}

	// --- ReleaseGraphicsPipeline: zeroes, destroys nothing. ---
	{
		VulkanBackend full_backend(FakeDevice(), FullGraphicsDispatch(), broker);
		GraphicsPipeline bundle = Adopted();
		g_fake = FakeVk{};
		full_backend.ReleaseGraphicsPipeline(bundle);
		Check(!bundle.valid() && bundle.pipeline == VK_NULL_HANDLE && g_fake.destroy_calls() == 0,
		      "ReleaseGraphicsPipeline zeroes the bundle and issues no destroy calls");
	}

	// --- Pass-state requirements (non-replay ops), before any recording. ---
	VulkanBackend draw_backend(FakeDevice(), DrawRecordingDispatch(), broker);
	const GraphicsPipeline bundle = Adopted();
	Check(DrawRecordingDispatch().draw_complete() && !DrawRecordingDispatch().complete(),
	      "draw-recording subset is draw_complete but not creation-complete");
	{
		g_fake = FakeVk{};
		const int before = g_fake.recorded_calls();
		const BackendStatus s1 = draw_backend.Draw(FakeCmd(), bundle, FakeSet(), 3, 1, 0, 0);
		const BackendStatus s2 = draw_backend.DrawIndexed(FakeCmd(), bundle, FakeSet(), 6, 1, 0, 0, 0);
		const BackendStatus s3 = draw_backend.BindGraphicsPipeline(FakeCmd(), bundle);
		const BackendStatus s4 = draw_backend.BindGraphicsResources(FakeCmd(), bundle, FakeSet());
		const BackendStatus s5 = draw_backend.Draw(FakeCmd(), DrawDesc{3, 1, 0, 0});
		Check(s1.error == BackendError::NotInPass && s2.error == BackendError::NotInPass &&
		              s3.error == BackendError::NotInPass && s4.error == BackendError::NotInPass &&
		              s5.error == BackendError::NotInPass && g_fake.recorded_calls() == before,
		      "bundle Draw/DrawIndexed/BindGraphics*/legacy Draw outside a pass rejected, nothing recorded");
	}
	// Replay twins skip only the pass check: they record outside a pass.
	{
		g_fake = FakeVk{};
		Check(draw_backend.DrawReplay(FakeCmd(), bundle, FakeSet(), 3, 1, 0, 0).ok &&
		              draw_backend.DrawIndexedReplay(FakeCmd(), bundle, FakeSet(), 6, 2, 3, -1, 1).ok &&
		              g_fake.draw == 1 && g_fake.draw_indexed == 1,
		      "DrawReplay/DrawIndexedReplay record outside a pass (stream mode)");
	}

	Check(draw_backend.BeginPass(pass).ok && draw_backend.InPass(), "BeginPass acquires draw resources");
	Check(!draw_backend.BeginPass(pass).ok, "second BeginPass while active rejected");

	// --- Pre-record rejections inside a pass: counter must not move. ---
	{
		GraphicsPipeline zero_viewport = bundle;
		zero_viewport.viewport.width = 0.0f;
		GraphicsPipeline zero_scissor = bundle;
		zero_scissor.scissor.extent.height = 0;
		const GraphicsPipeline invalid;
		g_fake = FakeVk{};
		const int before = g_fake.recorded_calls();
		const BackendStatus s1 = draw_backend.Draw(nullptr, bundle, FakeSet(), 3, 1, 0, 0);
		const BackendStatus s2 = draw_backend.Draw(FakeCmd(), invalid, FakeSet(), 3, 1, 0, 0);
		const BackendStatus s3 = draw_backend.Draw(FakeCmd(), bundle, VK_NULL_HANDLE, 3, 1, 0, 0);
		const BackendStatus s4 = draw_backend.Draw(FakeCmd(), bundle, FakeSet(), 0, 1, 0, 0);
		const BackendStatus s5 = draw_backend.Draw(FakeCmd(), bundle, FakeSet(), 3, 0, 0, 0);
		const BackendStatus s6 = draw_backend.DrawIndexed(FakeCmd(), bundle, FakeSet(), 0, 1, 0, 0, 0);
		const BackendStatus s7 = draw_backend.DrawIndexed(FakeCmd(), bundle, FakeSet(), 6, 0, 0, 0, 0);
		const BackendStatus s8 = draw_backend.Draw(FakeCmd(), zero_viewport, FakeSet(), 3, 1, 0, 0);
		const BackendStatus s9 = draw_backend.DrawIndexed(FakeCmd(), zero_scissor, FakeSet(), 6, 1, 0, 0, 0);
		const BackendStatus s10 = draw_backend.BindGraphicsPipeline(nullptr, bundle);
		const BackendStatus s11 = draw_backend.BindGraphicsResources(FakeCmd(), bundle, VK_NULL_HANDLE);
		const BackendStatus s12 = draw_backend.Draw(FakeCmd(), DrawDesc{0, 1, 0, 0});
		Check(s1.error == BackendError::InvalidArgument && s2.error == BackendError::PipelineInvalid &&
		              s3.error == BackendError::InvalidArgument && s4.error == BackendError::InvalidArgument &&
		              s5.error == BackendError::InvalidArgument && s6.error == BackendError::InvalidArgument &&
		              s7.error == BackendError::InvalidArgument && s8.error == BackendError::InvalidArgument &&
		              s9.error == BackendError::InvalidArgument && s10.error == BackendError::InvalidArgument &&
		              s11.error == BackendError::InvalidArgument && s12.error == BackendError::InvalidArgument,
		      "draw pre-record rejections: null cmd/set, zero counts/extents, invalid pipeline");
		Check(g_fake.recorded_calls() == before, "every rejected draw op recorded nothing");
	}

	// --- Successful non-indexed bundle draw: exact recorded sequence. ---
	{
		g_fake = FakeVk{};
		Check(draw_backend.Draw(FakeCmd(), bundle, FakeSet(), 36, 2, 4, 1).ok &&
		              g_fake.last_bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS &&
		              g_fake.bound_pipeline == bundle.pipeline && g_fake.last_bind_sets_point ==
		                  VK_PIPELINE_BIND_POINT_GRAPHICS &&
		              g_fake.last_bind_layout == bundle.layout && g_fake.last_set == FakeSet() &&
		              g_fake.last_set_first == 0 && g_fake.last_set_count == 1 &&
		              g_fake.last_viewport_first == 0 && g_fake.last_viewport_count == 1 &&
		              g_fake.last_viewport.width == 640.0f && g_fake.last_viewport.height == 480.0f &&
		              g_fake.last_scissor_first == 0 && g_fake.last_scissor_count == 1 &&
		              g_fake.last_scissor.extent.width == 640 && g_fake.last_scissor.extent.height == 480 &&
		              g_fake.last_draw == std::array<uint32_t, 4>{36, 2, 4, 1} && g_fake.draw_indexed == 0 &&
		              g_fake.bind_seq < g_fake.bind_sets_seq && g_fake.bind_sets_seq < g_fake.viewport_seq &&
		              g_fake.viewport_seq < g_fake.scissor_seq && g_fake.scissor_seq < g_fake.draw_seq,
		      "Draw(bundle) records bind+set0+viewport+scissor+draw(36,2,4,1) in order at GRAPHICS point");
	}

	// --- Successful indexed bundle draw (negative vertex offset). ---
	{
		g_fake = FakeVk{};
		Check(draw_backend.DrawIndexed(FakeCmd(), bundle, FakeSet(), 96, 3, 12, -7, 2).ok &&
		              g_fake.last_draw_indexed == std::array<uint32_t, 4>{96, 3, 12, 2} &&
		              g_fake.last_vertex_offset == -7 && g_fake.draw == 0 &&
		              g_fake.bind_seq < g_fake.bind_sets_seq && g_fake.bind_sets_seq < g_fake.viewport_seq &&
		              g_fake.viewport_seq < g_fake.scissor_seq &&
		              g_fake.scissor_seq < g_fake.draw_indexed_seq,
		      "DrawIndexed(bundle) records sequence then drawIndexed(96,3,12,-7,2)");
	}

	// --- BindGraphics* success paths. ---
	{
		g_fake = FakeVk{};
		Check(draw_backend.BindGraphicsPipeline(FakeCmd(), bundle).ok &&
		              draw_backend.BindGraphicsResources(FakeCmd(), bundle, FakeSet()).ok &&
		              g_fake.last_bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS &&
		              g_fake.bound_pipeline == bundle.pipeline &&
		              g_fake.last_bind_sets_point == VK_PIPELINE_BIND_POINT_GRAPHICS &&
		              g_fake.last_set == FakeSet() && g_fake.draw == 0 && g_fake.draw_indexed == 0,
		      "BindGraphicsPipeline/BindGraphicsResources record GRAPHICS binds, no draw");
	}

	// --- Missing-dispatch failures record nothing. ---
	{
		VulkanDispatch no_indexed = DrawRecordingDispatch();
		no_indexed.cmd_draw_indexed = nullptr;
		FakeBackingStore backing_m;
		backing_m.Add(MakeInfo(60, "m_src", ResourceKind::Image, "B8G8R8A8_SRGB"));
		backing_m.Add(MakeInfo(61, "m_dst", ResourceKind::Image, "B8G8R8A8_SRGB"));
		ResourceBroker broker_m(backing_m);
		const auto m_src = broker_m.AttachResource(60);
		const auto m_dst = broker_m.AttachResource(61);
		PassDesc m_pass;
		m_pass.id = PassId{32};
		m_pass.usages = {
		    UsageDeclaration{m_src.value, AccessMode::Read, PipelineStageAbstract::FragmentShader},
		    UsageDeclaration{m_dst.value, AccessMode::Write, PipelineStageAbstract::ColorAttachmentOutput},
		};
		VulkanBackend no_indexed_backend(FakeDevice(), no_indexed, broker_m);
		Check(no_indexed.draw_complete(), "table without vkCmdDrawIndexed still draw_complete");
		Check(no_indexed_backend.BeginPass(m_pass).ok, "no-indexed backend BeginPass");
		g_fake = FakeVk{};
		const BackendStatus si = no_indexed_backend.DrawIndexed(FakeCmd(), bundle, FakeSet(), 6, 1, 0, 0, 0);
		Check(si.error == BackendError::MissingDispatch && g_fake.recorded_calls() == 0,
		      "DrawIndexed without vkCmdDrawIndexed fails MissingDispatch recording nothing");
		Check(no_indexed_backend.Draw(FakeCmd(), bundle, FakeSet(), 3, 1, 0, 0).ok && g_fake.draw == 1,
		      "non-indexed Draw still records without vkCmdDrawIndexed");
		Check(no_indexed_backend.EndPass().ok, "no-indexed backend EndPass");

		VulkanDispatch no_viewport = DrawRecordingDispatch();
		no_viewport.cmd_set_viewport = nullptr;
		VulkanBackend no_vp_backend(FakeDevice(), no_viewport, broker_m);
		PassDesc m_pass2 = m_pass;
		m_pass2.id = PassId{33};
		Check(no_vp_backend.BeginPass(m_pass2).ok, "no-viewport backend BeginPass");
		g_fake = FakeVk{};
		Check(no_vp_backend.Draw(FakeCmd(), bundle, FakeSet(), 3, 1, 0, 0).error ==
		              BackendError::MissingDispatch &&
		          no_vp_backend.DrawIndexed(FakeCmd(), bundle, FakeSet(), 6, 1, 0, 0, 0).error ==
		              BackendError::MissingDispatch &&
		          g_fake.recorded_calls() == 0,
		      "bundle draws without vkCmdSetViewport fail MissingDispatch recording nothing");
		Check(no_vp_backend.EndPass().ok, "no-viewport backend EndPass");

		VulkanBackend empty_backend(FakeDevice(), VulkanDispatch{}, broker_m);
		PassDesc m_pass3 = m_pass;
		m_pass3.id = PassId{34};
		Check(empty_backend.BeginPass(m_pass3).ok, "empty-dispatch backend BeginPass (broker-only)");
		Check(empty_backend.Draw(FakeCmd(), bundle, FakeSet(), 3, 1, 0, 0).error ==
		              BackendError::MissingDispatch &&
		          empty_backend.DrawIndexed(FakeCmd(), bundle, FakeSet(), 6, 1, 0, 0, 0).error ==
		              BackendError::MissingDispatch &&
		          empty_backend.BindGraphicsPipeline(FakeCmd(), bundle).error ==
		              BackendError::MissingDispatch,
		      "bundle draws with empty dispatch fail MissingDispatch");
		Check(empty_backend.EndPass().ok, "empty-dispatch backend EndPass");

		VulkanBackend no_device_backend(VK_NULL_HANDLE, DrawRecordingDispatch(), broker_m);
		PassDesc m_pass4 = m_pass;
		m_pass4.id = PassId{35};
		Check(no_device_backend.BeginPass(m_pass4).ok, "null-device backend BeginPass");
		Check(no_device_backend.Draw(FakeCmd(), bundle, FakeSet(), 3, 1, 0, 0).error ==
		          BackendError::InvalidArgument &&
		      no_device_backend.DrawIndexedReplay(FakeCmd(), bundle, FakeSet(), 6, 1, 0, 0, 0).error ==
		          BackendError::InvalidArgument,
		      "bundle draws with null device fail InvalidArgument (incl. replay variant)");
		Check(no_device_backend.EndPass().ok, "null-device backend EndPass");
	}

	// --- Legacy pipeline-less Draw verified unchanged (full table). ---
	{
		FakeBackingStore backing_l;
		backing_l.Add(MakeInfo(60, "l_src", ResourceKind::Image, "B8G8R8A8_SRGB"));
		backing_l.Add(MakeInfo(61, "l_dst", ResourceKind::Image, "B8G8R8A8_SRGB"));
		ResourceBroker broker_l(backing_l);
		const auto l_src = broker_l.AttachResource(60);
		const auto l_dst = broker_l.AttachResource(61);
		PassDesc l_pass;
		l_pass.id = PassId{36};
		l_pass.usages = {
		    UsageDeclaration{l_src.value, AccessMode::Read, PipelineStageAbstract::FragmentShader},
		    UsageDeclaration{l_dst.value, AccessMode::Write, PipelineStageAbstract::ColorAttachmentOutput},
		};
		VulkanBackend full_backend(FakeDevice(), FullGraphicsDispatch(), broker_l);
		Check(full_backend.BeginPass(l_pass).ok, "legacy-Draw backend BeginPass");
		g_fake = FakeVk{};
		Check(full_backend.Draw(FakeCmd(), DrawDesc{9, 2, 3, 1}).ok && g_fake.draw == 1 &&
		              g_fake.bind_pipeline == 0 && g_fake.bind_sets == 0 && g_fake.set_viewport == 0 &&
		              g_fake.last_draw == std::array<uint32_t, 4>{9, 2, 3, 1},
		      "legacy Draw(cmd,DrawDesc) in pass records vkCmdDraw only, no binds");
		Check(full_backend.DrawIndirect(FakeCmd(), VK_NULL_HANDLE, 0, 1, 16).error ==
		          BackendError::NotImplemented,
		      "DrawIndirect still reports NotImplemented (out of scope)");
		Check(full_backend.EndPass().ok, "legacy-Draw backend EndPass");
	}

	Check(draw_backend.EndPass().ok && !draw_backend.InPass(), "EndPass releases draw resources");
	Check(draw_backend.LastSyncPoint().valid(), "draw EndPass mints a handoff SyncPoint");

	// --- Replay variants after EndPass: pass check skipped, rest enforced. ---
	{
		g_fake = FakeVk{};
		Check(draw_backend.DrawIndexedReplay(FakeCmd(), bundle, FakeSet(), 6, 1, 0, 5, 0).ok &&
		              g_fake.last_draw_indexed == std::array<uint32_t, 4>{6, 1, 0, 0} &&
		              g_fake.last_vertex_offset == 5,
		      "DrawIndexedReplay records after EndPass with vertex_offset 5");
		const int before = g_fake.recorded_calls();
		const BackendStatus r1 = draw_backend.DrawReplay(nullptr, bundle, FakeSet(), 3, 1, 0, 0);
		const BackendStatus r2 = draw_backend.DrawReplay(FakeCmd(), GraphicsPipeline{}, FakeSet(), 3, 1, 0, 0);
		const BackendStatus r3 = draw_backend.DrawIndexedReplay(FakeCmd(), bundle, VK_NULL_HANDLE, 6, 1, 0, 0, 0);
		const BackendStatus r4 = draw_backend.DrawIndexedReplay(FakeCmd(), bundle, FakeSet(), 0, 1, 0, 0, 0);
		GraphicsPipeline zero_viewport = bundle;
		zero_viewport.viewport.height = 0.0f;
		const BackendStatus r5 = draw_backend.DrawReplay(FakeCmd(), zero_viewport, FakeSet(), 3, 1, 0, 0);
		Check(r1.error == BackendError::InvalidArgument && r2.error == BackendError::PipelineInvalid &&
		              r3.error == BackendError::InvalidArgument && r4.error == BackendError::InvalidArgument &&
		              r5.error == BackendError::InvalidArgument && g_fake.recorded_calls() == before,
		      "replay variants still validate cmd/pipeline/set/counts/viewport, recording nothing on failure");
	}

	std::printf("native_backend_draw_backend: %s (%d checks, %d failures)\n", g_failures == 0 ? "ok" : "FAILED",
	            g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_DRAW_BACKEND_TEST_MAIN
