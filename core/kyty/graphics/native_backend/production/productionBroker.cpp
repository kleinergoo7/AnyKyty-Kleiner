#include "graphics/native_backend/production/productionBroker.h"

#if defined(ANYPS5_KYTY)
#include "graphics/host_gpu/regionDefinitions.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#endif

#include <utility>

namespace Libs::Graphics::NativeBackend {

struct ProductionBrokerStackAccess {
	static void SetTimelineUsable(ProductionBrokerStack& stack, bool usable) { stack.timeline_usable_ = usable; }

	static void WireTimeline(ProductionBrokerStack& stack, ITimeline* timeline,
	                         std::unique_ptr<ITimeline> owned_timeline) {
		stack.owned_timeline_ = std::move(owned_timeline);
		stack.timeline_ = timeline;
		stack.timeline_usable_ = (timeline != nullptr) && timeline->valid();
		if (timeline != nullptr && stack.broker_ != nullptr) {
			stack.sync_ = std::make_unique<BrokerTimelineSync>(*stack.broker_, *timeline);
		}
	}

	static void WireQueries(ProductionBrokerStack& stack, IGuestDirtyQuery* dirty_query,
	                        IGuestMirrorResidencyQuery* mirror_query,
	                        std::unique_ptr<IGuestDirtyQuery> owned_dirty,
	                        std::unique_ptr<IGuestMirrorResidencyQuery> owned_mirror) {
		stack.owned_dirty_query_ = std::move(owned_dirty);
		stack.owned_mirror_query_ = std::move(owned_mirror);
		stack.backing_ = std::make_unique<MemoryTrackerBackingStore>(dirty_query, mirror_query);
		stack.broker_ = std::make_unique<ResourceBroker>(*stack.backing_);
	}
};

bool ProductionBrokerStack::timeline_valid() const noexcept {
	return timeline_ != nullptr && timeline_usable_;
}

std::unique_ptr<ProductionBrokerStack> CreateProductionBrokerStack(IGuestDirtyQuery* dirty_query,
                                                                   IGuestMirrorResidencyQuery* mirror_query,
                                                                   ITimeline* timeline) {
	auto stack = std::make_unique<ProductionBrokerStack>();
	ProductionBrokerStackAccess::WireQueries(*stack, dirty_query, mirror_query, nullptr, nullptr);
	ProductionBrokerStackAccess::WireTimeline(*stack, timeline, nullptr);
	return stack;
}

#if defined(ANYPS5_KYTY)
namespace {

std::unique_ptr<ProductionBrokerStack> CreateWithOwnedQueries(std::unique_ptr<IGuestDirtyQuery> owned_dirty,
                                                              std::unique_ptr<IGuestMirrorResidencyQuery> owned_mirror,
                                                              vk::Device device) {
	auto stack = std::make_unique<ProductionBrokerStack>();
	IGuestDirtyQuery* const dirty = owned_dirty.get();
	IGuestMirrorResidencyQuery* const mirror = owned_mirror.get();
	ProductionBrokerStackAccess::WireQueries(*stack, dirty, mirror, std::move(owned_dirty), std::move(owned_mirror));
	if (device != nullptr) {
		auto owned_timeline = std::make_unique<VulkanTimelineSemaphore>(device);
		const bool usable = owned_timeline->valid();
		ITimeline* const timeline = owned_timeline.get();
		ProductionBrokerStackAccess::WireTimeline(*stack, timeline, std::move(owned_timeline));
		ProductionBrokerStackAccess::SetTimelineUsable(*stack, usable);
	}
	return stack;
}

} // namespace

std::unique_ptr<ProductionBrokerStack> CreateProductionBrokerStack(Libs::Graphics::MemoryTracker* tracker,
                                                                   Libs::Graphics::GuestMirror* mirror,
                                                                   vk::Device device) {
	std::unique_ptr<IGuestDirtyQuery> owned_dirty;
	if (tracker != nullptr) owned_dirty = std::make_unique<MemoryTrackerDirtyQuery>(*tracker);
	std::unique_ptr<IGuestMirrorResidencyQuery> owned_mirror;
	if (mirror != nullptr) owned_mirror = std::make_unique<GuestMirrorResidencyQuery>(mirror);
	return CreateWithOwnedQueries(std::move(owned_dirty), std::move(owned_mirror), device);
}

std::unique_ptr<ProductionBrokerStack> CreateProductionBrokerStack(Libs::Graphics::BufferCache& buffers,
                                                                   vk::Device device) {
	auto owned_dirty = std::make_unique<BufferCacheDirtyQuery>(&buffers);
	std::unique_ptr<IGuestMirrorResidencyQuery> owned_mirror;
	if (auto* mirror = buffers.GetGuestMirror(); mirror != nullptr) {
		owned_mirror = std::make_unique<GuestMirrorResidencyQuery>(mirror);
	}
	return CreateWithOwnedQueries(std::move(owned_dirty), std::move(owned_mirror), device);
}

bool BufferCacheDirtyQuery::IsCpuModified(uint64_t vaddr, uint64_t size) const {
	if (buffers_ == nullptr || size == 0) return false;
	// BufferCache::IsRegionCpuModified forwards straight to the tracker,
	// which EXITs on out-of-guest-space ranges: never forward those.
	if (!GuestRange {vaddr, size}.Valid()) return false;
	return buffers_->IsRegionCpuModified(vaddr, size);
}

bool BufferCacheDirtyQuery::IsGpuModified(uint64_t vaddr, uint64_t size) const {
	if (buffers_ == nullptr || size == 0) return false;
	if (!GuestRange {vaddr, size}.Valid()) return true; // conservative, as MayBeGpuModified
	if (!buffers_->MayBeGpuModified(vaddr, size)) return false;
	return buffers_->IsRegionGpuModified(vaddr, size);
}

#endif // defined(ANYPS5_KYTY)

} // namespace Libs::Graphics::NativeBackend
