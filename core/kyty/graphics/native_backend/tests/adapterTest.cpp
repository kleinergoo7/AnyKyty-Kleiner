// Host-only tests for the production adapter layer (adapter/). No GPU, no
// Vulkan, no real MemoryTracker: FakeDirtyQuery/FakeMirrorQuery stand in
// for MemoryTrackerDirtyQuery/GuestMirrorResidencyQuery (the real classes
// compile only in kyty_gpu builds, where ANYPS5_KYTY is defined, and are
// compile-checked there). FakeTimeline stands in for
// VulkanTimelineSemaphore.
//
// Guarded by NATIVE_BACKEND_ADAPTER_TEST_MAIN because core/kyty/CMakeLists.txt
// globs graphics/**/*.cpp into kyty_gpu: without the guard this TU would
// put a main() into the library. The standalone tests/CMakeLists.txt
// defines the macro for this test target only; in kyty_gpu the TU is empty.

#include "graphics/native_backend/adapter/memoryTrackerBacking.h"
#include "graphics/native_backend/adapter/timelineSync.h"
#include "graphics/native_backend/resourceBroker/resourceBroker.h"

#ifdef NATIVE_BACKEND_ADAPTER_TEST_MAIN

#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>

namespace {

using namespace Libs::Graphics::NativeBackend;

int g_checks = 0;
int g_failures = 0;

void Check(bool condition, const char* what) {
	g_checks += 1;
	if (!condition) {
		g_failures += 1;
		std::fprintf(stderr, "native_backend_adapter: FAIL: %s\n", what);
	}
}

template <typename T>
bool HasError(const BrokerResult<T>& result, BrokerError error) {
	return !result.ok && result.error == error;
}

class FakeDirtyQuery final : public IGuestDirtyQuery {
public:
	bool cpu_modified = false;
	bool gpu_modified = false;
	mutable int cpu_calls = 0;
	mutable int gpu_calls = 0;

	[[nodiscard]] bool IsCpuModified(uint64_t /*vaddr*/, uint64_t /*size*/) const override {
		cpu_calls += 1;
		return cpu_modified;
	}
	[[nodiscard]] bool IsGpuModified(uint64_t /*vaddr*/, uint64_t /*size*/) const override {
		gpu_calls += 1;
		return gpu_modified;
	}
};

class FakeMirrorQuery final : public IGuestMirrorResidencyQuery {
public:
	bool holds = false;
	bool ready = false;

	[[nodiscard]] bool Holds(uint64_t /*vaddr*/, uint64_t /*size*/) const override { return holds; }
	[[nodiscard]] bool IsResident(uint64_t /*vaddr*/, uint64_t /*size*/) const override { return holds && ready; }
};

// Invalid timeline for the S5 validity guard: valid() is false and every
// impl method would report success (Signal/Wait true, a large completed
// value), so a false/0 result from BrokerTimelineSync can only come from
// the guard -- and the call counters prove the impl was never invoked.
class InvalidTimeline final : public ITimeline {
public:
	mutable int signal_calls = 0;
	mutable int wait_calls = 0;
	mutable int completed_calls = 0;

	[[nodiscard]] bool valid() const noexcept override { return false; }
	[[nodiscard]] uint64_t CompletedValue() const override {
		completed_calls += 1;
		return std::numeric_limits<uint64_t>::max();
	}
	bool Signal(uint64_t /*value*/) override {
		signal_calls += 1;
		return true;
	}
	bool Wait(uint64_t /*value*/, uint64_t /*timeout_ns*/) const override {
		wait_calls += 1;
		return true;
	}
};

MemoryTrackerBackingStore::GuestRangeDescriptor MakeRange(uint64_t vaddr, uint64_t size) {
	MemoryTrackerBackingStore::GuestRangeDescriptor desc;
	desc.vaddr = vaddr;
	desc.size = size;
	desc.kind = ResourceKind::Buffer;
	desc.format_tag = "R32_UINT";
	desc.name = "range";
	return desc;
}

} // namespace

int main() {
	FakeDirtyQuery dirty;
	FakeMirrorQuery mirror;
	MemoryTrackerBackingStore backing(&dirty, &mirror);
	ResourceBroker broker(backing);

	// --- Range registration / token mapping -------------------------------
	Check(backing.RegisterGuestRange(MakeRange(0x100000, 0)) == 0, "empty range rejected");
	Check(backing.RegisterGuestRange(MakeRange(std::numeric_limits<uint64_t>::max() - 8, 16)) == 0,
	      "wrapping range rejected");
	const uint64_t id1 = backing.RegisterGuestRange(MakeRange(0x100000, 4096));
	Check(id1 != 0, "register range mints token");
	Check(backing.BackingIdForRange(0x100000, 4096) == id1, "token lookup by exact range");
	Check(backing.BackingIdForRange(0x100000, 8192) == 0, "same vaddr different size is a different range");
	Check(backing.RegisterGuestRange(MakeRange(0x100000, 4096)) == id1, "re-register live range returns same token");
	Check(backing.registered_range_count() == 1, "one live registered range");

	// --- Different-size re-register retires the old token (S6 orphan fix) ---
	const uint64_t id_orphan_old = backing.RegisterGuestRange(MakeRange(0x300000, 4096));
	Check(id_orphan_old != 0, "orphan case: initial register");
	Check(backing.RegisterGuestRange(MakeRange(0x300000, 4096)) == id_orphan_old, "orphan case: same-size idempotent");
	const auto orphan_attached = broker.AttachResource(id_orphan_old);
	const uint64_t id_orphan_new = backing.RegisterGuestRange(MakeRange(0x300000, 8192));
	Check(id_orphan_new != 0 && id_orphan_new != id_orphan_old, "orphan case: different size mints new token");
	Check(orphan_attached.ok && !broker.Lookup(orphan_attached.value).has_value(),
	      "orphan case: broker Lookup lazily vanishes the stale handle");
	Check(!backing.QueryResource(id_orphan_old).has_value(), "orphan case: old token tombstoned, not orphaned live");
	Check(backing.BackingIdForRange(0x300000, 4096) == 0, "orphan case: old size no longer resolves");
	Check(backing.BackingIdForRange(0x300000, 8192) == id_orphan_new, "orphan case: new size resolves to new token");
	Check(backing.registered_range_count() == 2, "orphan case: exactly one live range for the vaddr (id1 + new)");
	Check(backing.orphan_avoidance_count() == 1, "orphan case: orphan-avoidance counted");

	Check(!backing.QueryResource(999999).has_value(), "unknown token has no descriptor");
	{
		const auto info = backing.QueryResource(id1);
		Check(info.has_value() && info->guest_vaddr == 0x100000 && info->guest_size == 4096 &&
			      info->size_bytes == 4096 && info->kind == ResourceKind::Buffer &&
			      info->residency == ResidencyTier::DeviceLocal,
		      "descriptor comes from registration, residency hint until mirror says resident");
	}

	// --- Broker integration: dirty + residency are live queries -----------
	const auto attached = broker.AttachResource(id1);
	Check(attached.ok, "attach registered range");
	const ResourceHandle handle = attached.value;
	dirty.cpu_modified = true;
	mirror.holds = true;
	mirror.ready = true;
	{
		const auto info = broker.Lookup(handle);
		Check(info.has_value() && info->cpu_modified && !info->gpu_modified &&
			      info->backing.residency == ResidencyTier::GuestMirror,
		      "Lookup forwards tracker dirty state and derives GuestMirror residency live");
	}
	dirty.cpu_modified = false;
	dirty.gpu_modified = true;
	mirror.ready = false; // held but not ready: hint tier stands, no invented Partial tier
	{
		const auto info = broker.Lookup(handle);
		Check(info.has_value() && !info->cpu_modified && info->gpu_modified &&
			      info->backing.residency == ResidencyTier::DeviceLocal,
		      "dirty/residency changes are reflected live, not cached");
	}
	Check(broker.DetachResource(handle).ok, "detach after queries");

	// --- Unregister: existence ends, token is never reused ----------------
	const uint64_t id2_range = backing.RegisterGuestRange(MakeRange(0x200000, 8192));
	Check(id2_range != 0 && id2_range != id1, "second range gets its own token");
	Check(backing.UnregisterGuestRange(id2_range), "unregister live token");
	Check(!backing.UnregisterGuestRange(id2_range), "double unregister rejected");
	Check(!backing.QueryResource(id2_range).has_value(), "unregistered token no longer exists");
	Check(HasError(broker.AttachResource(id2_range), BrokerError::UnknownResource),
	      "broker refuses to attach a vanished backing token");
	const uint64_t id2_reregistered = backing.RegisterGuestRange(MakeRange(0x200000, 8192));
	Check(id2_reregistered != 0 && id2_reregistered != id2_range, "re-registering a range mints a fresh token");

	// --- Timeline: fake timeline + broker handoff gate --------------------
	FakeTimeline fake;
	BrokerTimelineSync timeline_sync(broker, fake);
	const auto reattached = broker.AttachResource(id1);
	Check(reattached.ok, "re-attach range for handoff");
	const ResourceHandle h = reattached.value;
	const PassId pass{7};
	Check(broker.DeclareUsage(pass, UsageDeclaration{h, AccessMode::ReadWrite, PipelineStageAbstract::ComputeShader}).ok,
	      "declare handoff pass usage");
	const auto sender = broker.Acquire(pass, h, BackendOwner::Native);
	Check(sender.ok, "native acquire for handoff");
	const SyncPoint point = timeline_sync.MintPoint();
	Check(point.valid() && point.broker_id == broker.broker_id(), "minted point carries this broker id");
	Check(!timeline_sync.IsCompleted(point), "point not complete before signalling");
	Check(!timeline_sync.WaitFor(point, 0), "poll-wait fails before signalling");
	ResourceBroker other_broker(backing);
	BrokerTimelineSync other_sync(other_broker, fake);
	const SyncPoint foreign = other_sync.MintPoint();
	Check(!timeline_sync.SignalPoint(foreign), "foreign point rejected by timeline sync");
	Check(!timeline_sync.IsCompleted(foreign), "foreign point never reads complete here");
	const auto handoff = broker.Handoff(sender.value, BackendOwner::Fallback, point);
	Check(handoff.ok, "handoff with broker point");
	// The broker accepts by identity only; the external timeline wait is
	// the receiver gate this adapter provides. Pin both halves.
	Check(!timeline_sync.WaitFor(point, 0), "receiver gate closed until timeline signals");
	Check(timeline_sync.SignalPoint(point), "signal point on fake timeline");
	Check(timeline_sync.IsCompleted(point), "point complete after signal");
	Check(timeline_sync.WaitFor(point, 0), "receiver gate open after signal");
	fake.AdvanceTo(point.timeline_value + 100);
	Check(fake.CompletedValue() >= point.timeline_value + 100, "fake timeline advances monotonically");
	Check(!fake.Signal(0), "timeline value 0 rejected");
	const auto receiver = broker.AcceptHandoff(handoff.value, BackendOwner::Fallback, point);
	Check(receiver.ok && receiver.value.owner == BackendOwner::Fallback, "accept handoff after timeline wait");
	Check(broker.Release(receiver.value).ok, "release receiver token");
	Check(broker.DetachResource(h).ok, "cleanup detach");

	// --- Invalid timeline: BrokerTimelineSync validity guard (S5) ---------
	// The impl would succeed if called, so false/0 here prove the guard
	// short-circuits before touching it; the counters pin that down.
	InvalidTimeline invalid;
	BrokerTimelineSync invalid_sync(broker, invalid);
	const SyncPoint invalid_point = invalid_sync.MintPoint();
	Check(invalid_point.valid() && invalid_point.broker_id == broker.broker_id(),
	      "invalid timeline: MintPoint unaffected (broker clock only)");
	Check(!invalid_sync.SignalPoint(invalid_point), "invalid timeline: SignalPoint fails fast");
	Check(!invalid_sync.WaitFor(invalid_point, 0), "invalid timeline: WaitFor fails fast without waiting");
	Check(!invalid_sync.IsCompleted(invalid_point), "invalid timeline: IsCompleted never reads complete");
	Check(invalid_sync.CompletedValue() == 0, "invalid timeline: CompletedValue reads as nothing signalled");
	Check(invalid.signal_calls == 0, "invalid timeline: impl Signal never invoked");
	Check(invalid.wait_calls == 0, "invalid timeline: impl Wait never invoked");
	Check(invalid.completed_calls == 0, "invalid timeline: impl CompletedValue never invoked");
	// Guard order is validity first, so a foreign point is rejected the
	// same way on an invalid timeline -- still without touching the impl.
	Check(!invalid_sync.SignalPoint(foreign) && !invalid_sync.WaitFor(foreign, 0) &&
		      !invalid_sync.IsCompleted(foreign) && invalid.signal_calls == 0 && invalid.wait_calls == 0 &&
		      invalid.completed_calls == 0,
	      "invalid timeline: foreign point rejected without touching impl");

	std::printf("native_backend_adapter: %s (%d checks, %d failures)\n", g_failures == 0 ? "ok" : "FAILED", g_checks,
	            g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_ADAPTER_TEST_MAIN
