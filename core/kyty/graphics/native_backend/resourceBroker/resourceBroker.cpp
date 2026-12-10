#include "graphics/native_backend/resourceBroker/resourceBroker.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <utility>

namespace Libs::Graphics::NativeBackend {
namespace {

uint64_t NextBrokerId() noexcept {
	static std::atomic<uint64_t> counter {0};
	return counter.fetch_add(1, std::memory_order_relaxed) + 1;
}

std::string HandleString(ResourceHandle handle) {
	return std::to_string(handle.backing_id) + ":" + std::to_string(handle.generation);
}

// AccessMode is a 2-bit mask (Read|Write); any other bit is a forged or
// corrupted enum value and must be rejected, not merged into barriers.
bool IsValidAccessBits(AccessMode access) noexcept {
	return (static_cast<uint32_t>(access) & ~0x3u) == 0;
}

} // namespace

ResourceBroker::ResourceBroker(IResourceBackingStore& backing): backing_(backing), broker_id_(NextBrokerId()) {}

ResourceBroker::Overlay* ResourceBroker::FindOverlayLocked(uint64_t backing_id) noexcept {
	const auto it = overlays_.find(backing_id);
	return it == overlays_.end() ? nullptr : &it->second;
}
const ResourceBroker::Overlay* ResourceBroker::FindOverlayLocked(uint64_t backing_id) const noexcept {
	const auto it = overlays_.find(backing_id);
	return it == overlays_.end() ? nullptr : &it->second;
}

BrokerError ResourceBroker::ClassifyHandleLocked(ResourceHandle handle) const noexcept {
	if (!handle.valid()) return BrokerError::InvalidHandle;
	const Overlay* overlay = FindOverlayLocked(handle.backing_id);
	if (overlay == nullptr) return BrokerError::UnknownResource;
	if (!overlay->attached || overlay->generation != handle.generation) return BrokerError::StaleGeneration;
	return BrokerError::Ok;
}

void ResourceBroker::InvalidateOverlayLocked(uint64_t backing_id) const {
	// overlays_ is mutable (lazy const invalidation); find directly rather
	// than via FindOverlayLocked, whose const overload would yield a
	// const Overlay* even though the map itself is mutable.
	const auto overlay_it = overlays_.find(backing_id);
	if (overlay_it == overlays_.end()) return;
	Overlay* overlay = &overlay_it->second;
	if (overlay->generation == std::numeric_limits<uint32_t>::max()) {
		overlay->retired = true;
	} else {
		overlay->generation += 1;
	}
	overlay->attached = false;
	overlay->owner = BackendOwner::Unowned;
	overlay->ref_count = 0;
	overlay->in_handoff = false;
	for (auto it = active_tokens_.begin(); it != active_tokens_.end();) {
		it = it->second.handle.backing_id == backing_id ? active_tokens_.erase(it) : std::next(it);
	}
	for (auto it = pending_handoffs_.begin(); it != pending_handoffs_.end();) {
		it = it->second.token.handle.backing_id == backing_id ? pending_handoffs_.erase(it) : std::next(it);
	}
	for (auto& [pass, declarations] : pass_usages_) {
		(void)pass;
		std::erase_if(declarations, [backing_id](const UsageDeclaration& d) {
			return d.handle.backing_id == backing_id;
		});
	}
}

BrokerResult<ResourceHandle> ResourceBroker::AttachResource(uint64_t backing_id) {
	using Result = BrokerResult<ResourceHandle>;
	if (backing_id == 0) return Result::Failure(BrokerError::InvalidArgument, "backing_id 0 is invalid");
	std::lock_guard lock(mutex_);
	Overlay* existing = FindOverlayLocked(backing_id);
	if (existing != nullptr && existing->attached) {
		return Result::Failure(BrokerError::AlreadyAttached,
		                       "backing_id " + std::to_string(backing_id) + " is already attached");
	}
	if (existing != nullptr && existing->retired) {
		return Result::Failure(BrokerError::StaleGeneration,
		                       "generation wrapped for backing_id " + std::to_string(backing_id));
	}
	// Existence is queried under the lock (as in every other entry point):
	// querying before the lock let a resource vanish between the check and
	// the attach, handing out a live handle for a dead backing resource.
	// Backing contract: QueryResource must not call back into the broker.
	if (!backing_.QueryResource(backing_id).has_value()) {
		return Result::Failure(BrokerError::UnknownResource,
		                       "backing store does not know backing_id " + std::to_string(backing_id));
	}
	Overlay& overlay = overlays_[backing_id];
	// Detach/Invalidate already bumped the tombstone generation, so an
	// existing (detached) overlay's generation IS the next incarnation's.
	const uint32_t generation = existing != nullptr ? existing->generation : 1;
	overlay = Overlay{};
	overlay.attached = true;
	overlay.generation = generation;
	return Result::Success(ResourceHandle{backing_id, generation});
}

StatusResult ResourceBroker::DetachResource(ResourceHandle handle) {
	std::lock_guard lock(mutex_);
	const BrokerError classified = ClassifyHandleLocked(handle);
	if (classified != BrokerError::Ok) {
		return StatusResult::Failure(classified, "cannot detach stale handle " + HandleString(handle));
	}
	const Overlay* overlay = FindOverlayLocked(handle.backing_id);
	if (overlay->ref_count != 0 || overlay->in_handoff) {
		return StatusResult::Failure(BrokerError::StillReferenced,
		                             "handle " + HandleString(handle) + " still has active tokens or a pending handoff");
	}
	InvalidateOverlayLocked(handle.backing_id);
	return StatusResult::Success();
}

StatusResult ResourceBroker::InvalidateBackingResource(uint64_t backing_id) {
	if (backing_id == 0) return StatusResult::Failure(BrokerError::InvalidArgument, "backing_id 0 is invalid");
	std::lock_guard lock(mutex_);
	const Overlay* overlay = FindOverlayLocked(backing_id);
	if (overlay == nullptr || !overlay->attached) {
		return StatusResult::Failure(BrokerError::UnknownResource,
		                             "no attached overlay for backing_id " + std::to_string(backing_id));
	}
	InvalidateOverlayLocked(backing_id);
	return StatusResult::Success();
}

std::optional<ResourceInfo> ResourceBroker::Lookup(ResourceHandle handle) const {
	std::lock_guard lock(mutex_);
	if (ClassifyHandleLocked(handle) != BrokerError::Ok) return std::nullopt;
	const Overlay* overlay = FindOverlayLocked(handle.backing_id);
	std::optional<BackingResourceInfo> backing = backing_.QueryResource(handle.backing_id);
	if (!backing.has_value()) {
		// Vanished without notification: invalidate now (generation bump) so
		// a backing store re-registering this backing_id cannot resurrect
		// the stale handle. Previously this left the overlay attached.
		InvalidateOverlayLocked(handle.backing_id);
		return std::nullopt;
	}
	ResourceInfo info;
	info.handle = handle;
	info.backing = *backing;
	info.owner = overlay->owner;
	info.ref_count = overlay->ref_count;
	info.in_handoff = overlay->in_handoff;
	if (backing->guest_size != 0) {
		info.cpu_modified = backing_.IsGuestRangeCpuModified(backing->guest_vaddr, backing->guest_size);
		info.gpu_modified = backing_.IsGuestRangeGpuModified(backing->guest_vaddr, backing->guest_size);
	}
	return info;
}

StatusResult ResourceBroker::PruneDetachedOverlay(uint64_t backing_id) {
	if (backing_id == 0) return StatusResult::Failure(BrokerError::InvalidArgument, "backing_id 0 is invalid");
	std::lock_guard lock(mutex_);
	const auto it = overlays_.find(backing_id);
	if (it == overlays_.end()) {
		return StatusResult::Failure(BrokerError::UnknownResource,
		                             "no overlay tombstone for backing_id " + std::to_string(backing_id));
	}
	if (it->second.attached) {
		return StatusResult::Failure(BrokerError::StillReferenced,
		                             "backing_id " + std::to_string(backing_id) + " is still attached");
	}
	overlays_.erase(it);
	return StatusResult::Success();
}

size_t ResourceBroker::attached_resource_count() const {
	std::lock_guard lock(mutex_);
	size_t count = 0;
	for (const auto& [id, overlay] : overlays_) {
		(void)id;
		if (overlay.attached) count += 1;
	}
	return count;
}

StatusResult ResourceBroker::DeclareUsage(PassId pass, std::span<const UsageDeclaration> declarations) {
	if (!pass.valid()) return StatusResult::Failure(BrokerError::InvalidArgument, "pass id 0 is invalid");
	std::lock_guard lock(mutex_);
	for (const UsageDeclaration& decl : declarations) {
		const BrokerError classified = ClassifyHandleLocked(decl.handle);
		if (classified != BrokerError::Ok) {
			return StatusResult::Failure(classified, "cannot declare usage for handle " + HandleString(decl.handle));
		}
		if (decl.access == AccessMode::None) {
			return StatusResult::Failure(BrokerError::InvalidUsage,
			                             "usage for handle " + HandleString(decl.handle) + " declares no access");
		}
		if (!IsValidAccessBits(decl.access)) {
			return StatusResult::Failure(BrokerError::InvalidUsage,
			                             "usage for handle " + HandleString(decl.handle) + " declares invalid access bits");
		}
		if (!backing_.QueryResource(decl.handle.backing_id).has_value()) {
			// Lazily invalidate the vanished overlay (generation bump) so the
			// stale handle cannot resurrect if the backing_id is re-registered.
			InvalidateOverlayLocked(decl.handle.backing_id);
			return StatusResult::Failure(BrokerError::UnknownResource,
			                             "backing resource vanished for handle " + HandleString(decl.handle));
		}
	}
	std::vector<UsageDeclaration>& stored = pass_usages_[pass.value];
	for (const UsageDeclaration& decl : declarations) {
		const auto existing = std::find_if(stored.begin(), stored.end(), [&](const UsageDeclaration& d) {
			return d.handle == decl.handle && d.stage == decl.stage;
		});
		if (existing != stored.end()) {
			existing->access = MergeAccess(existing->access, decl.access);
		} else {
			stored.push_back(decl);
		}
	}
	return StatusResult::Success();
}

StatusResult ResourceBroker::DeclareUsage(PassId pass, UsageDeclaration declaration) {
	return DeclareUsage(pass, std::span<const UsageDeclaration>{&declaration, 1});
}

BrokerResult<std::vector<BarrierRequirement>> ResourceBroker::DeriveBarriers(PassId pass) const {
	using Result = BrokerResult<std::vector<BarrierRequirement>>;
	if (!pass.valid()) return Result::Failure(BrokerError::InvalidArgument, "pass id 0 is invalid");
	std::lock_guard lock(mutex_);
	const auto it = pass_usages_.find(pass.value);
	if (it == pass_usages_.end()) return Result::Success({});
	// Lazily invalidate declarations whose backing resource vanished without
	// notification (generation bump, usages dropped by the invalidator), so
	// barriers are never derived for a resurrectable stale handle. Collect
	// ids first: invalidating mutates pass_usages_ and would spoil `it`.
	{
		std::vector<uint64_t> vanished;
		for (const UsageDeclaration& decl : it->second) {
			if (ClassifyHandleLocked(decl.handle) == BrokerError::Ok &&
			    !backing_.QueryResource(decl.handle.backing_id).has_value() &&
			    std::find(vanished.begin(), vanished.end(), decl.handle.backing_id) == vanished.end()) {
				// Deduped: several stages may declare the same handle, and
				// invalidating twice would bump the generation twice.
				vanished.push_back(decl.handle.backing_id);
			}
		}
		for (const uint64_t backing_id : vanished) InvalidateOverlayLocked(backing_id);
	}
	const auto live = pass_usages_.find(pass.value);
	if (live == pass_usages_.end() || live->second.empty()) return Result::Success({});
	struct Pending {
		BarrierRequirement requirement;
		bool stage_from_write = false;
	};
	std::vector<Pending> merged;
	for (const UsageDeclaration& decl : live->second) {
		const auto existing = std::find_if(merged.begin(), merged.end(), [&](const Pending& p) {
			return p.requirement.handle == decl.handle;
		});
		if (existing == merged.end()) {
			merged.push_back(Pending{BarrierRequirement{decl.handle, decl.access, decl.stage}, HasWrite(decl.access)});
		} else {
			existing->requirement.access = MergeAccess(existing->requirement.access, decl.access);
			if (!existing->stage_from_write && HasWrite(decl.access)) {
				existing->requirement.stage = decl.stage;
				existing->stage_from_write = true;
			}
		}
	}
	std::vector<BarrierRequirement> result;
	result.reserve(merged.size());
	for (const Pending& pending : merged) result.push_back(pending.requirement);
	return Result::Success(std::move(result));
}

StatusResult ResourceBroker::ClearPassUsage(PassId pass) {
	if (!pass.valid()) return StatusResult::Failure(BrokerError::InvalidArgument, "pass id 0 is invalid");
	std::lock_guard lock(mutex_);
	pass_usages_.erase(pass.value);
	return StatusResult::Success();
}

OwnershipToken ResourceBroker::IssueTokenLocked(ResourceHandle handle, BackendOwner owner) {
	const uint64_t token_id = next_token_id_++;
	const uint64_t issued = ++timeline_value_;
	active_tokens_.emplace(token_id, TokenRecord{handle, owner, issued});
	return OwnershipToken{handle, owner, token_id, handle.generation, issued};
}

BrokerResult<OwnershipToken> ResourceBroker::AcquireLocked(ResourceHandle handle, BackendOwner owner, AccessMode access) {
	using Result = BrokerResult<OwnershipToken>;
	const BrokerError classified = ClassifyHandleLocked(handle);
	if (classified != BrokerError::Ok) {
		return Result::Failure(classified, "cannot acquire handle " + HandleString(handle));
	}
	if (owner == BackendOwner::Unowned) {
		return Result::Failure(BrokerError::InvalidArgument, "cannot acquire with owner Unowned");
	}
	if (access == AccessMode::None) {
		return Result::Failure(BrokerError::InvalidUsage, "acquire of " + HandleString(handle) + " declares no access");
	}
	if (!IsValidAccessBits(access)) {
		return Result::Failure(BrokerError::InvalidUsage,
		                       "acquire of " + HandleString(handle) + " declares invalid access bits");
	}
	if (owner == BackendOwner::SharedRead && HasWrite(access)) {
		return Result::Failure(BrokerError::InvalidUsage,
		                       "SharedRead acquire of " + HandleString(handle) + " declares Write access");
	}
	if (!backing_.QueryResource(handle.backing_id).has_value()) {
		InvalidateOverlayLocked(handle.backing_id);
		return Result::Failure(BrokerError::UnknownResource,
		                       "backing resource vanished for handle " + HandleString(handle));
	}
	Overlay* overlay = FindOverlayLocked(handle.backing_id);
	if (overlay->in_handoff) {
		return Result::Failure(BrokerError::ResourceInHandoff,
		                       "handle " + HandleString(handle) + " is mid-handoff");
	}
	if (owner == BackendOwner::SharedRead) {
		if (overlay->owner != BackendOwner::Unowned && overlay->owner != BackendOwner::SharedRead) {
			return Result::Failure(BrokerError::DoubleOwnership,
			                       "handle " + HandleString(handle) + " is exclusively held by " +
			                           std::string(ToString(overlay->owner)));
		}
		overlay->owner = BackendOwner::SharedRead;
		overlay->ref_count += 1;
	} else {
		if (overlay->owner != BackendOwner::Unowned) {
			return Result::Failure(BrokerError::DoubleOwnership,
			                       "handle " + HandleString(handle) + " is already held by " +
			                           std::string(ToString(overlay->owner)));
		}
		overlay->owner = owner;
		overlay->ref_count = 1;
	}
	return Result::Success(IssueTokenLocked(handle, owner));
}

BrokerResult<OwnershipToken> ResourceBroker::Acquire(PassId pass, ResourceHandle handle, BackendOwner owner) {
	using Result = BrokerResult<OwnershipToken>;
	if (!pass.valid()) return Result::Failure(BrokerError::InvalidArgument, "pass id 0 is invalid");
	std::lock_guard lock(mutex_);
	const BrokerError classified = ClassifyHandleLocked(handle);
	if (classified != BrokerError::Ok) {
		return Result::Failure(classified, "cannot acquire handle " + HandleString(handle));
	}
	AccessMode access = AccessMode::None;
	const auto it = pass_usages_.find(pass.value);
	if (it != pass_usages_.end()) {
		for (const UsageDeclaration& decl : it->second) {
			if (decl.handle == handle) access = MergeAccess(access, decl.access);
		}
	}
	if (access == AccessMode::None) {
		return Result::Failure(BrokerError::NoUsageDeclared,
		                       "pass " + std::to_string(pass.value) + " declared no usage for handle " +
		                           HandleString(handle));
	}
	return AcquireLocked(handle, owner, access);
}

BrokerResult<OwnershipToken> ResourceBroker::Acquire(ResourceHandle handle, BackendOwner owner, UsageDeclaration usage) {
	using Result = BrokerResult<OwnershipToken>;
	if (!(usage.handle == handle)) {
		return Result::Failure(BrokerError::InvalidArgument,
		                       "usage handle " + HandleString(usage.handle) + " != acquire handle " + HandleString(handle));
	}
	std::lock_guard lock(mutex_);
	return AcquireLocked(handle, owner, usage.access);
}

StatusResult ResourceBroker::Release(const OwnershipToken& token) {
	std::lock_guard lock(mutex_);
	const auto it = active_tokens_.find(token.token_id);
	if (it == active_tokens_.end() || !(it->second.handle == token.handle) || it->second.owner != token.owner ||
	    it->second.issued_timeline != token.issued_timeline || token.handle.generation != token.generation) {
		return StatusResult::Failure(BrokerError::TokenNotActive,
		                             "token " + std::to_string(token.token_id) + " is not active");
	}
	active_tokens_.erase(it);
	if (Overlay* overlay = FindOverlayLocked(token.handle.backing_id); overlay != nullptr && overlay->attached &&
	                                                                 overlay->generation == token.generation) {
		if (token.owner == BackendOwner::SharedRead) {
			if (overlay->ref_count != 0) overlay->ref_count -= 1;
			if (overlay->ref_count == 0) overlay->owner = BackendOwner::Unowned;
		} else {
			overlay->owner = BackendOwner::Unowned;
			overlay->ref_count = 0;
		}
	}
	return StatusResult::Success();
}

SyncPoint ResourceBroker::SignalTimeline() {
	std::lock_guard lock(mutex_);
	return SyncPoint{broker_id_, ++timeline_value_};
}

BrokerResult<HandoffToken> ResourceBroker::Handoff(const OwnershipToken& token, BackendOwner to_owner,
                                                   const SyncPoint& sync) {
	using Result = BrokerResult<HandoffToken>;
	std::lock_guard lock(mutex_);
	const auto it = active_tokens_.find(token.token_id);
	if (it == active_tokens_.end() || !(it->second.handle == token.handle) || it->second.owner != token.owner ||
	    it->second.issued_timeline != token.issued_timeline || token.handle.generation != token.generation) {
		return Result::Failure(BrokerError::TokenNotActive, "handoff token " + std::to_string(token.token_id) + " is not active");
	}
	if (ClassifyHandleLocked(token.handle) != BrokerError::Ok) {
		return Result::Failure(BrokerError::StaleGeneration, "handoff handle " + HandleString(token.handle) + " is stale");
	}
	if (token.owner == BackendOwner::SharedRead) {
		return Result::Failure(BrokerError::InvalidOwnerTransition, "SharedRead tokens cannot be handed off; release readers first");
	}
	if (to_owner != BackendOwner::Native && to_owner != BackendOwner::Fallback) {
		return Result::Failure(BrokerError::InvalidOwnerTransition,
		                       std::string("handoff target must be Native or Fallback, got ") + ToString(to_owner));
	}
	if (to_owner == token.owner) {
		return Result::Failure(BrokerError::InvalidOwnerTransition, "handoff to the same owner is not a transfer");
	}
	if (!sync.valid()) {
		return Result::Failure(BrokerError::SyncPointRequired, "handoff requires a signalled SyncPoint");
	}
	if (sync.broker_id != broker_id_) {
		return Result::Failure(BrokerError::SyncPointForeign, "SyncPoint was minted by another broker");
	}
	if (sync.timeline_value <= it->second.issued_timeline) {
		return Result::Failure(BrokerError::SyncPointStale,
		                       "SyncPoint predates the sender token; signal timeline after acquiring");
	}
	Overlay* overlay = FindOverlayLocked(token.handle.backing_id);
	if (overlay == nullptr || overlay->in_handoff) {
		return Result::Failure(BrokerError::ResourceInHandoff, "handle " + HandleString(token.handle) + " is already mid-handoff");
	}
	if (!backing_.QueryResource(token.handle.backing_id).has_value()) {
		// Vanished without InvalidateBackingResource: lazily invalidate
		// (drops the sender token, `it` included) instead of recording a
		// handoff for a dead backing resource. Same rule as Acquire/Lookup.
		InvalidateOverlayLocked(token.handle.backing_id);
		return Result::Failure(BrokerError::UnknownResource,
		                       "backing resource vanished for handle " + HandleString(token.handle));
	}
	active_tokens_.erase(it);
	overlay->in_handoff = true;
	overlay->ref_count = 0; // owner field keeps naming the sender until accept
	HandoffToken handoff{token.handle, token.owner, to_owner, next_handoff_id_++, token.generation, sync};
	pending_handoffs_.emplace(handoff.handoff_id, HandoffRecord{handoff});
	return Result::Success(handoff);
}

BrokerResult<OwnershipToken> ResourceBroker::AcceptHandoff(const HandoffToken& handoff, BackendOwner expected_to,
                                                           const SyncPoint& sync) {
	using Result = BrokerResult<OwnershipToken>;
	std::lock_guard lock(mutex_);
	const auto it = pending_handoffs_.find(handoff.handoff_id);
	if (it == pending_handoffs_.end()) {
		return Result::Failure(BrokerError::HandoffNotPending,
		                       "handoff " + std::to_string(handoff.handoff_id) + " is not pending");
	}
	if (!(it->second.token == handoff)) {
		return Result::Failure(BrokerError::HandoffStale, "presented handoff does not match the pending record");
	}
	if (ClassifyHandleLocked(handoff.handle) != BrokerError::Ok) {
		return Result::Failure(BrokerError::HandoffStale, "handoff handle " + HandleString(handoff.handle) + " is stale");
	}
	if (expected_to != handoff.to_owner) {
		return Result::Failure(BrokerError::WrongOwner,
		                       std::string("expected receiver ") + ToString(handoff.to_owner) + ", got " + ToString(expected_to));
	}
	if (!sync.valid()) {
		return Result::Failure(BrokerError::SyncPointRequired, "accept requires the SyncPoint recorded at handoff");
	}
	if (sync.broker_id != broker_id_) {
		return Result::Failure(BrokerError::SyncPointForeign, "SyncPoint was minted by another broker");
	}
	if (!(sync == handoff.sync_point)) {
		return Result::Failure(BrokerError::SyncPointMismatch, "presented SyncPoint differs from the handoff SyncPoint");
	}
	if (!backing_.QueryResource(handoff.handle.backing_id).has_value()) {
		// Vanished while pending: invalidate (drops the pending record,
		// `it` included) rather than issuing a token for a dead resource.
		InvalidateOverlayLocked(handoff.handle.backing_id);
		return Result::Failure(BrokerError::UnknownResource,
		                       "backing resource vanished for handle " + HandleString(handoff.handle));
	}
	pending_handoffs_.erase(it);
	Overlay* overlay = FindOverlayLocked(handoff.handle.backing_id);
	if (overlay == nullptr) {
		// Unreachable while the pending-implies-attached invariant holds;
		// fail closed instead of dereferencing null if it ever breaks.
		return Result::Failure(BrokerError::HandoffStale, "pending handoff has no overlay");
	}
	overlay->in_handoff = false;
	overlay->owner = handoff.to_owner;
	overlay->ref_count = 1;
	return Result::Success(IssueTokenLocked(handoff.handle, handoff.to_owner));
}

BrokerResult<OwnershipToken> ResourceBroker::CancelHandoff(const HandoffToken& handoff) {
	using Result = BrokerResult<OwnershipToken>;
	std::lock_guard lock(mutex_);
	const auto it = pending_handoffs_.find(handoff.handoff_id);
	if (it == pending_handoffs_.end()) {
		return Result::Failure(BrokerError::HandoffNotPending,
		                       "handoff " + std::to_string(handoff.handoff_id) + " is not pending");
	}
	if (!(it->second.token == handoff)) {
		return Result::Failure(BrokerError::HandoffStale, "presented handoff does not match the pending record");
	}
	if (ClassifyHandleLocked(handoff.handle) != BrokerError::Ok) {
		return Result::Failure(BrokerError::HandoffStale, "handoff handle " + HandleString(handoff.handle) + " is stale");
	}
	if (!backing_.QueryResource(handoff.handle.backing_id).has_value()) {
		// Vanished while pending: invalidate (drops the pending record,
		// `it` included) rather than re-issuing a token for a dead resource.
		InvalidateOverlayLocked(handoff.handle.backing_id);
		return Result::Failure(BrokerError::UnknownResource,
		                       "backing resource vanished for handle " + HandleString(handoff.handle));
	}
	pending_handoffs_.erase(it);
	Overlay* overlay = FindOverlayLocked(handoff.handle.backing_id);
	if (overlay == nullptr) {
		// Unreachable while the pending-implies-attached invariant holds;
		// fail closed instead of dereferencing null if it ever breaks.
		return Result::Failure(BrokerError::HandoffStale, "pending handoff has no overlay");
	}
	overlay->in_handoff = false;
	overlay->owner = handoff.from_owner;
	overlay->ref_count = 1;
	return Result::Success(IssueTokenLocked(handoff.handle, handoff.from_owner));
}

} // namespace Libs::Graphics::NativeBackend
