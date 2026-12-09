// GPU-free unit tests for the Phase 2 composite PoC backend skeleton.
// No Vulkan loader, device or dispatch simulation: the backend is built with
// an empty dispatch table, so every check exercises input validation,
// broker ownership around a pass, template-key stability, or failure paths
// that must return before any Vulkan entry point is touched.
//
// Guarded by NATIVE_BACKEND_BACKEND_TEST_MAIN for the same reason as
// resourceBrokerTest.cpp: core/kyty/CMakeLists.txt globs graphics/**/*.cpp
// into kyty_gpu, and without the guard this TU would add a second main().

#include "graphics/native_backend/backend/compositeShaders.h"
#include "graphics/native_backend/backend/vulkanBackend.h"

#ifdef NATIVE_BACKEND_BACKEND_TEST_MAIN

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
		std::fprintf(stderr, "native_backend_backend: FAIL: %s\n", what);
	}
}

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
	info.name       = name;
	info.kind       = kind;
	info.size_bytes = 4096;
	info.format_tag = format;
	return info;
}

CompositePipelineDesc BaseDesc() {
	CompositePipelineDesc desc;
	desc.color_format = VK_FORMAT_B8G8R8A8_SRGB;
	desc.device_tag   = "device-uuid-A";
	desc.driver_tag   = "driver-1";
	return desc;
}

VkDevice FakeDevice() { return reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x1000)); }
VkCommandBuffer FakeCmd() { return reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x2000)); }
VkImage FakeImage() { return reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x3000)); }
VkImageView FakeView() { return reinterpret_cast<VkImageView>(static_cast<uintptr_t>(0x4000)); }
VkDescriptorSet FakeSet() { return reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(0x5000)); }

CompositePipeline FakePipeline() {
	CompositePipeline pipeline;
	pipeline.set_layout = reinterpret_cast<VkDescriptorSetLayout>(static_cast<uintptr_t>(0x6000));
	pipeline.layout     = reinterpret_cast<VkPipelineLayout>(static_cast<uintptr_t>(0x7000));
	pipeline.pipeline   = reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(0x8000));
	return pipeline;
}

bool PipelineFailsWith(const CompositePipelineResult& result, BackendError error) {
	return !result.ok && result.error == error;
}

} // namespace

int main() {
	Check(SpirVWordsValid(std::span<const uint32_t>(kCompositeVertexSpirV, kCompositeVertexSpirVCount)),
	      "embedded vertex SPIR-V has valid header");
	Check(SpirVWordsValid(std::span<const uint32_t>(kCompositeFragmentSpirV, kCompositeFragmentSpirVCount)),
	      "embedded fragment SPIR-V has valid header");
	Check(HashWords(std::span<const uint32_t>(kCompositeVertexSpirV, kCompositeVertexSpirVCount)) !=
	              HashWords(std::span<const uint32_t>(kCompositeFragmentSpirV, kCompositeFragmentSpirVCount)),
	      "embedded vertex/fragment SPIR-V differ");
	Check(kCompositeVertexSpirVCount > 5 && kCompositeFragmentSpirVCount > 5, "embedded SPIR-V non-trivial size");
	Check(!SpirVWordsValid({}), "empty SPIR-V rejected");
	Check(!SpirVWordsValid(std::array<uint32_t, 1>{0x07230203u}), "truncated SPIR-V rejected");
	Check(!SpirVWordsValid(std::array<uint32_t, 5>{0xdeadbeefu, 0, 0, 0, 0}), "bad-magic SPIR-V rejected");
	Check(HashWords(std::span<const uint32_t>(kCompositeVertexSpirV, kCompositeVertexSpirVCount)) ==
	              HashWords(std::span<const uint32_t>(kCompositeVertexSpirV, kCompositeVertexSpirVCount)),
	      "SPIR-V hash stable");

	Check(!CompositeEnvValueEnabled(nullptr) && !CompositeEnvValueEnabled("") &&
	              !CompositeEnvValueEnabled("0") && CompositeEnvValueEnabled("1"),
	      "env gate default off, nonzero enables");

	{
		const TemplateKey a = MakeCompositeTemplateKey(BaseDesc());
		const TemplateKey b = MakeCompositeTemplateKey(BaseDesc());
		Check(a == b, "composite template key stable for identical desc");
		CompositePipelineDesc changed = BaseDesc();
		changed.color_format          = VK_FORMAT_R8G8B8A8_SRGB;
		Check(MakeCompositeTemplateKey(changed).pipeline_state_hash != a.pipeline_state_hash,
		      "template key reacts to color format");
		changed          = BaseDesc();
		changed.device_tag = "device-uuid-B";
		const TemplateKey device_changed = MakeCompositeTemplateKey(changed);
		Check(device_changed.pipeline_state_hash == a.pipeline_state_hash &&
		              device_changed.device_tag != a.device_tag,
		      "device tag is a key field, not hashed into pipeline state");
		changed                   = BaseDesc();
		changed.feature_set_version += 1;
		Check(MakeCompositeTemplateKey(changed).feature_set_version == a.feature_set_version + 1,
		      "feature-set version carried in key");
		CompositePipelineDesc with_words = BaseDesc();
		with_words.vertex_spirv          = std::span<const uint32_t>(kCompositeVertexSpirV, kCompositeVertexSpirVCount);
		with_words.fragment_spirv        = std::span<const uint32_t>(kCompositeFragmentSpirV, kCompositeFragmentSpirVCount);
		Check(MakeCompositeTemplateKey(with_words).pipeline_state_hash == a.pipeline_state_hash,
		      "empty SPIR-V spans (embedded defaults) hash identically to explicit embedded words");
	}

	FakeBackingStore backing;
	backing.Add(MakeInfo(20, "source_tex", ResourceKind::Image, "B8G8R8A8_SRGB"));
	backing.Add(MakeInfo(30, "swapchain_image", ResourceKind::Image, "B8G8R8A8_SRGB"));
	ResourceBroker broker(backing);
	const auto    src_attached = broker.AttachResource(20);
	const auto    dst_attached = broker.AttachResource(30);
	Check(src_attached.ok && dst_attached.ok, "attach composite source/target");
	const ResourceHandle src = src_attached.value;
	const ResourceHandle dst = dst_attached.value;

	VulkanBackend backend(FakeDevice(), VulkanDispatch{}, broker);
	VulkanBackend no_device_backend(VK_NULL_HANDLE, VulkanDispatch{}, broker);
	Check(PipelineFailsWith(no_device_backend.CreateCompositePipeline(BaseDesc()), BackendError::InvalidArgument),
	      "pipeline creation with null device rejected");
	{
		CompositePipelineDesc bad = BaseDesc();
		bad.color_format          = VK_FORMAT_UNDEFINED;
		Check(PipelineFailsWith(backend.CreateCompositePipeline(bad), BackendError::InvalidArgument),
		      "pipeline creation with UNDEFINED format rejected");
	}
	{
		constexpr std::array<uint32_t, 5> bad_words{1, 0, 0, 0, 0};
		CompositePipelineDesc bad = BaseDesc();
		bad.vertex_spirv          = bad_words;
		Check(PipelineFailsWith(backend.CreateCompositePipeline(bad), BackendError::InvalidSpirV),
		      "pipeline creation with bad vertex SPIR-V rejected");
		bad              = BaseDesc();
		bad.fragment_spirv = bad_words;
		Check(PipelineFailsWith(backend.CreateCompositePipeline(bad), BackendError::InvalidSpirV),
		      "pipeline creation with bad fragment SPIR-V rejected");
		bad             = BaseDesc();
		bad.vertex_entry = "";
		Check(PipelineFailsWith(backend.CreateCompositePipeline(bad), BackendError::InvalidArgument),
		      "pipeline creation with empty entry point rejected");
	}
	Check(PipelineFailsWith(backend.CreateCompositePipeline(BaseDesc()), BackendError::MissingDispatch),
	      "valid inputs with empty dispatch fail as MissingDispatch before any Vulkan call");
	{
		CompositePipeline invalid;
		backend.DestroyCompositePipeline(invalid);
		Check(!invalid.valid(), "destroying an invalid pipeline is a no-op");
	}

	Check(!backend.InPass() && !backend.EndPass().ok && backend.EndPass().error == BackendError::NotInPass,
	      "EndPass without BeginPass rejected (no pass held)");
	{
		CompositeDrawDesc draw;
		draw.target_image    = FakeImage();
		draw.target_view     = FakeView();
		draw.width           = 640;
		draw.height          = 480;
		draw.descriptor_set  = FakeSet();
		const BackendStatus status = backend.RecordCompositeDraw(FakeCmd(), FakePipeline(), draw);
		Check(!status.ok && status.error == BackendError::NotInPass, "RecordCompositeDraw outside a pass rejected");
	}

	PassDesc pass;
	pass.id      = PassId{7};
	pass.usages  = {
        UsageDeclaration{src, AccessMode::Read, PipelineStageAbstract::FragmentShader},
        UsageDeclaration{dst, AccessMode::Write, PipelineStageAbstract::ColorAttachmentOutput},
    };
	Check(backend.BeginPass(pass).ok && backend.InPass(), "BeginPass acquires composite resources");
	Check(!backend.BeginPass(pass).ok, "second BeginPass while active rejected");
	{
		const auto src_info = broker.Lookup(src);
		const auto dst_info = broker.Lookup(dst);
		Check(src_info.has_value() && src_info->owner == BackendOwner::SharedRead && src_info->ref_count == 1,
		      "source held SharedRead during pass");
		Check(dst_info.has_value() && dst_info->owner == BackendOwner::Native && dst_info->ref_count == 1,
		      "target held Native-exclusive during pass");
		const auto clash = broker.Acquire(pass.id, dst, BackendOwner::Fallback);
		Check(!clash.ok && clash.error == BrokerError::DoubleOwnership, "fallback cannot take target mid-pass");
	}

	Check(backend.DrawIndirect(FakeCmd(), VK_NULL_HANDLE, 0, 1, 16).error == BackendError::NotImplemented &&
	              backend.Dispatch(FakeCmd(), 1, 1, 1).error != BackendError::NotImplemented &&
	              backend.DispatchIndirect(FakeCmd(), VK_NULL_HANDLE, 0).error != BackendError::NotImplemented &&
	              backend.Resolve(FakeCmd(), VK_NULL_HANDLE, VK_NULL_HANDLE).error == BackendError::NotImplemented &&
	              backend.Copy(FakeCmd(), VK_NULL_HANDLE, VK_NULL_HANDLE).error == BackendError::NotImplemented &&
	              backend.Present(FakeCmd()).error == BackendError::NotImplemented,
	      "non-composite pass ops report NotImplemented in the skeleton");

	const CompositePipeline pipeline = FakePipeline();
	Check(backend.BindPipeline(nullptr, pipeline).error == BackendError::InvalidArgument, "BindPipeline null cmd rejected");
	Check(backend.BindPipeline(FakeCmd(), CompositePipeline{}).error == BackendError::PipelineInvalid,
	      "BindPipeline invalid pipeline rejected");
	Check(backend.BindPipeline(FakeCmd(), pipeline).error == BackendError::MissingDispatch,
	      "BindPipeline with empty dispatch fails before Vulkan call");
	Check(backend.Draw(FakeCmd(), DrawDesc{0, 1, 0, 0}).error == BackendError::InvalidArgument,
	      "Draw with zero vertices rejected");
	Check(backend.Draw(FakeCmd(), DrawDesc{3, 1, 0, 0}).error == BackendError::MissingDispatch,
	      "Draw with empty dispatch fails before Vulkan call");
	Check(backend.PushConstants(FakeCmd(), pipeline.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
	                            std::array<uint8_t, 3>{1, 2, 3})
	              .error == BackendError::InvalidArgument,
	      "PushConstants with non-multiple-of-4 size rejected");
	Check(backend.Barrier(nullptr, ImageBarrierDesc{}).error == BackendError::InvalidArgument,
	      "Barrier null cmd rejected");

	{
		CompositeDrawDesc draw;
		draw.target_image   = FakeImage();
		draw.target_view    = FakeView();
		draw.width          = 640;
		draw.height         = 480;
		draw.descriptor_set = FakeSet();
		Check(backend.RecordCompositeDraw(nullptr, pipeline, draw).error == BackendError::InvalidArgument,
		      "RecordCompositeDraw null cmd rejected");
		Check(backend.RecordCompositeDraw(FakeCmd(), CompositePipeline{}, draw).error == BackendError::PipelineInvalid,
		      "RecordCompositeDraw invalid pipeline rejected");
		CompositeDrawDesc bad      = draw;
		bad.target_view            = VK_NULL_HANDLE;
		Check(backend.RecordCompositeDraw(FakeCmd(), pipeline, bad).error == BackendError::InvalidArgument,
		      "RecordCompositeDraw null target view rejected");
		bad           = draw;
		bad.height    = 0;
		Check(backend.RecordCompositeDraw(FakeCmd(), pipeline, bad).error == BackendError::InvalidArgument,
		      "RecordCompositeDraw zero extent rejected");
		bad                 = draw;
		bad.descriptor_set  = VK_NULL_HANDLE;
		Check(backend.RecordCompositeDraw(FakeCmd(), pipeline, bad).error == BackendError::InvalidArgument,
		      "RecordCompositeDraw null descriptor set rejected");
		Check(backend.RecordCompositeDraw(FakeCmd(), pipeline, draw).error == BackendError::MissingDispatch,
		      "RecordCompositeDraw valid inputs fail on missing dispatch, recording nothing");
	}

	Check(backend.EndPass().ok && !backend.InPass(), "EndPass releases composite resources");
	Check(backend.LastSyncPoint().valid(), "EndPass mints a handoff SyncPoint");
	{
		const auto src_info = broker.Lookup(src);
		const auto dst_info = broker.Lookup(dst);
		Check(src_info.has_value() && src_info->owner == BackendOwner::Unowned && src_info->ref_count == 0,
		      "source released back to Unowned");
		Check(dst_info.has_value() && dst_info->owner == BackendOwner::Unowned && dst_info->ref_count == 0,
		      "target released back to Unowned");
	}

	{
		const PassId    holder_pass{8};
		Check(broker.DeclareUsage(holder_pass,
		                          UsageDeclaration{dst, AccessMode::Write,
		                                         PipelineStageAbstract::ColorAttachmentOutput})
		              .ok,
		      "declare holder usage on target");
		const auto held = broker.Acquire(holder_pass, dst, BackendOwner::Fallback);
		Check(held.ok, "external holder acquires target");
		PassDesc colliding;
		colliding.id     = PassId{9};
		colliding.usages = {
		    UsageDeclaration{src, AccessMode::Read, PipelineStageAbstract::FragmentShader},
		    UsageDeclaration{dst, AccessMode::Write, PipelineStageAbstract::ColorAttachmentOutput},
		};
		const BackendStatus status = backend.BeginPass(colliding);
		Check(!status.ok && status.error == BackendError::BrokerFailure && !backend.InPass(),
		      "BeginPass rolls back when a later acquire fails");
		const auto src_info = broker.Lookup(src);
		Check(src_info.has_value() && src_info->owner == BackendOwner::Unowned && src_info->ref_count == 0,
		      "rolled-back pass released the source token it had taken");
		Check(broker.Release(held.value).ok, "release external holder");
		(void)broker.ClearPassUsage(holder_pass);
	}

	std::printf("native_backend_backend: %s (%d checks, %d failures)\n", g_failures == 0 ? "ok" : "FAILED", g_checks,
	            g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_BACKEND_TEST_MAIN
