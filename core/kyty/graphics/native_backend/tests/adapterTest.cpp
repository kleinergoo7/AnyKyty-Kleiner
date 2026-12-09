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

	std::printf("native_backend_adapter: %s (%d checks, %d failures)\n", g_failures == 0 ? "ok" : "FAILED", g_checks,
	            g_failures);
	return g_failures == 0 ? 0 : 1;
}

#endif // NATIVE_BACKEND_ADAPTER_TEST_MAIN
