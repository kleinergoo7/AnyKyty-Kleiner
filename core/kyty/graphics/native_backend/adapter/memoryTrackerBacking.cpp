#include "graphics/native_backend/adapter/memoryTrackerBacking.h"

#include <cinttypes>
#include <cstdio>
#include <limits>
#include <utility>

#if defined(ANYPS5_KYTY)
#include "graphics/host_gpu/memoryTracker.h"
#include "graphics/host_gpu/regionDefinitions.h"
#include "graphics/host_gpu/renderer/cache/guestMirror.h"
#endif

namespace Libs::Graphics::NativeBackend {
namespace {

bool RangeOverflows(uint64_t vaddr, uint64_t size) noexcept {
	return size != 0 && vaddr > std::numeric_limits<uint64_t>::max() - size;
}

} // namespace

MemoryTrackerBackingStore::MemoryTrackerBackingStore(IGuestDirtyQuery* dirty_query,
                                                     IGuestMirrorResidencyQuery* mirror_query):
	dirty_query_(dirty_query), mirror_query_(mirror_query) {}

uint64_t MemoryTrackerBackingStore::RegisterGuestRange(GuestRangeDescriptor descriptor) {
	if (descriptor.size == 0 || RangeOverflows(descriptor.vaddr, descriptor.size)) return 0;
	std::lock_guard lock(mutex_);
	const auto existing = live_id_by_vaddr_.find(descriptor.vaddr);
	if (existing != live_id_by_vaddr_.end()) {
		const uint64_t old_id = existing->second;
		const auto it = ranges_by_id_.find(old_id);
		if (it != ranges_by_id_.end() && it->second.live && it->second.descriptor.size == descriptor.size) {
			it->second.descriptor = std::move(descriptor); // same range, refreshed descriptor
			return old_id;
		}
		// Different size (or a stale/dead entry): retire the old token
		// FIRST, inline under mutex_ -- calling UnregisterGuestRange()
		// here would re-lock the non-recursive mutex_, and calling the
		// broker (InvalidateBackingResource) from here would invert the
		// broker->adapter lock order (broker queries QueryResource under
		// its own mutex). The broker drops the old overlay lazily when
		// its next Lookup/Acquire sees QueryResource(old_id) == nullopt.
		const bool was_live = it != ranges_by_id_.end() && it->second.live;
		const uint64_t old_size = was_live ? it->second.descriptor.size : 0;
		if (was_live) {
			it->second.live = false; // same tombstone as UnregisterGuestRange
			orphan_avoidance_count_ += 1;
			if (orphan_avoidance_count_ == 1) { // warn once per store (adapter precedent: vulkanBackend.cpp)
				std::fprintf(stderr,
				             "native_backend_adapter: WARNING: RegisterGuestRange(vaddr=0x%" PRIx64
				             ", size=%" PRIu64 ") supersedes live range (vaddr=0x%" PRIx64 ", size=%" PRIu64
				             ", backing_id=%" PRIu64 "); old token retired, broker overlay will vanish lazily\n",
				             descriptor.vaddr, descriptor.size, descriptor.vaddr, old_size, old_id);
				std::fflush(stderr);
			}
		} else {
			// Old token unknown/already dead (should be unreachable via the
			// public API): proceed with minting, but never leave
			// live_id_by_vaddr_ pointing at the dead id (erased below).
			std::fprintf(stderr,
			             "native_backend_adapter: WARNING: RegisterGuestRange(vaddr=0x%" PRIx64
			             ", size=%" PRIu64 ") found stale backing_id=%" PRIu64 " for vaddr; discarding it and minting a new token\n",
			             descriptor.vaddr, descriptor.size, old_id);
			std::fflush(stderr);
		}
		live_id_by_vaddr_.erase(existing);
	}
	uint64_t backing_id = next_backing_id_++;
	if (backing_id == 0) backing_id = next_backing_id_++; // wrapped: 0 is the invalid token
	RegisteredRange entry;
	entry.descriptor = std::move(descriptor);
	entry.live = true;
	const uint64_t vaddr = entry.descriptor.vaddr;
	ranges_by_id_.emplace(backing_id, std::move(entry));
	live_id_by_vaddr_[vaddr] = backing_id;
	return backing_id;
}

bool MemoryTrackerBackingStore::UnregisterGuestRange(uint64_t backing_id) {
	std::lock_guard lock(mutex_);
	const auto it = ranges_by_id_.find(backing_id);
	if (it == ranges_by_id_.end() || !it->second.live) return false;
	it->second.live = false;
	const auto live = live_id_by_vaddr_.find(it->second.descriptor.vaddr);
	if (live != live_id_by_vaddr_.end() && live->second == backing_id) live_id_by_vaddr_.erase(live);
	return true;
}

uint64_t MemoryTrackerBackingStore::BackingIdForRange(uint64_t vaddr, uint64_t size) const {
	std::lock_guard lock(mutex_);
	const auto it = live_id_by_vaddr_.find(vaddr);
	if (it == live_id_by_vaddr_.end()) return 0;
	const auto range = ranges_by_id_.find(it->second);
	if (range == ranges_by_id_.end() || !range->second.live || range->second.descriptor.size != size) return 0;
	return it->second;
}

size_t MemoryTrackerBackingStore::registered_range_count() const {
	std::lock_guard lock(mutex_);
	size_t count = 0;
	for (const auto& [id, entry] : ranges_by_id_) {
		(void)id;
		if (entry.live) count += 1;
	}
	return count;
}

uint64_t MemoryTrackerBackingStore::orphan_avoidance_count() const {
	std::lock_guard lock(mutex_);
	return orphan_avoidance_count_;
}

std::optional<BackingResourceInfo> MemoryTrackerBackingStore::QueryResource(uint64_t backing_id) const {
	std::lock_guard lock(mutex_);
	const auto it = ranges_by_id_.find(backing_id);
	if (it == ranges_by_id_.end() || !it->second.live) return std::nullopt;
	const GuestRangeDescriptor& desc = it->second.descriptor;
	BackingResourceInfo info;
	info.backing_id = backing_id;
	info.name = desc.name;
	info.kind = desc.kind;
	info.residency = desc.residency;
	info.size_bytes = desc.size;
	info.format_tag = desc.format_tag;
	info.guest_vaddr = desc.vaddr;
	info.guest_size = desc.size;
	// Live tier derivation: a range the mirror holds and has ready is
	// GuestMirror-resident regardless of the registration hint. Holds
	// without readiness (bound but not ready, or merely inside the guest
	// span) keeps the hint -- the enum has no Partial tier and this
	// adapter does not invent one.
	if (mirror_query_ != nullptr && mirror_query_->IsResident(desc.vaddr, desc.size)) {
		info.residency = ResidencyTier::GuestMirror;
	}
	return info;
}

bool MemoryTrackerBackingStore::IsGuestRangeCpuModified(uint64_t vaddr, uint64_t size) const {
	if (dirty_query_ == nullptr || size == 0) return false;
	return dirty_query_->IsCpuModified(vaddr, size);
}

bool MemoryTrackerBackingStore::IsGuestRangeGpuModified(uint64_t vaddr, uint64_t size) const {
	if (dirty_query_ == nullptr || size == 0) return false;
	return dirty_query_->IsGpuModified(vaddr, size);
}

#if defined(ANYPS5_KYTY)
bool MemoryTrackerDirtyQuery::IsCpuModified(uint64_t vaddr, uint64_t size) const {
	if (tracker_ == nullptr || size == 0) return false;
	// MemoryTracker::IsRegionCpuModified EXITs on out-of-guest-space
	// ranges; never forward those. An untracked (managerless) region
	// inside guest space reports true from the tracker, as intended.
	if (!GuestRange {vaddr, size}.Valid()) return false;
	return tracker_->IsRegionCpuModified(vaddr, size);
}

bool MemoryTrackerDirtyQuery::IsGpuModified(uint64_t vaddr, uint64_t size) const {
	if (tracker_ == nullptr || size == 0) return false;
	if (!GuestRange {vaddr, size}.Valid()) return true; // conservative, as MayBeGpuModified
	if (!tracker_->MayBeGpuModified(vaddr, size)) return false;
	return tracker_->IsRegionGpuModified(vaddr, size);
}

bool GuestMirrorResidencyQuery::Holds(uint64_t vaddr, uint64_t size) const {
	return mirror_ != nullptr && mirror_->Holds(vaddr, size);
}

bool GuestMirrorResidencyQuery::IsResident(uint64_t vaddr, uint64_t size) const {
	return mirror_ != nullptr && mirror_->Holds(vaddr, size) && mirror_->Ready(vaddr, size);
}
#endif // defined(ANYPS5_KYTY)

} // namespace Libs::Graphics::NativeBackend
