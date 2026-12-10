#pragma once

// Phase 0.5 gate (§3.3, as resolved by upstream conflict C1 in
// docs/dev/experimental/UPSTREAM_SYNTHESIS.md §5): minimal shared resource
// ownership & synchronization as a FACADE over existing infrastructure.
//
// Backing-store relationship (single owner per domain, no parallel registry):
//   * MemoryTracker / PageManager / RegionManager own guest-page dirty bits
//     and fault state; GuestMirror owns the 40 GiB guest-visible mirror;
//     the renderer caches own VkBuffer/VkImage handles; GraphicContext's
//     VMA primary/spill allocators own device memory. The broker duplicates
//     NONE of that lifetime/dirty/residency bookkeeping.
//   * The broker reaches that state only through IResourceBackingStore
//     (injected at construction, must outlive the broker). Existence,
//     descriptor, residency and guest-dirty facts are queried live on every
//     Lookup()/Acquire()/ValidateTemplate() call.
//   * The broker adds ONLY its overlay on top, keyed by backing_id:
//     generation counters, ownership tokens (Native/Fallback/SharedRead),
//     per-pass usage declarations, and timeline handoff sync. Overlay
//     entries exist only for backing resources a native/fallback pass has
//     Attach()ed; they are not a registry of all guest resources.
//   * When the backing store destroys a resource, its owner path must call
//     InvalidateBackingResource() before freeing: the broker bumps the
//     generation, drops tokens/handoff state and pass usages, so every
//     stale handle/token/template is rejected from then on.
//
// Invariants enforced here:
//   * a resource has at most one exclusive owner (Native xor Fallback), or
//     any number of SharedRead tokens, never both, never two exclusives;
//   * ownership changes hands only via Handoff()+AcceptHandoff() presenting
//     a SyncPoint signalled after the sender's token was issued;
//   * generations invalidate on Detach/Invalidate (see above);
//   * Acquire() for a pass requires a prior per-pass UsageDeclaration, and
//     DeriveBarriers() is computed from those declarations.
//
// This component owns no GPU resources and submits nothing. All public
// state-touching methods are mutex-guarded (broker_id()/backing_store()
// read immutable construction-time state). Backing-store queries run under
// mutex_: implementations must not call back into the broker. No exceptions,
// no RTTI, no Vulkan.

#include "graphics/native_backend/resourceBroker/commandTemplate.h"
#include "graphics/native_backend/resourceBroker/resourceTypes.h"

#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics::NativeBackend {

class ResourceBroker {
public:
	explicit ResourceBroker(IResourceBackingStore& backing);
	ResourceBroker(const ResourceBroker&) = delete;
	ResourceBroker& operator=(const ResourceBroker&) = delete;

	[[nodiscard]] uint64_t broker_id() const noexcept { return broker_id_; }
	[[nodiscard]] IResourceBackingStore& backing_store() noexcept { return backing_; }

	// --- Attachment (overlay lifecycle; backing lifetime is NOT ours) ---
	// Begins broker oversight of an existing backing resource. Fails with
	// UnknownResource if the backing store does not know backing_id, and
	// AlreadyAttached if an overlay is already live for it. Re-attaching
	// after Detach/Invalidate yields the next generation.
	[[nodiscard]] BrokerResult<ResourceHandle> AttachResource(uint64_t backing_id);
	// Ends broker oversight without freeing the backing resource. Fails with
	// StillReferenced while any token is active or a handoff is pending.
	// Bumps the generation: the detached handle is stale from now on.
	[[nodiscard]] StatusResult DetachResource(ResourceHandle handle);
	// Backing-store-initiated invalidation (tracker/cache destroy path).
	// Unlike Detach this is forced: active tokens and any pending handoff
	// are dropped (later Release/Accept calls fail), the generation is
	// bumped and pass usages are discarded. Unknown backing_id fails.
	[[nodiscard]] StatusResult InvalidateBackingResource(uint64_t backing_id);
	// Forgets a detached (non-attached) overlay tombstone, freeing its
	// per-backing_id map entry. PRECONDITION: the backing store guarantees
	// this backing_id is never reused (MemoryTrackerBackingStore's monotonic
	// range tokens satisfy this; a generic store that reuses ids must NOT
	// prune, or generation restarts at 1 and a stale handle could alias the
	// next incarnation). Fails UnknownResource with no tombstone and
	// StillReferenced while attached. The next Attach of a pruned id starts
	// again at generation 1, which is exactly why the precondition matters.
	[[nodiscard]] StatusResult PruneDetachedOverlay(uint64_t backing_id);
	// Live merged view: overlay owner/refcount + backing desc/residency/
	// dirty state. Nullopt for stale handles or vanished backing resources.
	// Vanish is detected lazily here: a handle whose backing resource has
	// vanished without InvalidateBackingResource() is invalidated (generation
	// bumped, tokens/handoff dropped) before returning nullopt, so a backing
	// store that later re-registers the same backing_id cannot resurrect the
	// stale handle. (Lookup is const for callers; the overlay maps are
	// mutable precisely for this lazy invalidation.)
	[[nodiscard]] std::optional<ResourceInfo> Lookup(ResourceHandle handle) const;
	// Count of live overlays (attached backing resources), NOT a global
	// resource count -- the backing store owns that domain.
	[[nodiscard]] size_t attached_resource_count() const;

	// --- Per-pass usage declarations ------------------------------------
	// Declarations for the same handle merge by access mode. Handles are
	// validated against the overlay+backing (stale handles never recorded).
	[[nodiscard]] StatusResult DeclareUsage(PassId pass, std::span<const UsageDeclaration> declarations);
	[[nodiscard]] StatusResult DeclareUsage(PassId pass, UsageDeclaration declaration); // single-declaration convenience
	// One merged barrier requirement per declared handle, in first-use order.
	// An undeclared pass yields an empty (successful) list; Acquire() is the
	// gate that requires a declaration.
	[[nodiscard]] BrokerResult<std::vector<BarrierRequirement>> DeriveBarriers(PassId pass) const;
	[[nodiscard]] StatusResult ClearPassUsage(PassId pass);

	// --- Acquire / release ----------------------------------------------
	// Access is derived from the pass's declarations for this handle.
	[[nodiscard]] BrokerResult<OwnershipToken> Acquire(PassId pass, ResourceHandle handle, BackendOwner owner);
	// Same rules, with the usage supplied directly (no pass bookkeeping).
	[[nodiscard]] BrokerResult<OwnershipToken> Acquire(ResourceHandle handle, BackendOwner owner, UsageDeclaration usage);
	[[nodiscard]] StatusResult Release(const OwnershipToken& token);

	// --- Timeline sync + handoff ----------------------------------------
	// Mints and "signals" the next point on this broker's abstract timeline.
	// Later phases map the returned point onto a real timeline-semaphore
	// signal performed by the submitting backend.
	SyncPoint SignalTimeline();
	// Consumes `token` (exclusive Native/Fallback only) and records a pending
	// handoff to `to_owner`. `sync` must be this broker's point signalled
	// after `token` was issued. While pending, nobody may acquire the resource.
	// A backing resource that vanished without notification lazily
	// invalidates here (UnknownResource) instead of transferring ownership
	// of a dead resource; the same rule applies at Accept/CancelHandoff.
	[[nodiscard]] BrokerResult<HandoffToken> Handoff(const OwnershipToken& token, BackendOwner to_owner, const SyncPoint& sync);
	// Completes a pending handoff exactly once. The receiver must present the
	// identical SyncPoint recorded by Handoff().
	[[nodiscard]] BrokerResult<OwnershipToken> AcceptHandoff(const HandoffToken& handoff, BackendOwner expected_to,
	                                           const SyncPoint& sync);
	// Undoes a pending handoff, re-issuing an ownership token to the sender.
	[[nodiscard]] BrokerResult<OwnershipToken> CancelHandoff(const HandoffToken& handoff);

	// --- Command-template validation (§3.4) -----------------------------
	// Validates every TemplateKey field and every dynamic binding against
	// `tmpl`, checking handles/generations against overlay+backing state.
	// Any mismatch means "rebuild the template", never "bind anyway".
	// Defined in commandTemplate.cpp.
	[[nodiscard]] ValidationResult ValidateTemplate(const CommandTemplate& tmpl, const TemplateKey& current_key,
	                                                std::span<const DynamicBinding> bindings) const;

private:
	// Broker-added overlay ONLY. No desc, no dirty bits, no lifetime: those
	// are queried from backing_ on demand.
	struct Overlay {
		bool attached = false;
		bool retired = false; // generation wrapped: never reattach this id
		uint32_t generation = 0;
		BackendOwner owner = BackendOwner::Unowned;
		uint32_t ref_count = 0;
		bool in_handoff = false;
	};
	struct TokenRecord {
		ResourceHandle handle{};
		BackendOwner owner = BackendOwner::Unowned;
		uint64_t issued_timeline = 0;
	};
	struct HandoffRecord {
		HandoffToken token;
	};

	Overlay* FindOverlayLocked(uint64_t backing_id) noexcept;
	const Overlay* FindOverlayLocked(uint64_t backing_id) const noexcept;
	// Shared stale-handle classification. Caller holds mutex_.
	[[nodiscard]] BrokerError ClassifyHandleLocked(ResourceHandle handle) const noexcept;
	// Drops tokens/handoff/usages for one backing_id and bumps generation.
	// Caller holds mutex_; overlay must exist. Const because the lazy
	// vanish-invalidation paths (Lookup/DeriveBarriers/ValidateTemplate) are
	// const; the maps it mutates are mutable.
	void InvalidateOverlayLocked(uint64_t backing_id) const;
	BrokerResult<OwnershipToken> AcquireLocked(ResourceHandle handle, BackendOwner owner, AccessMode access);
	OwnershipToken IssueTokenLocked(ResourceHandle handle, BackendOwner owner);

	IResourceBackingStore& backing_;
	mutable std::mutex mutex_;
	uint64_t broker_id_ = 0;
	uint64_t next_token_id_ = 1;
	uint64_t next_handoff_id_ = 1;
	uint64_t timeline_value_ = 0;
	// The overlay/token/handoff/usage maps are mutable so the const query
	// paths can lazily invalidate a vanished backing resource (generation
	// bump) under mutex_ instead of leaving a resurrectable stale handle.
	mutable std::unordered_map<uint64_t, Overlay> overlays_; // backing_id -> overlay (+tombstones)
	mutable std::unordered_map<uint64_t, TokenRecord> active_tokens_;     // token_id -> record
	mutable std::unordered_map<uint64_t, HandoffRecord> pending_handoffs_; // handoff_id -> record
	mutable std::unordered_map<uint64_t, std::vector<UsageDeclaration>> pass_usages_; // pass value -> declarations
};

} // namespace Libs::Graphics::NativeBackend
