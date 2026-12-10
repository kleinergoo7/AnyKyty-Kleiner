#pragma once

// MemoryTracker/GuestMirror adapter for the ResourceBroker facade
// (docs/dev/experimental/BROKER_INTEGRATION.md).
//
// This is the production IResourceBackingStore. It adds NO second lifetime,
// dirty-bit or residency registry: the caller registers a guest VA range
// once (RegisterGuestRange), which mints an opaque backing_id token for
// that range, and every broker query is then answered live:
//   * existence/descriptor: present iff the range token is registered
//     (the tracker itself has no per-resource objects to ask; a range with
//     no RegionManager is normal untracked guest memory, not a vanished
//     resource -- see IsRegionCpuModified returning true for it);
//   * CPU/GPU dirty state: forwarded to IGuestDirtyQuery, whose production
//     implementation wraps the real MemoryTracker query API
//     (IsRegionCpuModified / IsRegionGpuModified / MayBeGpuModified,
//     graphics/host_gpu/memoryTracker.h:31-46);
//   * residency GuestMirror: derived live from the GuestMirror query
//     (Holds && Ready) when one is supplied; otherwise the descriptor's
//     residency hint stands. HostSpill is never derived here: that tier is
//     the VMA primary/spill choice in GraphicContext, which this adapter
//     deliberately does not query -- a caller that allocated in the spill
//     allocator passes ResidencyTier::HostSpill as the hint.
//
// backing_id mapping (range-based tracker vs per-resource broker): the
// broker keys overlays by backing_id, the tracker keys state by guest
// ranges. The adapter bridges them with a monotonically minted, never
// reused token per registered (vaddr, size) range. The token is NOT the
// vaddr: vaddr 0 is in range for the token space's purposes only as a
// registered range, tokens stay unique per registration incarnation, and
// a re-registered range after UnregisterGuestRange gets a fresh token, so
// stale broker handles can never alias it. Registering the exact same
// range twice while it is live returns the existing token (idempotent
// owner-side registration) and updates the descriptor fields.
// Registering the same vaddr with a DIFFERENT size while the old range is
// live first retires the old token (same tombstone as UnregisterGuestRange,
// inline under the store mutex -- never a broker call from here, see the
// threading note below) and only then mints the new one, so the old range
// is never orphaned live-but-unreachable. The broker overlay for the old
// token is dropped by the broker's own lazy-vanish detection on its next
// Lookup/Acquire (QueryResource now returns nullopt for it).
//
// Threading/lifetime: all methods are mutex-guarded. The dirty/mirror
// query objects are non-owning and must outlive this store. Queries must
// not call back into the broker (broker calls the store under its mutex;
// see resourceBroker.h).

#include "graphics/native_backend/resourceBroker/resourceTypes.h"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace Libs::Graphics {
class GuestMirror;
class MemoryTracker;
} // namespace Libs::Graphics

namespace Libs::Graphics::NativeBackend {

// Live guest-dirty queries over a guest range. Production implementation:
// MemoryTrackerDirtyQuery (below, ANYPS5_KYTY builds only). Implementations
// must be safe to call frequently and must not call back into the broker.
struct IGuestDirtyQuery {
	virtual ~IGuestDirtyQuery() = default;
	[[nodiscard]] virtual bool IsCpuModified(uint64_t vaddr, uint64_t size) const = 0;
	[[nodiscard]] virtual bool IsGpuModified(uint64_t vaddr, uint64_t size) const = 0;
};

// Live GuestMirror residency queries. Production implementation:
// GuestMirrorResidencyQuery (below, ANYPS5_KYTY builds only), over the
// public GuestMirror::Holds/Ready API (guestMirror.h:273,278).
struct IGuestMirrorResidencyQuery {
	virtual ~IGuestMirrorResidencyQuery() = default;
	// True when the mirror's guest span covers [vaddr, vaddr+size).
	[[nodiscard]] virtual bool Holds(uint64_t vaddr, uint64_t size) const = 0;
	// True when the whole range is mirror-bound and ready.
	[[nodiscard]] virtual bool IsResident(uint64_t vaddr, uint64_t size) const = 0;
};

class MemoryTrackerBackingStore final : public IResourceBackingStore {
public:
	// Descriptor supplied once per registered guest range. `residency` is
	// the tier reported when no mirror query says the range is resident
	// (e.g. HostSpill for a VMA-spill allocation known to the caller).
	struct GuestRangeDescriptor {
		uint64_t vaddr = 0;
		uint64_t size = 0;
		ResourceKind kind = ResourceKind::Buffer;
		ResidencyTier residency = ResidencyTier::DeviceLocal;
		std::string name;
		std::string format_tag;
	};

	// Non-owning query pointers; either may be nullptr. With no dirty
	// query, guest ranges report not-modified (only correct when the
	// store is used for ranges the caller tracks elsewhere). With no
	// mirror query, the descriptor residency hint is reported verbatim.
	MemoryTrackerBackingStore(IGuestDirtyQuery* dirty_query, IGuestMirrorResidencyQuery* mirror_query);

	MemoryTrackerBackingStore(const MemoryTrackerBackingStore&) = delete;
	MemoryTrackerBackingStore& operator=(const MemoryTrackerBackingStore&) = delete;

	// Mints (or returns the live token for) a guest range. Returns 0 for
	// an empty range or one whose end address wraps.
	[[nodiscard]] uint64_t RegisterGuestRange(GuestRangeDescriptor descriptor);
	// Ends existence for a token: subsequent QueryResource returns
	// nullopt. Returns false for an unknown token. The owner path must
	// call ResourceBroker::InvalidateBackingResource(token) before (or
	// rely on the broker's vanished-backing detection at Acquire time);
	// see BROKER_INTEGRATION.md for the required call sequence.
	bool UnregisterGuestRange(uint64_t backing_id);
	// Live token for an exact (vaddr, size) range, 0 if not registered.
	[[nodiscard]] uint64_t BackingIdForRange(uint64_t vaddr, uint64_t size) const;
	[[nodiscard]] size_t registered_range_count() const;
	// Live ranges retired implicitly by a different-size re-register of
	// the same vaddr (see RegisterGuestRange). Counted under mutex_.
	[[nodiscard]] uint64_t orphan_avoidance_count() const;

	[[nodiscard]] std::optional<BackingResourceInfo> QueryResource(uint64_t backing_id) const override;
	[[nodiscard]] bool IsGuestRangeCpuModified(uint64_t vaddr, uint64_t size) const override;
	[[nodiscard]] bool IsGuestRangeGpuModified(uint64_t vaddr, uint64_t size) const override;

private:
	struct RegisteredRange {
		GuestRangeDescriptor descriptor;
		bool live = false;
	};

	mutable std::mutex mutex_;
	IGuestDirtyQuery* dirty_query_ = nullptr; // non-owning
	IGuestMirrorResidencyQuery* mirror_query_ = nullptr; // non-owning
	uint64_t next_backing_id_ = 1; // monotonic, never reused, 0 unwraps
	uint64_t orphan_avoidance_count_ = 0; // different-size re-registers that retired a live token
	std::unordered_map<uint64_t, RegisteredRange> ranges_by_id_;
	std::unordered_map<uint64_t, uint64_t> live_id_by_vaddr_; // vaddr -> backing_id (exact-size checked at use)
};

#if defined(ANYPS5_KYTY)
// Production dirty query over the real MemoryTracker. The tracker queries
// IsRegionCpuModified/IsRegionGpuModified are non-const (they take the
// region locks), so this holds a non-owning MemoryTracker* and calls
// through it from const methods. Invalid ranges never reach the tracker
// (it EXITs on them): empty ranges report false/false, out-of-guest-space
// ranges report cpu=false and gpu=true (conservative, matching
// MayBeGpuModified's invalid-range answer).
class MemoryTrackerDirtyQuery final : public IGuestDirtyQuery {
public:
	explicit MemoryTrackerDirtyQuery(Libs::Graphics::MemoryTracker& tracker) noexcept : tracker_(&tracker) {}
	MemoryTrackerDirtyQuery(const MemoryTrackerDirtyQuery&) = delete;
	MemoryTrackerDirtyQuery& operator=(const MemoryTrackerDirtyQuery&) = delete;

	[[nodiscard]] bool IsCpuModified(uint64_t vaddr, uint64_t size) const override;
	[[nodiscard]] bool IsGpuModified(uint64_t vaddr, uint64_t size) const override;

private:
	Libs::Graphics::MemoryTracker* tracker_; // non-owning, must outlive this query
};

// Production residency query over the real GuestMirror (public API only:
// Holds/Ready, guestMirror.h:273,278). A null mirror (mirror unavailable
// on this device) reports not-held/not-resident for every range.
class GuestMirrorResidencyQuery final : public IGuestMirrorResidencyQuery {
public:
	explicit GuestMirrorResidencyQuery(Libs::Graphics::GuestMirror* mirror) noexcept : mirror_(mirror) {}
	GuestMirrorResidencyQuery(const GuestMirrorResidencyQuery&) = delete;
	GuestMirrorResidencyQuery& operator=(const GuestMirrorResidencyQuery&) = delete;

	[[nodiscard]] bool Holds(uint64_t vaddr, uint64_t size) const override;
	[[nodiscard]] bool IsResident(uint64_t vaddr, uint64_t size) const override;

private:
	Libs::Graphics::GuestMirror* mirror_; // non-owning, may be nullptr
};
#endif // defined(ANYPS5_KYTY)

} // namespace Libs::Graphics::NativeBackend
