// Host-only tests for the production wiring layer (production/): the
// ProductionBrokerStack factory, broker generation hardening (lazy vanish
// invalidation + tombstone pruning), and validated template persistence.
// GPU-free throughout: FakeTimeline stands in for VulkanTimelineSemaphore
// and the generic FakeBackingStore below reuses backing_ids on purpose
// (unlike MemoryTrackerBackingStore's never-reused tokens) so the broker's
// lazy vanish-invalidation is exercised on the hardest reuse path.
//
// Guarded by NATIVE_BACKEND_PRODUCTION_TEST_MAIN because core/kyty globs
// graphics/**/*.cpp into kyty_gpu; in that build this TU is empty.

#include "graphics/native_backend/production/productionBroker.h"
#include "graphics/native_backend/production/templateStore.h"

#ifdef NATIVE_BACKEND_PRODUCTION_TEST_MAIN

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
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
		std::fprintf(stderr, "native_backend_production: FAIL: %s\n", what);
	}
}

template <typename T>
bool HasError(const BrokerResult<T>& result, BrokerError error) {
	return !result.ok && result.error == error;
}
bool HasError(const StatusResult& result, BrokerError error) { return !result.ok && result.error == error; }
bool HasStoreReason(const TemplateStoreResult& result, TemplateStoreMismatchReason reason) {
	return result.has_reason(reason);
}

// Generic backing store with id REUSE (erase + re-add same id), the case
// MemoryTrackerBackingStore's monotonic tokens make impossible in
// production but the broker must still survive generically.
class ReusingFakeBackingStore final : public IResourceBackingStore {
public:
	std::unordered_map<uint64_t, BackingResourceInfo> resources;

	[[nodiscard]] std::optional<BackingResourceInfo> QueryResource(uint64_t backing_id) const override {
		const auto it = resources.find(backing_id);
		if (it == resources.end()) return std::nullopt;
		return it->second;
	}
	void Add(uint64_t id) {
		BackingResourceInfo info;
		info.backing_id   = id;
		info.name         = "reused";
		info.kind         = ResourceKind::Buffer;
		info.size_bytes   = 4096;
		info.format_tag   = "R32_UINT";
		info.guest_vaddr  = 0x300000;
		info.guest_size   = 4096;
		resources[id]     = info;
	}
	void Erase(uint64_t id) { resources.erase(id); }
};

class FakeDirtyQuery final : public IGuestDirtyQuery {
public:
	[[nodiscard]] bool IsCpuModified(uint64_t, uint64_t) const override { return true; }
	[[nodiscard]] bool IsGpuModified(uint64_t, uint64_t) const override { return false; }
};

TemplateKey MakeKey() {
	TemplateKey key;
	key.pass_signature_hash   = 0x1111;
	key.pipeline_state_hash   = 0x2222;
	key.binding_schema_hash   = 0x3333;
	key.descriptor_layout_tag = "layoutA";
	key.barrier_pattern_hash  = 0x4444;
	key.queue_family          = 1;
	key.feature_set_tag       = "gfx-baseline";
	key.feature_set_version   = 2;
	key.device_tag            = "vendor:1002 device:73df";
	key.driver_tag            = "vendor:1002 driver:1234";
	return key;
}

TemplateStoreExpectations MatchingExpectations(uint64_t recompiler_stamp) {
	TemplateStoreExpectations expected;
	expected.device_tag          = "vendor:1002 device:73df";
	expected.driver_tag          = "vendor:1002 driver:1234";
	expected.feature_set_tag     = "gfx-baseline";
	expected.feature_set_version = 2;
	expected.recompiler_stamp    = recompiler_stamp;
	return expected;
}

bool HasMismatchReason(const ValidationResult& result, MismatchReason reason) {
	return result.has_reason(reason);
}

} // namespace

int main() {
	// --- Factory form 3: stack owns broker+backing, borrows timeline ------
	FakeDirtyQuery dirty;
	FakeTimeline   fake_timeline;
	{
		auto stack = CreateProductionBrokerStack(&dirty, nullptr, &fake_timeline);
		Check(stack != nullptr && stack->valid(), "factory stack valid");
		Check(stack->timeline() == &fake_timeline, "borrowed timeline exposed");
		Check(stack->timeline_valid(), "fake timeline usable");
		Check(stack->timeline_sync() != nullptr, "timeline sync wired");
		Check(stack->backing_store() != nullptr && stack->broker() != nullptr, "backing+broker built");

		// End-to-end handoff through the stack's own sync pair.
		const uint64_t backing_id = stack->backing_store()->RegisterGuestRange(
		    MemoryTrackerBackingStore::GuestRangeDescriptor{0x400000, 4096, ResourceKind::Buffer,
		                                                    ResidencyTier::DeviceLocal, "stack-range", "R32_UINT"});
		Check(backing_id != 0, "stack backing registers range");
		const auto attached = stack->broker()->AttachResource(backing_id);
		Check(attached.ok, "stack broker attaches");
		const ResourceHandle handle = attached.value;
		const PassId         pass {11};
		Check(stack->broker()
		          ->DeclareUsage(pass, UsageDeclaration{handle, AccessMode::ReadWrite,
		                                                PipelineStageAbstract::ComputeShader})
		          .ok,
		      "stack declare usage");
		const auto sender = stack->broker()->Acquire(pass, handle, BackendOwner::Native);
		Check(sender.ok, "stack native acquire");
		const SyncPoint point = stack->timeline_sync()->SignalTimeline();
		Check(point.valid() && point.broker_id == stack->broker()->broker_id(), "stack mint carries broker id");
		Check(!stack->timeline_sync()->WaitFor(point, 0), "receiver gate closed before signal");
		const auto handoff = stack->broker()->Handoff(sender.value, BackendOwner::Fallback, point);
		Check(handoff.ok, "stack handoff");
		Check(stack->timeline_sync()->SignalPoint(point), "stack signal point");
		Check(stack->timeline_sync()->WaitFor(point, 0), "receiver gate open after signal");
		// Foreign point from another stack's broker is rejected by this sync.
		auto other_stack = CreateProductionBrokerStack(&dirty, nullptr, &fake_timeline);
		const SyncPoint foreign = other_stack->timeline_sync()->MintPoint();
		Check(!stack->timeline_sync()->SignalPoint(foreign), "foreign point rejected by stack sync");
		Check(!stack->timeline_sync()->WaitFor(foreign, 0), "foreign wait rejected by stack sync");
		const auto receiver =
		    stack->broker()->AcceptHandoff(handoff.value, BackendOwner::Fallback, point);
		Check(receiver.ok && receiver.value.owner == BackendOwner::Fallback, "stack accept handoff");
		Check(stack->broker()->Release(receiver.value).ok, "stack release");
		Check(stack->broker()->DetachResource(handle).ok, "stack detach");
	}
	{
		// Null timeline: broker still usable, sync absent, timeline_valid false.
		auto stack = CreateProductionBrokerStack(&dirty, nullptr, nullptr);
		Check(stack->valid() && !stack->timeline_valid(), "null timeline stack valid but timeline invalid");
		Check(stack->timeline() == nullptr && stack->timeline_sync() == nullptr, "null timeline has no sync");
	}
	// FakeTimeline poll semantics the Vulkan form now mirrors (value 0 done).
	Check(fake_timeline.Wait(0, 0), "fake timeline wait(0) trivially complete");

	// --- Generation hardening: vanish + backing_id reuse -------------------
	{
		ReusingFakeBackingStore backing;
		backing.Add(42);
		ResourceBroker broker(backing);
		const auto attached = broker.AttachResource(42);
		Check(attached.ok && attached.value.generation == 1, "reuse-store attach gen1");
		const ResourceHandle gen1 = attached.value;

		// Vanish without InvalidateBackingResource: Lookup must lazily
		// invalidate (generation bump), not leave a resurrectable handle.
		backing.Erase(42);
		Check(!broker.Lookup(gen1).has_value(), "vanished Lookup empty (lazy invalidate)");
		Check(HasError(broker.Acquire(gen1, BackendOwner::Native,
		                              UsageDeclaration{gen1, AccessMode::Read, PipelineStageAbstract::Transfer}),
		               BrokerError::StaleGeneration),
		      "vanished handle stale at Acquire after lazy invalidate");
		backing.Add(42); // same backing_id reused by the store
		const auto reattached = broker.AttachResource(42);
		Check(reattached.ok && reattached.value.generation == 2,
		      "re-register same backing_id yields gen2 (no resurrection)");
		Check(!broker.Lookup(gen1).has_value(), "gen1 handle still stale after id reuse");
		Check(HasError(broker.DetachResource(gen1), BrokerError::StaleGeneration), "gen1 detach rejected stale");
		Check(broker.DetachResource(reattached.value).ok, "gen2 detach ok");

		// DeclareUsage on a vanished handle also lazily invalidates.
		const auto gen2 = broker.AttachResource(42);
		Check(gen2.ok && gen2.value.generation == 3, "attach gen3");
		backing.Erase(42);
		Check(HasError(broker.DeclareUsage(PassId{5}, UsageDeclaration{gen2.value, AccessMode::Read,
		                                                              PipelineStageAbstract::Transfer}),
		               BrokerError::UnknownResource),
		      "declare on vanished backing rejected");
		backing.Add(42);
		const auto gen3 = broker.AttachResource(42);
		Check(gen3.ok && gen3.value.generation == 4, "declare-vanish bumped generation to gen4");

		// DeriveBarriers drops vanished declarations instead of deriving them.
		Check(broker.DeclareUsage(PassId{6}, UsageDeclaration{gen3.value, AccessMode::Read,
		                                                      PipelineStageAbstract::Transfer})
		          .ok,
		      "declare for derive-barriers vanish");
		backing.Erase(42);
		const auto barriers = broker.DeriveBarriers(PassId{6});
		Check(barriers.ok && barriers.value.empty(), "derive barriers after vanish yields none");
		backing.Add(42);
		const auto gen4 = broker.AttachResource(42);
		Check(gen4.ok && gen4.value.generation == 5, "derive-barriers vanish bumped generation to gen5");

		// Detach/invalidate bump: stale token after forced invalidation.
		const auto held = broker.Acquire(gen4.value, BackendOwner::Native,
		                                 UsageDeclaration{gen4.value, AccessMode::ReadWrite,
		                                                PipelineStageAbstract::ComputeShader});
		Check(held.ok, "acquire before forced invalidation");
		Check(broker.InvalidateBackingResource(42).ok, "forced invalidation");
		Check(HasError(broker.Release(held.value), BrokerError::TokenNotActive),
		      "token dropped by forced invalidation");
		Check(HasError(broker.Acquire(gen4.value, BackendOwner::Native,
		                              UsageDeclaration{gen4.value, AccessMode::Read,
		                                             PipelineStageAbstract::Transfer}),
		               BrokerError::StaleGeneration),
		      "handle stale after forced invalidation");
		const auto gen5 = broker.AttachResource(42);
		Check(gen5.ok && gen5.value.generation == 6, "re-attach after invalidation gen6");

		// PruneDetachedOverlay: attached rejected, detached pruned, unknown rejected.
		Check(HasError(broker.PruneDetachedOverlay(42), BrokerError::StillReferenced),
		      "prune attached overlay rejected");
		Check(HasError(broker.PruneDetachedOverlay(999), BrokerError::UnknownResource),
		      "prune unknown backing_id rejected");
		Check(broker.DetachResource(gen5.value).ok, "detach gen6 for prune");
		Check(broker.PruneDetachedOverlay(42).ok, "prune detached tombstone");
		Check(HasError(broker.PruneDetachedOverlay(42), BrokerError::UnknownResource),
		      "double prune rejected");
		// Pruned id restarts at gen1 -- safe ONLY because the caller
		// guarantees non-reuse (MemoryTrackerBackingStore tokens). Pinned
		// here so the precondition cannot silently change meaning.
		const auto gen_pruned = broker.AttachResource(42);
		Check(gen_pruned.ok && gen_pruned.value.generation == 1, "pruned id re-attaches at gen1 (non-reuse contract)");
		Check(broker.DetachResource(gen_pruned.value).ok, "cleanup detach");
	}

	// --- Range-token generation story over the production backing store ----
	{
		FakeDirtyQuery              dirty2;
		MemoryTrackerBackingStore   backing(&dirty2, nullptr);
		ResourceBroker              broker(backing);
		MemoryTrackerBackingStore::GuestRangeDescriptor desc;
		desc.vaddr        = 0x500000;
		desc.size         = 4096;
		desc.kind         = ResourceKind::Buffer;
		desc.format_tag   = "R32_UINT";
		desc.name         = "lifecycle";
		const uint64_t id1 = backing.RegisterGuestRange(desc);
		const auto       h1  = broker.AttachResource(id1);
		Check(id1 != 0 && h1.ok, "production backing attach");
		// Owner destruction sequence: invalidate broker overlay, then
		// unregister the range, then re-register the SAME guest range.
		Check(broker.InvalidateBackingResource(id1).ok, "invalidate before backing destroy");
		Check(backing.UnregisterGuestRange(id1), "unregister destroyed range");
		const uint64_t id2 = backing.RegisterGuestRange(desc);
		Check(id2 != 0 && id2 != id1, "re-registered range gets fresh token");
		const auto h2 = broker.AttachResource(id2);
		Check(h2.ok && h2.value.backing_id == id2 && h2.value != h1.value,
		      "new range incarnation never aliases stale handle");
		Check(!broker.Lookup(h1.value).has_value(), "destroyed-range handle stale");
		Check(HasError(broker.Acquire(h1.value, BackendOwner::Native,
		                              UsageDeclaration{h1.value, AccessMode::Read,
		                                             PipelineStageAbstract::Transfer}),
		               BrokerError::StaleGeneration),
		      "destroyed-range handle rejected at Acquire");
		// Vanish without broker notification (unregister only): Lookup lazy
		// invalidates, and the fresh token still cannot alias the old handle.
		Check(backing.UnregisterGuestRange(id2), "unregister without broker notification");
		Check(!broker.Lookup(h2.value).has_value(), "vanished range Lookup empty");
		const uint64_t id3 = backing.RegisterGuestRange(desc);
		const auto       h3  = broker.AttachResource(id3);
		Check(id3 != id2 && h3.ok && h3.value != h2.value, "post-vanish re-register is a new incarnation");
		Check(broker.DetachResource(h3.value).ok, "cleanup detach");
	}

	// --- Template persistence: round-trip, stamps, tamper ------------------
	const std::filesystem::path dir =
	    std::filesystem::temp_directory_path() / "kyty-native-backend-template-store-test";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	Check(!ec, "temp dir created");
	const std::filesystem::path store_path = dir / "templates.kytpl";

	// Live broker/template for validation of the loaded recipe.
	ReusingFakeBackingStore backing;
	backing.Add(77);
	ResourceBroker broker(backing);
	const auto attached = broker.AttachResource(77);
	Check(attached.ok, "template backing attached");
	const ResourceHandle handle = attached.value;

	CommandTemplate tmpl;
	tmpl.key              = MakeKey();
	tmpl.template_version = 9;
	tmpl.bindings = {BindingRequirement{"buf", handle, 64, "R32_UINT", 3, AccessMode::ReadWrite,
	                                    BackendOwner::Unowned}};
	const std::vector<DynamicBinding> dynamics = {
	    DynamicBinding{"buf", handle, 64, "R32_UINT", 3, AccessMode::ReadWrite}};

	constexpr uint64_t kStamp = 0x5eed1234ull;
	Check(SaveTemplateStore(store_path, {tmpl}, kStamp).ok, "template store saves");
	{
		const auto loaded = LoadTemplateStore(store_path, MatchingExpectations(kStamp));
		Check(loaded.ok && loaded.templates.size() == 1, "template store loads");
		if (loaded.ok && loaded.templates.size() == 1) {
			const CommandTemplate& round = loaded.templates[0];
			Check(round.key == tmpl.key, "round-trip TemplateKey identical");
			Check(round.template_version == tmpl.template_version, "round-trip template_version identical");
			Check(round.bindings.size() == 1 && round.bindings[0].name == "buf" &&
			          round.bindings[0].expected_handle == handle && round.bindings[0].offset == 64 &&
			          round.bindings[0].format_tag == "R32_UINT" && round.bindings[0].view_id == 3 &&
			          round.bindings[0].access == AccessMode::ReadWrite &&
			          round.bindings[0].required_owner == BackendOwner::Unowned,
			      "round-trip binding schema identical");
			Check(broker.ValidateTemplate(round, round.key, dynamics).valid(),
			      "loaded template validates against live broker");
		}
	}
	// Loaded recipe against a bumped generation: still loadable from disk,
	// but ValidateTemplate must report StaleGeneration (never bind anyway).
	{
		Check(broker.DetachResource(handle).ok, "detach for generation bump");
		const auto reattached = broker.AttachResource(77);
		Check(reattached.ok && reattached.value.generation == handle.generation + 1, "generation bumped");
		const auto loaded = LoadTemplateStore(store_path, MatchingExpectations(kStamp));
		Check(loaded.ok, "store still loads after generation bump");
		if (loaded.ok && loaded.templates.size() == 1) {
			std::vector<DynamicBinding> stale_dynamics = dynamics;
			stale_dynamics[0].handle = reattached.value;
			const ValidationResult validation =
			    broker.ValidateTemplate(loaded.templates[0], loaded.templates[0].key, stale_dynamics);
			Check(!validation.valid() && HasMismatchReason(validation, MismatchReason::StaleGeneration),
			      "loaded stale-generation template rejected at validation");
			Check(broker.DetachResource(reattached.value).ok, "cleanup detach template backing");
		}
	}

	// Stamp mismatches: each rejects the whole store with its exact reason.
	{
		auto expected = MatchingExpectations(kStamp);
		expected.device_tag = "vendor:10de device:2684";
		const auto result = LoadTemplateStore(store_path, expected);
		Check(!result.ok && result.templates.empty() &&
		          HasStoreReason(result, TemplateStoreMismatchReason::DeviceMismatch),
		      "device stamp mismatch rejected exactly");
		for (const TemplateStoreMismatch& m : result.mismatches) {
			Check(DescribeTemplateStoreMismatch(m).find("DeviceMismatch") != std::string::npos &&
			          DescribeTemplateStoreMismatch(m).find("vendor:10de device:2684") != std::string::npos,
			      "device mismatch describes expected/actual");
		}
		expected = MatchingExpectations(kStamp);
		expected.driver_tag = "vendor:1002 driver:9999";
		Check(HasStoreReason(LoadTemplateStore(store_path, expected), TemplateStoreMismatchReason::DriverMismatch),
		      "driver stamp mismatch rejected exactly");
		expected = MatchingExpectations(kStamp);
		expected.feature_set_version += 1;
		Check(HasStoreReason(LoadTemplateStore(store_path, expected),
		                     TemplateStoreMismatchReason::FeatureSetMismatch),
		      "feature version mismatch rejected exactly");
		expected = MatchingExpectations(kStamp);
		expected.feature_set_tag = "other-features";
		Check(HasStoreReason(LoadTemplateStore(store_path, expected),
		                     TemplateStoreMismatchReason::FeatureSetMismatch),
		      "feature tag mismatch rejected exactly");
		expected = MatchingExpectations(kStamp);
		expected.recompiler_stamp = kStamp + 1;
		const auto recompiler_result = LoadTemplateStore(store_path, expected);
		Check(!recompiler_result.ok && recompiler_result.templates.empty() &&
		          HasStoreReason(recompiler_result, TemplateStoreMismatchReason::RecompilerMismatch),
		      "recompiler stamp mismatch rejected exactly");
	}

	// Tamper evidence: payload byte flip, truncation, bad magic, missing file.
	{
		std::ifstream in(store_path, std::ios::binary);
		std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		Check(bytes.size() > 48, "store file has header+payload");

		auto write_all = [](const std::filesystem::path& p, const std::vector<uint8_t>& data) {
			std::ofstream out(p, std::ios::binary | std::ios::trunc);
			out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
			return static_cast<bool>(out);
		};

		std::vector<uint8_t> tampered = bytes;
		tampered.back() ^= 0xff;
		const std::filesystem::path tampered_path = dir / "tampered.kytpl";
		Check(write_all(tampered_path, tampered), "tampered copy written");
		const auto tampered_result = LoadTemplateStore(tampered_path, MatchingExpectations(kStamp));
		Check(!tampered_result.ok && tampered_result.templates.empty() &&
		          HasStoreReason(tampered_result, TemplateStoreMismatchReason::ChecksumMismatch),
		      "payload tamper rejected by checksum");

		std::vector<uint8_t> truncated_data(bytes.begin(), bytes.begin() + 24);
		const std::filesystem::path truncated_path = dir / "truncated.kytpl";
		Check(write_all(truncated_path, truncated_data), "truncated copy written");
		Check(HasStoreReason(LoadTemplateStore(truncated_path, MatchingExpectations(kStamp)),
		                     TemplateStoreMismatchReason::Truncated),
		      "truncated store rejected exactly");

		std::vector<uint8_t> bad_magic = bytes;
		bad_magic[0] = 'X';
		const std::filesystem::path bad_magic_path = dir / "badmagic.kytpl";
		Check(write_all(bad_magic_path, bad_magic), "bad-magic copy written");
		Check(HasStoreReason(LoadTemplateStore(bad_magic_path, MatchingExpectations(kStamp)),
		                     TemplateStoreMismatchReason::BadMagic),
		      "bad magic rejected exactly");

		Check(HasStoreReason(LoadTemplateStore(dir / "missing.kytpl", MatchingExpectations(kStamp)),
		                     TemplateStoreMismatchReason::IoError),
		      "missing store is IoError");
		Check(!SaveTemplateStore(dir / "no-such-dir" / "x.kytpl", {tmpl}, kStamp).ok,
		      "save into missing directory fails cleanly");
	}

	std::error_code cleanup_ec;
	std::filesystem::remove_all(dir, cleanup_ec);

	std::printf("native_backend_production: %s (%d checks, %d failures)\n", g_failures == 0 ? "ok" : "FAILED",
	            g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_PRODUCTION_TEST_MAIN
