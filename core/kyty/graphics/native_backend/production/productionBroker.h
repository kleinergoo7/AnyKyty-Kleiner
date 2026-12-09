#pragma once

// Production ResourceBroker construction (Workstream ARCH, Task 1).
//
// One factory builds the whole broker stack the frozen renderer exposes to
// the broker facade, with every piece owned by the returned stack (the
// caller owns the stack; nothing here is a process singleton anymore):
//
//   MemoryTrackerDirtyQuery / BufferCacheDirtyQuery (dirty facts)
//     -> MemoryTrackerBackingStore (IResourceBackingStore over range tokens)
//       -> ResourceBroker (overlay generations/tokens/handoff)
//   VulkanTimelineSemaphore (ANYPS5_KYTY) or caller ITimeline
//     -> BrokerTimelineSync (SyncPoint <-> timeline value, foreign reject)
//
// Three construction entry points, pick by what the caller already owns:
//
//   1. CreateProductionBrokerStack(MemoryTracker*, GuestMirror*, vk::Device)
//      [ANYPS5_KYTY only] The specified production form: dirty facts come
//      from the real MemoryTracker, residency from the real GuestMirror,
//      timeline is a VulkanTimelineSemaphore on the renderer device. The
//      stack owns the query wrappers and the semaphore; tracker/mirror/
//      device stay owned by the caller and must outlive the stack.
//
//   2. CreateProductionBrokerStack(BufferCache&, vk::Device)
//      [ANYPS5_KYTY only] RenderContext-ready form. BufferCache owns the
//      real MemoryTracker as a private member (bufferCache.h:619, no
//      accessor exists) but exposes the same facts publicly
//      (IsRegionCpuModified/IsRegionGpuModified/MayBeGpuModified), so this
//      overload queries through BufferCache instead. It needs zero edits
//      outside native_backend/. If the integrator prefers form 1, the
//      follow-up is one accessor in bufferCache.h
//      (`MemoryTracker& GetMemoryTracker()`) and deleting the BufferCache
//      query wrapper -- the stack/broker/timeline wiring is identical.
//
//   3. CreateProductionBrokerStack(IGuestDirtyQuery*, IGuestMirrorResidencyQuery*, ITimeline*)
//      [always] Non-owning form over abstract queries/timeline. This is the
//      GPU-free test form (fakes) and the fallback if a caller already owns
//      query objects. Lifetime stays with the caller.
//
// Lifetime / destruction order (enforced by member declaration order):
// timeline_sync dies first, then the owned timeline, then the broker, then
// the backing store, then the owned query wrappers. The stack is
// deliberately neither copyable nor movable: BrokerTimelineSync holds
// references to the broker and timeline, so moving the stack would strand
// them. Always hold it via std::unique_ptr (the factory returns one).
//
// Failure policy: creation is best-effort, never EXIT. A null tracker /
// mirror / BufferCache guest mirror degrades that one fact source
// (documented on MemoryTrackerBackingStore); a null device or a failed
// VulkanTimelineSemaphore creation leaves timeline() present but
// timeline_valid()==false and every sync op failing cleanly. valid() means
// broker+backing exist; check timeline_valid() before arming handoffs.
//
// Exact integrator insertion (follow-up, NOT done here -- renderContext.*
// and the two ad-hoc call sites are main-session files):
//
//   * renderContext.h: include this header, add public
//       NativeBackend::ProductionBrokerStack* GetNativeBroker() noexcept
//     and, AFTER m_buffer_cache in the private member block (so the stack
//     is destroyed before BufferCache/tracker/mirror), add
//       std::unique_ptr<NativeBackend::ProductionBrokerStack> m_native_broker;
//   * renderContext.cpp RenderContext ctor body, after m_ray_tracing is
//     created (BufferCache ctor has completed by then, so its MemoryTracker
//     and GuestMirror exist; graphics.device is already live):
//       m_native_broker = NativeBackend::CreateProductionBrokerStack(m_buffer_cache, graphics.device);
//   * renderCompute.cpp NativeComputeState: replace the two ad-hoc
//     make_unique<MemoryTrackerBackingStore>(nullptr,nullptr) /
//     make_unique<ResourceBroker> lines in NativeComputeEnsure with one
//     retained ProductionBrokerStack obtained from
//     command.GetContext().GetNativeBroker() (fall back to a form-3 stack
//     over null queries only if RenderContext wiring is not yet in), then
//     use stack->backing_store() / stack->broker().
//   * swapchain.cpp NativeCompositeState::NativeCompositeEnsure: same
//     replacement for its two ad-hoc lines, using the Presenter's
//     RenderContext (*owner.render_context).GetNativeBroker() instead of a
//     second stack: one broker per RenderContext, shared by consumers.

#include "graphics/native_backend/adapter/memoryTrackerBacking.h"
#include "graphics/native_backend/adapter/timelineSync.h"
#include "graphics/native_backend/resourceBroker/resourceBroker.h"

#include <cstdint>
#include <memory>

namespace Libs::Graphics {
class BufferCache;
class GuestMirror;
class MemoryTracker;
} // namespace Libs::Graphics

namespace Libs::Graphics::NativeBackend {

#if defined(ANYPS5_KYTY)
// Dirty query over BufferCache's public tracker wrappers: the same
// IsRegionCpuModified / MayBeGpuModified+IsRegionGpuModified facts (and the
// same invalid-range conservatism) as MemoryTrackerDirtyQuery, without
// needing access to BufferCache's private MemoryTracker member.
class BufferCacheDirtyQuery final : public IGuestDirtyQuery {
public:
	explicit BufferCacheDirtyQuery(Libs::Graphics::BufferCache* buffers) noexcept : buffers_(buffers) {}
	BufferCacheDirtyQuery(const BufferCacheDirtyQuery&) = delete;
	BufferCacheDirtyQuery& operator=(const BufferCacheDirtyQuery&) = delete;

	[[nodiscard]] bool IsCpuModified(uint64_t vaddr, uint64_t size) const override;
	[[nodiscard]] bool IsGpuModified(uint64_t vaddr, uint64_t size) const override;

private:
	Libs::Graphics::BufferCache* buffers_; // non-owning, must outlive this query
};
#endif // defined(ANYPS5_KYTY)

class ProductionBrokerStack final {
public:
	ProductionBrokerStack() = default;
	~ProductionBrokerStack() = default;
	ProductionBrokerStack(const ProductionBrokerStack&) = delete;
	ProductionBrokerStack& operator=(const ProductionBrokerStack&) = delete;
	// Deliberately not movable: BrokerTimelineSync references the broker and
	// timeline members by address (see header). Hold via unique_ptr.
	ProductionBrokerStack(ProductionBrokerStack&&) = delete;
	ProductionBrokerStack& operator=(ProductionBrokerStack&&) = delete;

	[[nodiscard]] bool valid() const noexcept { return backing_ != nullptr && broker_ != nullptr; }
	// True only when a timeline exists and, for the Vulkan form, its
	// semaphore was created. Form-3 stacks with a null timeline report false.
	[[nodiscard]] bool timeline_valid() const noexcept;

	[[nodiscard]] MemoryTrackerBackingStore* backing_store() noexcept { return backing_.get(); }
	[[nodiscard]] const MemoryTrackerBackingStore* backing_store() const noexcept { return backing_.get(); }
	[[nodiscard]] ResourceBroker* broker() noexcept { return broker_.get(); }
	[[nodiscard]] const ResourceBroker* broker() const noexcept { return broker_.get(); }
	// The timeline in use (owned VulkanTimelineSemaphore in the ANYPS5
	// forms, borrowed ITimeline in form 3), or nullptr if none was supplied.
	[[nodiscard]] ITimeline* timeline() noexcept { return timeline_; }
	[[nodiscard]] const ITimeline* timeline() const noexcept { return timeline_; }
	// Null exactly when timeline() is null.
	[[nodiscard]] BrokerTimelineSync* timeline_sync() noexcept { return sync_.get(); }
	[[nodiscard]] const BrokerTimelineSync* timeline_sync() const noexcept { return sync_.get(); }

private:
	friend struct ProductionBrokerStackAccess;
	// Declaration order IS destruction order (reverse): sync first, owned
	// queries last. Do not reorder without re-checking the header contract.
	std::unique_ptr<IGuestDirtyQuery>            owned_dirty_query_;
	std::unique_ptr<IGuestMirrorResidencyQuery>  owned_mirror_query_;
	std::unique_ptr<MemoryTrackerBackingStore>   backing_;
	std::unique_ptr<ResourceBroker>              broker_;
	std::unique_ptr<ITimeline>                   owned_timeline_;
	std::unique_ptr<BrokerTimelineSync>          sync_;
	ITimeline*                                   timeline_ = nullptr; // owned_ or borrowed
	// No RTTI in the kyty build (-fno-rtti): the Vulkan form records its
	// semaphore validity here at construction instead of dynamic_cast.
	bool                                         timeline_usable_ = false;
};

// Form 3 (always available, non-owning queries + timeline; any may be null).
[[nodiscard]] std::unique_ptr<ProductionBrokerStack> CreateProductionBrokerStack(IGuestDirtyQuery* dirty_query,
                                                                                 IGuestMirrorResidencyQuery* mirror_query,
                                                                                 ITimeline* timeline);

#if defined(ANYPS5_KYTY)
// Form 1: real MemoryTracker + GuestMirror + Vulkan timeline semaphore.
// Null tracker/mirror degrade that fact source; null device leaves the
// timeline invalid (sync ops fail cleanly).
[[nodiscard]] std::unique_ptr<ProductionBrokerStack> CreateProductionBrokerStack(Libs::Graphics::MemoryTracker* tracker,
                                                                                 Libs::Graphics::GuestMirror* mirror,
                                                                                 vk::Device device);
// Form 2: RenderContext-ready form over BufferCache's public tracker API
// and guest mirror (buffers.GetGuestMirror() captured at construction; the
// mirror object is never replaced after BufferCache construction, and the
// stack member must be declared after m_buffer_cache so it dies first).
[[nodiscard]] std::unique_ptr<ProductionBrokerStack> CreateProductionBrokerStack(Libs::Graphics::BufferCache& buffers,
                                                                                 vk::Device device);
#endif // defined(ANYPS5_KYTY)

} // namespace Libs::Graphics::NativeBackend
