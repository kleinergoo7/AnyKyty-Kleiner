// Host-only unit tests for the Phase 0.5 ResourceBroker facade. No GPU, no
// Vulkan, no MemoryTracker: FakeBackingStore stands in for the future
// adapter over MemoryTracker/GuestMirror/VMA (see ../resourceBroker/*.h).
//
// The whole file is guarded by NATIVE_BACKEND_RESOURCE_BROKER_TEST_MAIN because
// core/kyty/CMakeLists.txt globs graphics/**/*.cpp into kyty_gpu: without the
// guard this TU would put a second main() into the library. The standalone
// tests/CMakeLists.txt defines the macro for the test target only. When the
// kyty build compiles this TU the macro is absent and it is empty.

#include "graphics/native_backend/resourceBroker/resourceBroker.h"

#ifdef NATIVE_BACKEND_RESOURCE_BROKER_TEST_MAIN

#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_map>

namespace {

using namespace Libs::Graphics::NativeBackend;

int g_checks = 0;
int g_failures = 0;

void Check(bool condition, const char* what) {
	g_checks += 1;
	if (!condition) {
		g_failures += 1;
		std::fprintf(stderr, "native_backend_resource_broker: FAIL: %s\n", what);
	}
}

bool HasError(const StatusResult& result, BrokerError error) { return !result.ok && result.error == error; }
template <typename T>
bool HasError(const BrokerResult<T>& result, BrokerError error) {
	return !result.ok && result.error == error;
}
bool HasReason(const ValidationResult& result, MismatchReason reason, const char* binding_name = nullptr) {
	for (const BindingMismatch& m : result.mismatches) {
		if (m.reason == reason && (binding_name == nullptr || m.binding_name == binding_name)) return true;
	}
	return false;
}

// In-memory IResourceBackingStore. `Remove` simulates a backing resource
// vanishing without going through InvalidateBackingResource().
class FakeBackingStore final : public IResourceBackingStore {
public:
	std::unordered_map<uint64_t, BackingResourceInfo> resources;
	std::unordered_map<uint64_t, bool> cpu_dirty; // backing_id -> cpu modified
	std::unordered_map<uint64_t, bool> gpu_dirty;

	[[nodiscard]] std::optional<BackingResourceInfo> QueryResource(uint64_t backing_id) const override {
		const auto it = resources.find(backing_id);
		if (it == resources.end()) return std::nullopt;
		return it->second;
	}
	[[nodiscard]] bool IsGuestRangeCpuModified(uint64_t vaddr, uint64_t size) const override {
		(void)size;
		for (const auto& [id, info] : resources) {
			if (info.guest_vaddr == vaddr && cpu_dirty.count(id) != 0 && cpu_dirty.at(id)) return true;
		}
		return false;
	}
	[[nodiscard]] bool IsGuestRangeGpuModified(uint64_t vaddr, uint64_t size) const override {
		(void)size;
		for (const auto& [id, info] : resources) {
			if (info.guest_vaddr == vaddr && gpu_dirty.count(id) != 0 && gpu_dirty.at(id)) return true;
		}
		return false;
	}
	void Add(BackingResourceInfo info) { resources[info.backing_id] = std::move(info); }
};

BackingResourceInfo MakeInfo(uint64_t id, const char* name, ResourceKind kind, ResidencyTier tier,
                             const char* format, uint64_t guest_vaddr = 0, uint64_t guest_size = 0) {
	BackingResourceInfo info;
	info.backing_id = id;
	info.name = name;
	info.kind = kind;
	info.residency = tier;
	info.size_bytes = 4096;
	info.format_tag = format;
	info.guest_vaddr = guest_vaddr;
	info.guest_size = guest_size;
	return info;
}

TemplateKey MakeKey() {
	TemplateKey key;
	key.pass_signature_hash = 0x1001;
	key.pipeline_state_hash = 0x2002;
	key.binding_schema_hash = 0x3003;
	key.descriptor_layout_tag = "layoutA";
	key.barrier_pattern_hash = 0x4004;
	key.queue_family = 0;
	key.feature_set_tag = "gfx8-baseline";
	key.feature_set_version = 3;
	key.device_tag = "device-uuid-A";
	key.driver_tag = "driver-1";
	return key;
}

} // namespace

int main() {
	FakeBackingStore backing;
	backing.Add(MakeInfo(10, "gbuffer", ResourceKind::Buffer, ResidencyTier::GuestMirror, "R32_UINT", 0x100000, 4096));
	backing.Add(MakeInfo(20, "tex", ResourceKind::Image, ResidencyTier::DeviceLocal, "R8_UNORM"));
	backing.Add(MakeInfo(21, "buf", ResourceKind::Buffer, ResidencyTier::DeviceLocal, "R32_UINT"));
	backing.cpu_dirty[10] = true;

	ResourceBroker broker(backing);

	// --- Facade attachment: broker queries backing, owns no lifetime ------
	Check(HasError(broker.AttachResource(99), BrokerError::UnknownResource), "attach unknown backing_id rejected");
	Check(HasError(broker.AttachResource(0), BrokerError::InvalidArgument), "attach backing_id 0 rejected");
	const auto attached10 = broker.AttachResource(10);
	Check(attached10.ok && attached10.value.backing_id == 10 && attached10.value.generation == 1, "attach 10 gen 1");
	const ResourceHandle h10 = attached10.value;
	Check(HasError(broker.AttachResource(10), BrokerError::AlreadyAttached), "double attach rejected");
	const auto info10 = broker.Lookup(h10);
	Check(info10.has_value() && info10->backing.name == "gbuffer" &&
	              info10->backing.residency == ResidencyTier::GuestMirror && info10->cpu_modified &&
	              !info10->gpu_modified && info10->owner == BackendOwner::Unowned,
	      "Lookup merges overlay + live backing state (residency/dirty queried, not cached)");
	backing.cpu_dirty[10] = false;
	const auto info10b = broker.Lookup(h10);
	Check(info10b.has_value() && !info10b->cpu_modified, "Lookup reflects backing dirty change live");
	Check(broker.attached_resource_count() == 1, "attached count is overlay count only");

	// --- Usage declarations + double ownership -----------------------------
	const PassId pass1{1};
	const PassId pass2{2};
	Check(HasError(broker.Acquire(pass1, h10, BackendOwner::Native), BrokerError::NoUsageDeclared),
	      "acquire without declared usage rejected");
	Check(broker.DeclareUsage(pass1, {UsageDeclaration{h10, AccessMode::ReadWrite, PipelineStageAbstract::ComputeShader}}).ok,
	      "declare usage ok");
	const auto barriers = broker.DeriveBarriers(pass1);
	Check(barriers.ok && barriers.value.size() == 1 && barriers.value[0].access == AccessMode::ReadWrite,
	      "barriers derived from declared usage");
	const auto token_native = broker.Acquire(pass1, h10, BackendOwner::Native);
	Check(token_native.ok && token_native.value.owner == BackendOwner::Native, "native acquire");
	Check(HasError(broker.Acquire(pass1, h10, BackendOwner::Fallback), BrokerError::DoubleOwnership),
	      "double ownership (fallback over native) rejected");
	Check(HasError(broker.Acquire(pass1, h10, BackendOwner::Native), BrokerError::DoubleOwnership),
	      "second exclusive acquire by same owner rejected");
	Check(HasError(broker.Acquire(h10, BackendOwner::SharedRead,
	                              UsageDeclaration{h10, AccessMode::Write, PipelineStageAbstract::Transfer}),
	               BrokerError::InvalidUsage),
	      "SharedRead with Write access rejected");
	Check(HasError(broker.Acquire(h10, BackendOwner::Native,
	                              UsageDeclaration{ResourceHandle{10, 1}, AccessMode::None, PipelineStageAbstract::Transfer}),
	               BrokerError::InvalidUsage),
	      "acquire with no access rejected");
	Check(broker.Release(token_native.value).ok, "release native token");
	Check(HasError(broker.Release(token_native.value), BrokerError::TokenNotActive), "double release rejected");
	Check(HasError(broker.DetachResource(ResourceHandle{10, 99}), BrokerError::StaleGeneration),
	      "detach with wrong generation rejected as stale");

	// SharedRead: many readers, no exclusive overlap.
	Check(broker.DeclareUsage(pass2, {UsageDeclaration{h10, AccessMode::Read, PipelineStageAbstract::FragmentShader}}).ok,
	      "declare read usage pass2");
	Check(broker.ClearPassUsage(pass1).ok, "clear pass1 usage");
	Check(broker.DeclareUsage(pass1, {UsageDeclaration{h10, AccessMode::Read, PipelineStageAbstract::VertexShader}}).ok,
	      "declare read usage pass1");
	const auto read1 = broker.Acquire(pass1, h10, BackendOwner::SharedRead);
	const auto read2 = broker.Acquire(pass2, h10, BackendOwner::SharedRead);
	Check(read1.ok && read2.ok, "two concurrent SharedRead acquires allowed");
	{
		const auto live = broker.Lookup(h10);
		Check(live.has_value() && live->ref_count == 2 && live->owner == BackendOwner::SharedRead, "shared refcount 2");
	}
	Check(HasError(broker.Acquire(pass1, h10, BackendOwner::Native), BrokerError::DoubleOwnership),
	      "exclusive acquire over shared readers rejected");
	const SyncPoint shared_sync = broker.SignalTimeline();
	Check(HasError(broker.Handoff(read1.value, BackendOwner::Fallback, shared_sync), BrokerError::InvalidOwnerTransition),
	      "SharedRead handoff rejected");
	Check(broker.Release(read1.value).ok && broker.Release(read2.value).ok, "release shared readers");
	Check(broker.DetachResource(h10).ok, "detach after releases succeeds");
	// h10 is now detached/stale; re-attach for the handoff section.
	const auto reattached10 = broker.AttachResource(10);
	Check(reattached10.ok && reattached10.value.generation == 2 && !(reattached10.value == h10),
	      "re-attach after detach bumps generation");
	Check(HasError(broker.Acquire(pass1, h10, BackendOwner::Native), BrokerError::StaleGeneration),
	      "stale handle acquire rejected after detach");
	Check(!broker.Lookup(h10).has_value(), "stale handle Lookup empty after detach");
	const ResourceHandle h10g2 = reattached10.value;

	// --- Handoff requires a sync token signalled after acquire ------------
	const PassId handoff_pass{3};
	Check(broker.DeclareUsage(handoff_pass,
	                          {UsageDeclaration{h10g2, AccessMode::ReadWrite, PipelineStageAbstract::ComputeShader}})
	              .ok,
	      "declare handoff pass usage");
	const SyncPoint pre_signal = broker.SignalTimeline(); // before the acquire below
	const auto sender = broker.Acquire(handoff_pass, h10g2, BackendOwner::Native);
	Check(sender.ok, "sender acquire");
	Check(HasError(broker.DetachResource(h10g2), BrokerError::StillReferenced),
	      "detach while token held rejected");
	Check(HasError(broker.Handoff(sender.value, BackendOwner::Fallback, SyncPoint{}), BrokerError::SyncPointRequired),
	      "handoff without sync token rejected");
	Check(HasError(broker.Handoff(sender.value, BackendOwner::Fallback, pre_signal), BrokerError::SyncPointStale),
	      "handoff with pre-acquire sync point rejected");
	{
		ResourceBroker other_broker(backing);
		Check(HasError(broker.Handoff(sender.value, BackendOwner::Fallback, other_broker.SignalTimeline()),
		               BrokerError::SyncPointForeign),
		      "handoff with foreign broker sync point rejected");
	}
	const SyncPoint good_sync = broker.SignalTimeline();
	Check(HasError(broker.Handoff(sender.value, BackendOwner::SharedRead, good_sync),
	               BrokerError::InvalidOwnerTransition),
	      "handoff to SharedRead rejected");
	Check(HasError(broker.Handoff(sender.value, BackendOwner::Native, good_sync), BrokerError::InvalidOwnerTransition),
	      "handoff to same owner rejected");
	const auto handoff = broker.Handoff(sender.value, BackendOwner::Fallback, good_sync);
	Check(handoff.ok && handoff.value.from_owner == BackendOwner::Native &&
	              handoff.value.to_owner == BackendOwner::Fallback,
	      "handoff with valid sync point");
	Check(HasError(broker.Release(sender.value), BrokerError::TokenNotActive), "sender token consumed by handoff");
	Check(HasError(broker.Acquire(handoff_pass, h10g2, BackendOwner::Fallback), BrokerError::ResourceInHandoff),
	      "acquire during pending handoff rejected");
	Check(HasError(broker.AcceptHandoff(handoff.value, BackendOwner::Native, good_sync), BrokerError::WrongOwner),
	      "accept by wrong owner rejected");
	Check(HasError(broker.AcceptHandoff(handoff.value, BackendOwner::Fallback, SyncPoint{}),
	               BrokerError::SyncPointRequired),
	      "accept without sync point rejected");
	Check(HasError(broker.AcceptHandoff(handoff.value, BackendOwner::Fallback, broker.SignalTimeline()),
	               BrokerError::SyncPointMismatch),
	      "accept with different sync point rejected");
	const auto receiver = broker.AcceptHandoff(handoff.value, BackendOwner::Fallback, good_sync);
	Check(receiver.ok && receiver.value.owner == BackendOwner::Fallback, "accept handoff with recorded sync point");
	Check(HasError(broker.AcceptHandoff(handoff.value, BackendOwner::Fallback, good_sync),
	               BrokerError::HandoffNotPending),
	      "double accept rejected");
	Check(broker.Release(receiver.value).ok, "release receiver token");

	// Cancel path returns ownership to the sender.
	const auto sender2 = broker.Acquire(handoff_pass, h10g2, BackendOwner::Native);
	const auto handoff2 = broker.Handoff(sender2.value, BackendOwner::Fallback, broker.SignalTimeline());
	Check(sender2.ok && handoff2.ok, "second handoff setup");
	const auto cancelled = broker.CancelHandoff(handoff2.value);
	Check(cancelled.ok && cancelled.value.owner == BackendOwner::Native, "cancel handoff re-issues sender token");
	Check(HasError(broker.CancelHandoff(handoff2.value), BrokerError::HandoffNotPending), "double cancel rejected");
	Check(broker.Release(cancelled.value).ok, "release cancelled-back token");

	// --- Generation invalidation: backing-initiated + vanishing -----------
	const auto held = broker.Acquire(handoff_pass, h10g2, BackendOwner::Native);
	Check(held.ok, "acquire before backing invalidation");
	Check(broker.InvalidateBackingResource(10).ok, "backing-initiated invalidation");
	Check(HasError(broker.Release(held.value), BrokerError::TokenNotActive),
	      "token dropped by backing invalidation");
	Check(!broker.Lookup(h10g2).has_value(), "handle stale after backing invalidation");
	Check(HasError(broker.Acquire(handoff_pass, h10g2, BackendOwner::Native), BrokerError::StaleGeneration),
	      "acquire stale after backing invalidation");
	Check(HasError(broker.InvalidateBackingResource(999), BrokerError::UnknownResource),
	      "invalidate unknown backing_id rejected");
	Check(HasError(broker.InvalidateBackingResource(10), BrokerError::UnknownResource),
	      "invalidate already-detached backing_id rejected");
	const auto reattached10b = broker.AttachResource(10);
	Check(reattached10b.ok && reattached10b.value.generation == 3, "re-attach after invalidation bumps generation");
	// Vanish without notification: Acquire must fail and invalidate overlay.
	{
		const ResourceHandle vanishing = reattached10b.value;
		Check(broker.DeclareUsage(PassId{4},
		                          {UsageDeclaration{vanishing, AccessMode::Read, PipelineStageAbstract::Transfer}})
		              .ok,
		      "declare usage for vanishing resource");
		backing.resources.erase(10);
		Check(HasError(broker.Acquire(PassId{4}, vanishing, BackendOwner::Native), BrokerError::UnknownResource),
		      "acquire of vanished backing resource rejected");
		Check(!broker.Lookup(vanishing).has_value(), "vanished handle lookup empty");
		backing.Add(MakeInfo(10, "gbuffer", ResourceKind::Buffer, ResidencyTier::GuestMirror, "R32_UINT", 0x100000,
		                     4096));
		const auto back_again = broker.AttachResource(10);
		Check(back_again.ok && back_again.value.generation == 4,
		      "re-attach after vanish bumps generation again");
		Check(broker.DetachResource(back_again.value).ok, "cleanup detach of backing 10");
	}

	// --- Command-template validation ---------------------------------------
	const auto a20 = broker.AttachResource(20);
	const auto a21 = broker.AttachResource(21);
	Check(a20.ok && a21.ok, "attach template resources");
	const ResourceHandle h20 = a20.value;
	const ResourceHandle h21 = a21.value;
	const PassId template_pass{5};
	Check(broker.DeclareUsage(template_pass,
	                          std::array<UsageDeclaration, 2>{
	                              UsageDeclaration{h20, AccessMode::Read, PipelineStageAbstract::FragmentShader},
	                              UsageDeclaration{h21, AccessMode::ReadWrite, PipelineStageAbstract::ComputeShader}})
	              .ok,
	      "declare template pass usage");
	const auto tok20 = broker.Acquire(template_pass, h20, BackendOwner::Native);
	const auto tok21 = broker.Acquire(template_pass, h21, BackendOwner::Native);
	Check(tok20.ok && tok21.ok, "template pass acquires");

	CommandTemplate tmpl;
	tmpl.key = MakeKey();
	tmpl.template_version = 1;
	tmpl.bindings = {
	    BindingRequirement{"tex", h20, 0, "R8_UNORM", 7, AccessMode::Read, BackendOwner::Native},
	    BindingRequirement{"buf", h21, 64, "R32_UINT", 0, AccessMode::ReadWrite, BackendOwner::Native},
	};
	const std::vector<DynamicBinding> good = {
	    DynamicBinding{"tex", h20, 0, "R8_UNORM", 7, AccessMode::Read},
	    DynamicBinding{"buf", h21, 64, "R32_UINT", 0, AccessMode::ReadWrite},
	};
	Check(broker.ValidateTemplate(tmpl, tmpl.key, good).valid(), "exact template validates");

	const auto expect_reason = [&](std::vector<DynamicBinding> dyn, const TemplateKey& key, MismatchReason reason,
	                               const char* binding_name, const char* what) {
		const ValidationResult result = broker.ValidateTemplate(tmpl, key, dyn);
		Check(!result.valid() && result.requires_rebuild() && HasReason(result, reason, binding_name), what);
		if (binding_name != nullptr) {
			bool described = false;
			for (const BindingMismatch& m : result.mismatches) {
				if (m.reason == reason && m.binding_name == binding_name &&
				    DescribeMismatch(m).find(ToString(reason)) != std::string::npos) {
					described = true;
				}
			}
			Check(described, what);
		}
	};
	{
		auto dyn = good;
		dyn[0].offset = 16;
		expect_reason(dyn, tmpl.key, MismatchReason::OffsetMismatch, "tex", "offset mismatch reported");
		dyn = good;
		dyn[0].format_tag = "R32_UINT";
		expect_reason(dyn, tmpl.key, MismatchReason::FormatMismatch, "tex", "format mismatch reported");
		dyn = good;
		dyn[0].view_id = 9;
		expect_reason(dyn, tmpl.key, MismatchReason::ViewMismatch, "tex", "view mismatch reported");
		dyn = good;
		dyn[1].access = AccessMode::Read;
		expect_reason(dyn, tmpl.key, MismatchReason::AccessMismatch, "buf", "access mismatch reported");
		dyn = good;
		dyn[0].handle = ResourceHandle{999, h20.generation};
		expect_reason(dyn, tmpl.key, MismatchReason::HandleMismatch, "tex", "handle mismatch reported");
		dyn = good;
		dyn[0].handle = ResourceHandle{h20.backing_id, h20.generation + 1};
		expect_reason(dyn, tmpl.key, MismatchReason::StaleGeneration, "tex", "generation mismatch reported");
		dyn = {good[0]};
		expect_reason(dyn, tmpl.key, MismatchReason::MissingBinding, "buf", "missing binding reported");
		expect_reason(dyn, tmpl.key, MismatchReason::BindingCountMismatch, "", "binding count mismatch reported");
		dyn = good;
		dyn.push_back(DynamicBinding{"extra", h21, 0, "R32_UINT", 0, AccessMode::Read});
		expect_reason(dyn, tmpl.key, MismatchReason::UnknownBinding, "extra", "unknown binding reported");
		dyn = good;
		dyn.push_back(good[0]); // duplicate "tex"
		expect_reason(dyn, tmpl.key, MismatchReason::UnknownBinding, "tex", "duplicate binding reported");

		TemplateKey key = tmpl.key;
		key.pipeline_state_hash ^= 1;
		expect_reason(good, key, MismatchReason::PipelineStateMismatch, "", "pipeline state mismatch reported");
		key = tmpl.key;
		key.pass_signature_hash ^= 1;
		expect_reason(good, key, MismatchReason::PassSignatureMismatch, "", "pass signature mismatch reported");
		key = tmpl.key;
		key.binding_schema_hash ^= 1;
		expect_reason(good, key, MismatchReason::BindingSchemaMismatch, "", "binding schema mismatch reported");
		key = tmpl.key;
		key.descriptor_layout_tag = "layoutB";
		expect_reason(good, key, MismatchReason::DescriptorLayoutMismatch, "", "descriptor layout mismatch reported");
		key = tmpl.key;
		key.barrier_pattern_hash ^= 1;
		expect_reason(good, key, MismatchReason::BarrierPatternMismatch, "", "barrier pattern mismatch reported");
		key = tmpl.key;
		key.queue_family = 2;
		expect_reason(good, key, MismatchReason::QueueFamilyMismatch, "", "queue family mismatch reported");
		key = tmpl.key;
		key.feature_set_version += 1;
		expect_reason(good, key, MismatchReason::FeatureSetMismatch, "", "feature-set mismatch reported");
		key = tmpl.key;
		key.device_tag = "device-uuid-B";
		expect_reason(good, key, MismatchReason::DeviceMismatch, "", "device mismatch reported");
		key = tmpl.key;
		key.driver_tag = "driver-2";
		expect_reason(good, key, MismatchReason::DriverMismatch, "", "driver mismatch reported");
	}
	// Owner + stale-generation truth from the facade overlay/backing.
	Check(broker.Release(tok20.value).ok, "release tex for owner-mismatch check");
	expect_reason(good, tmpl.key, MismatchReason::OwnerMismatch, "tex", "owner mismatch reported when not held");
	const auto tok20b = broker.Acquire(template_pass, h20, BackendOwner::Native);
	Check(tok20b.ok, "re-acquire tex");
	Check(broker.Release(tok20b.value).ok, "release tex before detach");
	Check(broker.DetachResource(h20).ok, "detach tex");
	const auto a20b = broker.AttachResource(20);
	Check(a20b.ok, "re-attach tex backing");
	{
		auto dyn = good;
		dyn[0].handle = a20b.value; // new generation, template still expects old
		expect_reason(dyn, tmpl.key, MismatchReason::StaleGeneration, "tex",
		              "stale template generation reported after backing re-attach");
	}
	Check(broker.Release(tok21.value).ok, "cleanup release buf");

	std::printf("native_backend_resource_broker: %s (%d checks, %d failures)\n", g_failures == 0 ? "ok" : "FAILED",
	            g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_RESOURCE_BROKER_TEST_MAIN
