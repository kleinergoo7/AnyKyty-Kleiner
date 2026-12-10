// GPU-free unit tests for validated template persistence wired into the
// native backend (Workstream TPL): VulkanBackend::SetTemplateStore saves a
// schema template at pipeline-creation success (preserving a pre-seeded
// concrete binding), persists it through production/templateStore, and
// validates it against the broker at host record time
// (RecordCompositeDraw/RecordComputeFill) and, for backend-owned pipelines
// with a concrete template, in DrawBoundReplay. A recording fake dispatch
// stands in for Vulkan; no loader/device/driver is touched.
//
// Guarded by NATIVE_BACKEND_TEMPLATE_WIRING_TEST_MAIN for the same reason
// as backendTest.cpp: core/kyty globs graphics/**/*.cpp into kyty_gpu, and
// without the guard this TU would add a second main().
//
// Wiring needed (integrator, tests/CMakeLists.txt is NOT edited here): add a
// `native_backend_template_wiring_tests` target mirroring the backend one
// (this TU + backend/nativeBackend.cpp + backend/vulkanBackend.cpp +
// resourceBroker/resourceBroker.cpp + resourceBroker/commandTemplate.cpp +
// production/templateStore.cpp, Vulkan-Headers include dir,
// NATIVE_BACKEND_TEMPLATE_WIRING_TEST_MAIN=1, PASS regex
// "native_backend_template_wiring: ok"). See
// docs/dev/experimental/TEMPLATE_WIRING.md.

#include "graphics/native_backend/backend/vulkanBackend.h"
#include "graphics/native_backend/production/templateStore.h"

#ifdef NATIVE_BACKEND_TEMPLATE_WIRING_TEST_MAIN

#include <cstdint>
#include <cstdio>
#include <filesystem>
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
		std::fprintf(stderr, "native_backend_template_wiring: FAIL: %s\n", what);
	}
}

bool Contains(const std::string& text, const char* needle) {
	return text.find(needle) != std::string::npos;
}

// ---------------------------------------------------------------------------
// Recording fake Vulkan dispatch (creation + composite/compute/draw paths).
// ---------------------------------------------------------------------------

struct FakeVk {
	uintptr_t next = 0x9000;
	int       create_set_layout = 0, destroy_set_layout = 0;
	int       create_layout = 0, destroy_layout = 0;
	int       create_module = 0, destroy_module = 0;
	int       create_graphics = 0, create_compute = 0, destroy_pipeline = 0;
	int       bind_pipeline = 0, bind_sets = 0, set_viewport = 0, set_scissor = 0;
	int       draw = 0, draw_indexed = 0, push_constants = 0, barrier = 0;
	int       begin_rendering = 0, end_rendering = 0, dispatch = 0, dispatch_indirect = 0;

	[[nodiscard]] int recorded_calls() const {
		return bind_pipeline + bind_sets + set_viewport + set_scissor + draw + draw_indexed + push_constants +
		       barrier + begin_rendering + end_rendering + dispatch + dispatch_indirect;
	}
};

FakeVk g_fake;

void* NextHandle() {
	return reinterpret_cast<void*>(static_cast<uintptr_t>(g_fake.next += 0x1000));
}

VkResult FakeCreateSetLayout(VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*,
                             VkDescriptorSetLayout* out) {
	g_fake.create_set_layout += 1;
	*out = reinterpret_cast<VkDescriptorSetLayout>(NextHandle());
	return VK_SUCCESS;
}
void FakeDestroySetLayout(VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks*) {
	g_fake.destroy_set_layout += 1;
}
VkResult FakeCreateLayout(VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*,
                          VkPipelineLayout* out) {
	g_fake.create_layout += 1;
	*out = reinterpret_cast<VkPipelineLayout>(NextHandle());
	return VK_SUCCESS;
}
void FakeDestroyLayout(VkDevice, VkPipelineLayout, const VkAllocationCallbacks*) { g_fake.destroy_layout += 1; }
VkResult FakeCreateModule(VkDevice, const VkShaderModuleCreateInfo*, const VkAllocationCallbacks*,
                          VkShaderModule* out) {
	g_fake.create_module += 1;
	*out = reinterpret_cast<VkShaderModule>(NextHandle());
	return VK_SUCCESS;
}
void FakeDestroyModule(VkDevice, VkShaderModule, const VkAllocationCallbacks*) { g_fake.destroy_module += 1; }
VkResult FakeCreateGraphics(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo*,
                            const VkAllocationCallbacks*, VkPipeline* out) {
	g_fake.create_graphics += 1;
	*out = reinterpret_cast<VkPipeline>(NextHandle());
	return VK_SUCCESS;
}
VkResult FakeCreateCompute(VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo*,
                           const VkAllocationCallbacks*, VkPipeline* out) {
	g_fake.create_compute += 1;
	*out = reinterpret_cast<VkPipeline>(NextHandle());
	return VK_SUCCESS;
}
void FakeDestroyPipeline(VkDevice, VkPipeline, const VkAllocationCallbacks*) { g_fake.destroy_pipeline += 1; }
void FakeBindPipeline(VkCommandBuffer, VkPipelineBindPoint, VkPipeline) { g_fake.bind_pipeline += 1; }
void FakeBindSets(VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t,
                  const VkDescriptorSet*, uint32_t, const uint32_t*) {
	g_fake.bind_sets += 1;
}
void FakeSetViewport(VkCommandBuffer, uint32_t, uint32_t, const VkViewport*) { g_fake.set_viewport += 1; }
void FakeSetScissor(VkCommandBuffer, uint32_t, uint32_t, const VkRect2D*) { g_fake.set_scissor += 1; }
void FakeDraw(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t) { g_fake.draw += 1; }
void FakeDrawIndexed(VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) { g_fake.draw_indexed += 1; }
void FakePushConstants(VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t, uint32_t, const void*) {
	g_fake.push_constants += 1;
}
void FakeBarrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t,
                 const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*, uint32_t,
                 const VkImageMemoryBarrier*) {
	g_fake.barrier += 1;
}
void FakeBeginRendering(VkCommandBuffer, const VkRenderingInfo*) { g_fake.begin_rendering += 1; }
void FakeEndRendering(VkCommandBuffer) { g_fake.end_rendering += 1; }
void FakeDispatch(VkCommandBuffer, uint32_t, uint32_t, uint32_t) { g_fake.dispatch += 1; }
void FakeDispatchIndirect(VkCommandBuffer, VkBuffer, VkDeviceSize) { g_fake.dispatch_indirect += 1; }

VulkanDispatch FakeDispatch() {
	VulkanDispatch d;
	d.create_shader_module         = &FakeCreateModule;
	d.destroy_shader_module        = &FakeDestroyModule;
	d.create_descriptor_set_layout = &FakeCreateSetLayout;
	d.destroy_descriptor_set_layout = &FakeDestroySetLayout;
	d.create_pipeline_layout       = &FakeCreateLayout;
	d.destroy_pipeline_layout      = &FakeDestroyLayout;
	d.create_graphics_pipelines    = &FakeCreateGraphics;
	d.create_compute_pipelines     = &FakeCreateCompute;
	d.destroy_pipeline             = &FakeDestroyPipeline;
	d.cmd_bind_pipeline            = &FakeBindPipeline;
	d.cmd_bind_descriptor_sets     = &FakeBindSets;
	d.cmd_set_viewport             = &FakeSetViewport;
	d.cmd_set_scissor              = &FakeSetScissor;
	d.cmd_draw                     = &FakeDraw;
	d.cmd_draw_indexed             = &FakeDrawIndexed;
	d.cmd_push_constants           = &FakePushConstants;
	d.cmd_pipeline_barrier         = &FakeBarrier;
	d.cmd_begin_rendering          = &FakeBeginRendering;
	d.cmd_end_rendering            = &FakeEndRendering;
	d.cmd_dispatch                 = &FakeDispatch;
	d.cmd_dispatch_indirect        = &FakeDispatchIndirect;
	return d;
}

// ---------------------------------------------------------------------------
// Broker fake (mirrors backendTest.cpp).
// ---------------------------------------------------------------------------

class FakeBackingStore final : public IResourceBackingStore {
public:
	std::unordered_map<uint64_t, BackingResourceInfo> resources;
	[[nodiscard]] std::optional<BackingResourceInfo> QueryResource(uint64_t backing_id) const override {
		const auto it = resources.find(backing_id);
		if (it == resources.end()) return std::nullopt;
		return it->second;
	}
	void Add(uint64_t id, const char* name, ResourceKind kind, const char* format) {
		BackingResourceInfo info;
		info.backing_id = id;
		info.name       = name;
		info.kind       = kind;
		info.size_bytes = 4096;
		info.format_tag = format;
		resources[id]   = std::move(info);
	}
};

VkDevice        FakeDevice() { return reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x1000)); }
VkCommandBuffer FakeCmd() { return reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x2000)); }
VkDescriptorSet FakeSet() { return reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(0x5000)); }
VkImage         FakeImage() { return reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x3000)); }
VkImageView     FakeView() { return reinterpret_cast<VkImageView>(static_cast<uintptr_t>(0x4000)); }

CompositePipelineDesc BaseCompositeDesc() {
	CompositePipelineDesc desc;
	desc.color_format         = VK_FORMAT_B8G8R8A8_SRGB;
	desc.device_tag           = "vendor:test device:1";
	desc.driver_tag           = "vendor:test driver:1";
	desc.feature_set_tag      = "tpl-wiring-v1";
	desc.feature_set_version  = 3;
	desc.queue_family         = 2;
	return desc;
}

ComputePipelineDesc BaseComputeDesc() {
	ComputePipelineDesc desc;
	desc.device_tag          = "vendor:test device:1";
	desc.driver_tag          = "vendor:test driver:1";
	desc.feature_set_tag     = "tpl-wiring-v1";
	desc.feature_set_version = 3;
	desc.queue_family        = 2;
	return desc;
}

CompositeDrawDesc BaseDrawDesc() {
	CompositeDrawDesc draw;
	draw.target_image    = FakeImage();
	draw.target_view     = FakeView();
	draw.width           = 640;
	draw.height          = 480;
	draw.descriptor_set  = FakeSet();
	return draw;
}

TemplateStoreExpectations MatchingExpectations(uint64_t stamp) {
	TemplateStoreExpectations expected;
	expected.device_tag          = "vendor:test device:1";
	expected.driver_tag          = "vendor:test driver:1";
	expected.feature_set_tag     = "tpl-wiring-v1";
	expected.feature_set_version = 3;
	expected.recompiler_stamp    = stamp;
	return expected;
}

PassDesc ComputePass(PassId id, ResourceHandle handle) {
	PassDesc pass;
	pass.id     = id;
	pass.usages = {UsageDeclaration{handle, AccessMode::ReadWrite, PipelineStageAbstract::ComputeShader}};
	return pass;
}

} // namespace

int main() {
	// --- BindingRequirement helpers: schema, stages, concrete pinning. -----
	{
		const CompositePipelineDesc cdesc = BaseCompositeDesc();
		const BindingRequirement    creq  = MakeCompositeBindingRequirement(cdesc);
		Check(creq.name == kCompositeBindingName && !creq.expected_handle.valid() && creq.offset == 0 &&
		          creq.format_tag == "combined_image_sampler" && creq.view_id == 0 &&
		          creq.access == AccessMode::Read && creq.required_owner == BackendOwner::SharedRead &&
		          kCompositeBindingStage == PipelineStageAbstract::FragmentShader,
		      "composite binding requirement: sampled image, Fragment/Read/SharedRead, schema-only");
		const ComputePipelineDesc ctdesc = BaseComputeDesc();
		const BindingRequirement  kreq   = MakeComputeBindingRequirement(ctdesc);
		Check(kreq.name == kComputeBindingName && !kreq.expected_handle.valid() && kreq.offset == 0 &&
		          kreq.format_tag == "storage_buffer" && kreq.view_id == 0 &&
		          kreq.access == AccessMode::ReadWrite && kreq.required_owner == BackendOwner::Native &&
		          kComputeBindingStage == PipelineStageAbstract::ComputeShader,
		      "compute binding requirement: storage buffer, Compute/ReadWrite/Native, schema-only");
		const ResourceHandle pinned{77, 5};
		Check(MakeComputeBindingRequirement(ctdesc, pinned).expected_handle == pinned,
		      "compute binding requirement carries a concrete pinned handle");
		const CommandTemplate ctmpl = MakeCompositeCommandTemplate(cdesc);
		Check(ctmpl.key == MakeCompositeTemplateKey(cdesc) && ctmpl.template_version == 1 &&
		          ctmpl.bindings.size() == 1 && ctmpl.bindings[0].name == kCompositeBindingName,
		      "composite command template: Make*TemplateKey + one binding, version 1");
		const CommandTemplate ktmpl = MakeComputeCommandTemplate(ctdesc, pinned);
		Check(ktmpl.key == MakeComputeTemplateKey(ctdesc) && ktmpl.template_version == 1 &&
		          ktmpl.bindings.size() == 1 && ktmpl.bindings[0].expected_handle == pinned,
		      "compute command template: Make*TemplateKey + pinned binding, version 1");
	}

	// --- Store absent: old behavior preserved exactly. ---------------------
	{
		FakeBackingStore backing;
		backing.Add(40, "dst_ssbo", ResourceKind::Buffer, "R32_UINT");
		backing.Add(41, "src_image", ResourceKind::Image, "B8G8R8A8_SRGB");
		backing.Add(42, "dst_image", ResourceKind::Image, "B8G8R8A8_SRGB");
		ResourceBroker broker(backing);
		const auto       dst_buf = broker.AttachResource(40);
		const auto       src_img = broker.AttachResource(41);
		const auto       dst_img = broker.AttachResource(42);
		Check(dst_buf.ok && src_img.ok && dst_img.ok, "absent-store: attach resources");
		g_fake = FakeVk{};
		VulkanBackend backend(FakeDevice(), FakeDispatch(), broker);
		Check(!backend.HasTemplateStore(), "absent-store: no template store configured");
		const auto compute = backend.CreateComputePipeline(BaseComputeDesc());
		const auto composite = backend.CreateCompositePipeline(BaseCompositeDesc());
		Check(compute.ok && composite.ok, "absent-store: pipeline creation succeeds as before");
		Check(backend.BeginPass(ComputePass(PassId{1}, dst_buf.value)).ok &&
		          backend.RecordComputeFill(FakeCmd(), compute.value, FakeSet(), 64, 7).ok &&
		          backend.EndPass().ok,
		      "absent-store: RecordComputeFill records as before");
		// A generation bump is not checked without a store (old behavior).
		Check(broker.DetachResource(dst_buf.value).ok, "absent-store: detach dst for bump");
		const auto dst_gen2 = broker.AttachResource(40);
		Check(dst_gen2.ok && dst_gen2.value.generation == dst_buf.value.generation + 1,
		      "absent-store: generation bumped to gen2");
		Check(backend.BeginPass(ComputePass(PassId{2}, dst_gen2.value)).ok &&
		          backend.RecordComputeFill(FakeCmd(), compute.value, FakeSet(), 64, 7).ok &&
		          backend.EndPass().ok,
		      "absent-store: gen2 record still succeeds (no validation without store)");
		PassDesc cpass;
		cpass.id     = PassId{3};
		cpass.usages = {UsageDeclaration{src_img.value, AccessMode::Read, PipelineStageAbstract::FragmentShader},
		                UsageDeclaration{dst_img.value, AccessMode::Write,
		                                 PipelineStageAbstract::ColorAttachmentOutput}};
		Check(backend.BeginPass(cpass).ok &&
		          backend.RecordCompositeDraw(FakeCmd(), composite.value, BaseDrawDesc()).ok &&
		          backend.EndPass().ok,
		      "absent-store: RecordCompositeDraw records as before");
	}

	// --- Creation saves + disk round-trip; seeded concrete preserved. ------
	const std::filesystem::path dir =
	    std::filesystem::temp_directory_path() / "kyty-native-backend-template-wiring-test";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	Check(!ec, "wiring: temp dir created");
	const std::filesystem::path store_path = dir / "templates.kytpl";
	constexpr uint64_t          kStamp    = 0x7e57u;

	{
		FakeBackingStore backing;
		backing.Add(40, "dst_ssbo", ResourceKind::Buffer, "R32_UINT");
		backing.Add(41, "src_image", ResourceKind::Image, "B8G8R8A8_SRGB");
		backing.Add(42, "dst_image", ResourceKind::Image, "B8G8R8A8_SRGB");
		ResourceBroker broker(backing);
		const auto       dst_buf = broker.AttachResource(40);
		const auto       src_img = broker.AttachResource(41);
		const auto       dst_img = broker.AttachResource(42);
		Check(dst_buf.ok && src_img.ok && dst_img.ok, "round-trip: attach resources");
		const ResourceHandle handle = dst_buf.value;

		// Pre-seed a concrete compute template (gen1 handle + backing format).
		TemplateStore store;
		CommandTemplate seeded = MakeComputeCommandTemplate(BaseComputeDesc(), handle);
		seeded.template_version       = 7;
		seeded.bindings[0].format_tag = "R32_UINT";
		store.Upsert(seeded);
		Check(store.size() == 1 && store.Find(seeded.key) != nullptr, "round-trip: concrete template seeded");

		g_fake = FakeVk{};
		VulkanBackend backend(FakeDevice(), FakeDispatch(), broker);
		backend.SetTemplateStore(&store, store_path, kStamp);
		Check(backend.HasTemplateStore() && backend.GetTemplateStore() == &store,
		      "round-trip: store configured via setter");

		const auto compute = backend.CreateComputePipeline(BaseComputeDesc());
		Check(compute.ok, "round-trip: compute creation succeeds with store set");
		const CommandTemplate* saved_compute = store.Find(compute.value.template_key);
		Check(saved_compute != nullptr && store.size() == 1,
		      "round-trip: creation upserts by key (no duplicate) preserving the seeded template");
		if (saved_compute != nullptr) {
			Check(saved_compute->bindings.size() == 1 &&
			          saved_compute->bindings[0].expected_handle == handle &&
			          saved_compute->bindings[0].format_tag == "R32_UINT" &&
			          saved_compute->bindings[0].access == AccessMode::ReadWrite &&
			          saved_compute->template_version == 7,
			      "round-trip: seeded concrete handle/format/version preserved across schema save");
		}
		Check(backend.LastTemplateStoreSave().ok, "round-trip: disk save after creation succeeded");
		Check(std::filesystem::exists(store_path), "round-trip: store file written at configured path");

		const auto composite = backend.CreateCompositePipeline(BaseCompositeDesc());
		Check(composite.ok && store.size() == 2, "round-trip: composite creation appends second template");

		const auto loaded = LoadTemplateStore(store_path, MatchingExpectations(kStamp));
		Check(loaded.ok && loaded.templates.size() == 2, "round-trip: disk store loads with matching stamps");
		bool saw_compute = false, saw_composite = false;
		for (const CommandTemplate& tmpl : loaded.templates) {
			if (tmpl.key == compute.value.template_key) {
				saw_compute = true;
				Check(tmpl.bindings.size() == 1 && tmpl.bindings[0].expected_handle == handle &&
				          tmpl.bindings[0].name == kComputeBindingName &&
				          tmpl.bindings[0].access == AccessMode::ReadWrite,
				      "round-trip: loaded compute template verbatim (handle pinned)");
			}
			if (tmpl.key == composite.value.template_key) {
				saw_composite = true;
				Check(tmpl.bindings.size() == 1 && !tmpl.bindings[0].expected_handle.valid() &&
				          tmpl.bindings[0].name == kCompositeBindingName &&
				          tmpl.bindings[0].access == AccessMode::Read,
				      "round-trip: loaded composite template is the schema template");
			}
		}
		Check(saw_compute && saw_composite, "round-trip: both pipeline keys present after load");

		// Stamp mismatch still rejects the backend-written store.
		TemplateStoreExpectations wrong = MatchingExpectations(kStamp);
		wrong.device_tag                  = "vendor:other device:9";
		const auto                        rejected = LoadTemplateStore(store_path, wrong);
		Check(!rejected.ok && rejected.has_reason(TemplateStoreMismatchReason::DeviceMismatch),
		      "round-trip: backend-written store rejects wrong device stamp");

		// Validate-pass: concrete compute template against its live pass.
		g_fake = FakeVk{};
		Check(backend.BeginPass(ComputePass(PassId{11}, handle)).ok, "validate-pass: compute BeginPass gen1");
		Check(backend.RecordComputeFill(FakeCmd(), compute.value, FakeSet(), 128, 3).ok && g_fake.dispatch == 1,
		      "validate-pass: RecordComputeFill passes validation and records");
		Check(backend.EndPass().ok, "validate-pass: compute EndPass");

		// Validate-pass: schema-only composite template instantiated from pass.
		PassDesc cpass;
		cpass.id     = PassId{12};
		cpass.usages = {UsageDeclaration{src_img.value, AccessMode::Read, PipelineStageAbstract::FragmentShader},
		                UsageDeclaration{dst_img.value, AccessMode::Write,
		                                 PipelineStageAbstract::ColorAttachmentOutput}};
		Check(backend.BeginPass(cpass).ok, "validate-pass: composite BeginPass");
		Check(backend.RecordCompositeDraw(FakeCmd(), composite.value, BaseDrawDesc()).ok && g_fake.draw == 1,
		      "validate-pass: RecordCompositeDraw passes validation (schema instantiated) and records");
		Check(backend.EndPass().ok, "validate-pass: composite EndPass");
	}

	// --- Generation bump: StaleGeneration rejection, zero recorded calls. --
	{
		FakeBackingStore backing;
		backing.Add(40, "dst_ssbo", ResourceKind::Buffer, "R32_UINT");
		ResourceBroker broker(backing);
		const auto       attached = broker.AttachResource(40);
		Check(attached.ok, "stale: attach gen1");
		const ResourceHandle gen1 = attached.value;

		TemplateStore store;
		CommandTemplate seeded = MakeComputeCommandTemplate(BaseComputeDesc(), gen1);
		seeded.bindings[0].format_tag = "R32_UINT";
		store.Upsert(seeded);

		g_fake = FakeVk{};
		VulkanBackend backend(FakeDevice(), FakeDispatch(), broker);
		backend.SetTemplateStore(&store, {}, 0); // in-memory only: no disk path
		const auto compute = backend.CreateComputePipeline(BaseComputeDesc());
		Check(compute.ok, "stale: compute creation with seeded store succeeds");

		Check(broker.DetachResource(gen1).ok, "stale: detach gen1");
		const auto gen2 = broker.AttachResource(40);
		Check(gen2.ok && gen2.value.generation == gen1.generation + 1, "stale: re-attach at gen2");

		Check(backend.BeginPass(ComputePass(PassId{21}, gen2.value)).ok, "stale: BeginPass with gen2 succeeds");
		g_fake = FakeVk{};
		const BackendStatus status = backend.RecordComputeFill(FakeCmd(), compute.value, FakeSet(), 64, 1);
		Check(!status.ok && status.error == BackendError::BrokerFailure && Contains(status.message, "StaleGeneration"),
		      "stale: RecordComputeFill rejects gen2 pass against gen1 template (BrokerFailure/StaleGeneration)");
		Check(g_fake.recorded_calls() == 0, "stale: rejected RecordComputeFill recorded nothing");
		Check(backend.EndPass().ok, "stale: EndPass after rejection");

		// Stream-replay twin does not re-validate: record-time validation is
		// RecordComputeFill's job (documented host/replay split).
		g_fake = FakeVk{};
		Check(backend.RecordComputeFillReplay(FakeCmd(), compute.value, FakeSet(), 64, 1).ok &&
		          g_fake.dispatch == 1,
		      "stale: RecordComputeFillReplay after EndPass records without re-validating (trusted stream record)");
	}

	// --- DrawBoundReplay: concrete owned template re-validated at record. --
	{
		FakeBackingStore backing;
		backing.Add(41, "src_image", ResourceKind::Image, "B8G8R8A8_SRGB");
		ResourceBroker broker(backing);
		const auto       attached = broker.AttachResource(41);
		Check(attached.ok, "bound-replay: attach src gen1");
		const ResourceHandle gen1 = attached.value;

		TemplateStore store;
		CommandTemplate seeded = MakeCompositeCommandTemplate(BaseCompositeDesc(), gen1);
		seeded.bindings[0].format_tag = "B8G8R8A8_SRGB";
		store.Upsert(seeded);

		g_fake = FakeVk{};
		VulkanBackend backend(FakeDevice(), FakeDispatch(), broker);
		backend.SetTemplateStore(&store, {}, 0);
		const auto composite = backend.CreateCompositePipeline(BaseCompositeDesc());
		Check(composite.ok, "bound-replay: composite creation succeeds");

		g_fake = FakeVk{};
		Check(backend.DrawBoundReplay(FakeCmd(), composite.value.pipeline, composite.value.layout, 3, 1, 0, 0).ok &&
		          g_fake.bind_pipeline == 1 && g_fake.draw == 1,
		      "bound-replay: valid concrete template records bind+draw outside a pass");

		const auto guest_pipeline = reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(0xABCDE000));
		const auto guest_layout   = reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(0xABCDF000));
		g_fake = FakeVk{};
		Check(backend.DrawBoundReplay(FakeCmd(), guest_pipeline, guest_layout, 3, 1, 0, 0).ok && g_fake.draw == 1,
		      "bound-replay: non-owned guest pipeline keeps old behavior (no stored template)");

		Check(broker.DetachResource(gen1).ok, "bound-replay: detach src gen1");
		const auto gen2 = broker.AttachResource(41);
		Check(gen2.ok && gen2.value.generation == gen1.generation + 1, "bound-replay: src re-attached at gen2");
		g_fake = FakeVk{};
		const BackendStatus status =
		    backend.DrawBoundReplay(FakeCmd(), composite.value.pipeline, composite.value.layout, 3, 1, 0, 0);
		Check(!status.ok && status.error == BackendError::BrokerFailure && Contains(status.message, "StaleGeneration"),
		      "bound-replay: bumped generation rejects DrawBoundReplay (BrokerFailure/StaleGeneration)");
		Check(g_fake.recorded_calls() == 0, "bound-replay: rejected DrawBoundReplay recorded nothing");
	}

	// --- Store configured but pipeline predates it: fail closed. ----------
	{
		FakeBackingStore backing;
		backing.Add(40, "dst_ssbo", ResourceKind::Buffer, "R32_UINT");
		ResourceBroker broker(backing);
		const auto       attached = broker.AttachResource(40);
		Check(attached.ok, "missing-template: attach dst");
		g_fake = FakeVk{};
		VulkanBackend backend(FakeDevice(), FakeDispatch(), broker);
		const auto compute = backend.CreateComputePipeline(BaseComputeDesc());
		Check(compute.ok, "missing-template: creation before SetTemplateStore succeeds");
		TemplateStore store;
		backend.SetTemplateStore(&store, {}, 0);
		Check(backend.BeginPass(ComputePass(PassId{31}, attached.value)).ok, "missing-template: BeginPass");
		g_fake = FakeVk{};
		const BackendStatus status = backend.RecordComputeFill(FakeCmd(), compute.value, FakeSet(), 64, 1);
		Check(!status.ok && status.error == BackendError::BrokerFailure && Contains(status.message, "no stored template"),
		      "missing-template: record with configured store but no template fails closed");
		Check(g_fake.recorded_calls() == 0, "missing-template: rejected record recorded nothing");
		Check(backend.EndPass().ok, "missing-template: EndPass");
		// Clearing the store restores the old behavior.
		backend.SetTemplateStore(nullptr, {});
		Check(!backend.HasTemplateStore() && backend.BeginPass(ComputePass(PassId{32}, attached.value)).ok &&
		          backend.RecordComputeFill(FakeCmd(), compute.value, FakeSet(), 64, 1).ok && backend.EndPass().ok,
		      "missing-template: SetTemplateStore(nullptr) restores pre-wiring behavior");
	}

	// --- TEMPLATE-FIX-A2 (a): direct ValidateComputeFillTemplate call. -----
	{
		FakeBackingStore backing;
		backing.Add(40, "dst_ssbo", ResourceKind::Buffer, "R32_UINT");
		ResourceBroker broker(backing);
		const auto       attached = broker.AttachResource(40);
		Check(attached.ok, "fix-a2(a): attach gen1");
		const ResourceHandle handle = attached.value;

		TemplateStore    store;
		CommandTemplate seeded = MakeComputeCommandTemplate(BaseComputeDesc(), handle);
		seeded.template_version       = 7;
		seeded.bindings[0].format_tag = "R32_UINT";
		store.Upsert(seeded);

		g_fake = FakeVk{};
		VulkanBackend backend(FakeDevice(), FakeDispatch(), broker);
		backend.SetTemplateStore(&store, {}, 0);
		const auto compute = backend.CreateComputePipeline(BaseComputeDesc());
		Check(compute.ok, "fix-a2(a): compute creation with seeded concrete store succeeds");

		// TEMPLATE-FIX-A2 (minor3 guards): outside a pass -> NotInPass.
		const BackendStatus outside =
		    backend.ValidateComputeFillTemplate(compute.value); // TEMPLATE-FIX-A2
		Check(!outside.ok && outside.error == BackendError::NotInPass, // TEMPLATE-FIX-A2
		      "fix-a2(a): direct validate outside pass returns NotInPass"); // TEMPLATE-FIX-A2

		Check(backend.BeginPass(ComputePass(PassId{41}, handle)).ok, "fix-a2(a): BeginPass gen1");
		Check(backend.ValidateComputeFillTemplate(compute.value).ok, // TEMPLATE-FIX-A2
		      "fix-a2(a): direct ValidateComputeFillTemplate succeeds on seeded concrete template"); // TEMPLATE-FIX-A2
		// TEMPLATE-FIX-A2 (minor3 guards): invalid pipeline inside a pass.
		const BackendStatus invalid = backend.ValidateComputeFillTemplate(ComputePipeline{}); // TEMPLATE-FIX-A2
		Check(!invalid.ok && invalid.error == BackendError::PipelineInvalid, // TEMPLATE-FIX-A2
		      "fix-a2(a): direct validate with invalid pipeline returns PipelineInvalid"); // TEMPLATE-FIX-A2
		Check(backend.EndPass().ok, "fix-a2(a): EndPass");
	}

	// --- TEMPLATE-FIX-A2 (b): compute SCHEMA-only publishes + validates. ---
	{
		FakeBackingStore backing;
		backing.Add(40, "dst_ssbo", ResourceKind::Buffer, "R32_UINT");
		ResourceBroker broker(backing);
		const auto       attached = broker.AttachResource(40);
		Check(attached.ok, "fix-a2(b): attach gen1");
		const ResourceHandle handle = attached.value;

		TemplateStore store;
		CommandTemplate schema = MakeComputeCommandTemplate(BaseComputeDesc()); // schema-only: invalid handle
		Check(schema.bindings.size() == 1 && !schema.bindings[0].expected_handle.valid(),
		      "fix-a2(b): seeded compute template is schema-only");
		store.Upsert(schema);
		Check(store.size() == 1, "fix-a2(b): schema template seeded");

		g_fake = FakeVk{};
		VulkanBackend backend(FakeDevice(), FakeDispatch(), broker);
		backend.SetTemplateStore(&store, {}, 0);
		const auto compute = backend.CreateComputePipeline(BaseComputeDesc());
		Check(compute.ok, "fix-a2(b): compute creation succeeds");
		const CommandTemplate* stored = store.Find(compute.value.template_key);
		Check(stored != nullptr && stored->bindings.size() == 1 &&
		          !stored->bindings[0].expected_handle.valid(),
		      "fix-a2(b): creation publishes the schema template (still invalid handle)");

		Check(backend.BeginPass(ComputePass(PassId{42}, handle)).ok, "fix-a2(b): BeginPass gen1");
		Check(backend.ValidateComputeFillTemplate(compute.value).ok, // TEMPLATE-FIX-A2
		      "fix-a2(b): schema-only template validates via direct wrapper (pass instantiation)");
		g_fake = FakeVk{};
		Check(backend.RecordComputeFill(FakeCmd(), compute.value, FakeSet(), 128, 3).ok && g_fake.dispatch == 1,
		      "fix-a2(b): RecordComputeFill passes validation (schema instantiated) and records");
		Check(backend.EndPass().ok, "fix-a2(b): EndPass");
	}

	// --- TEMPLATE-FIX-A2 (c): M2 stale-at-create degrades to schema. -------
	{
		FakeBackingStore backing;
		backing.Add(40, "dst_ssbo", ResourceKind::Buffer, "R32_UINT");
		ResourceBroker broker(backing);
		const auto       attached = broker.AttachResource(40);
		Check(attached.ok, "fix-a2(c): attach gen1");
		const ResourceHandle gen1 = attached.value;

		TemplateStore    store;
		CommandTemplate seeded = MakeComputeCommandTemplate(BaseComputeDesc(), gen1);
		seeded.template_version       = 7;
		seeded.bindings[0].format_tag = "R32_UINT";
		store.Upsert(seeded);

		// Bump generation before any creation: detach gen1, re-attach at gen2.
		Check(broker.DetachResource(gen1).ok, "fix-a2(c): detach gen1");
		const auto gen2 = broker.AttachResource(40);
		Check(gen2.ok && gen2.value.generation == gen1.generation + 1, "fix-a2(c): re-attach at gen2");

		g_fake = FakeVk{};
		VulkanBackend backend(FakeDevice(), FakeDispatch(), broker);
		backend.SetTemplateStore(&store, {}, 0);
		const auto compute = backend.CreateComputePipeline(BaseComputeDesc()); // Persist-on-create path
		Check(compute.ok, "fix-a2(c): compute creation after gen bump succeeds");
		const CommandTemplate* stored = store.Find(compute.value.template_key);
		Check(stored != nullptr && stored->bindings.size() == 1 &&
		          !stored->bindings[0].expected_handle.valid() && stored->template_version == 1,
		      "fix-a2(c): stale concrete binding degrades to schema on create (not preserved)");
	}

	// --- TEMPLATE-FIX-A2 (d): Upsert cap + SaveTemplateStore backstop. -----
	{
		const std::filesystem::path cap_path = dir / "cap-templates.kytpl"; // TEMPLATE-FIX-A2
		TemplateStore               store;
		const CommandTemplate       good = MakeComputeCommandTemplate(BaseComputeDesc());
		store.Upsert(good);
		Check(store.size() == 1, "fix-a2(d): good template seeded");
		Check(store.SaveToDisk(cap_path, kStamp).ok, "fix-a2(d): good store saves to disk");
		const auto loaded_good = LoadTemplateStore(cap_path, MatchingExpectations(kStamp));
		Check(loaded_good.ok && loaded_good.templates.size() == 1, "fix-a2(d): good store loads");

		CommandTemplate oversized_same = good;
		oversized_same.bindings.resize(1025);
		Check(oversized_same.bindings.size() == 1025, "fix-a2(d): oversized fixture has 1025 bindings");
		store.Upsert(oversized_same); // TEMPLATE-FIX-A2: rejected (void no-op)
		const auto after_same = store.FindCopy(good.key);
		Check(store.size() == 1 && after_same.has_value() && after_same->bindings.size() == 1,
		      "fix-a2(d): oversized same-key Upsert rejected, stored template unchanged");

		CommandTemplate oversized_new = oversized_same;
		oversized_new.key.pipeline_state_hash ^= 0xA2A2ULL;
		store.Upsert(oversized_new); // TEMPLATE-FIX-A2: rejected (void no-op)
		Check(store.size() == 1 && store.Find(oversized_new.key) == nullptr,
		      "fix-a2(d): oversized new-key Upsert rejected, store size unchanged");

		const auto refused = SaveTemplateStore(cap_path, {oversized_same}, kStamp); // TEMPLATE-FIX-A2: serialize backstop
		Check(!refused.ok && refused.has_reason(TemplateStoreMismatchReason::Malformed),
		      "fix-a2(d): SaveTemplateStore refuses oversized template (Malformed)");
		const auto loaded_after = LoadTemplateStore(cap_path, MatchingExpectations(kStamp));
		Check(loaded_after.ok && loaded_after.templates.size() == 1,
		      "fix-a2(d): on-disk store unchanged and still loadable after refusal");
		Check(store.SaveToDisk(cap_path, kStamp).ok, "fix-a2(d): store still saves after rejected upserts");
		const auto loaded_final = LoadTemplateStore(cap_path, MatchingExpectations(kStamp));
		Check(loaded_final.ok && loaded_final.templates.size() == 1 &&
		          loaded_final.templates[0].key == good.key,
		      "fix-a2(d): final saved store loadable with the good template only");
	}

	std::error_code cleanup_ec;
	std::filesystem::remove_all(dir, cleanup_ec);

	std::printf("native_backend_template_wiring: %s (%d checks, %d failures)\n",
	            g_failures == 0 ? "ok" : "FAILED", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_TEMPLATE_WIRING_TEST_MAIN
