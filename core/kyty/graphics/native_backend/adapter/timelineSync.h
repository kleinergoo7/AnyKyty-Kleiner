#pragma once

// Timeline mapping for the ResourceBroker facade
// (docs/dev/experimental/BROKER_INTEGRATION.md).
//
// The broker mints abstract SyncPoints from its own monotonic clock
// (ResourceBroker::SignalTimeline). This adapter maps those values onto a
// real timeline: ITimeline is the signal/wait/value surface, FakeTimeline
// is the GPU-free test double, and VulkanTimelineSemaphore (ANYPS5_KYTY
// builds only) wraps a VkTimelineSemaphore created on the renderer
// device, in the same style as MasterSemaphore/GuestMirror.
//
// Value identity: SyncPoint.timeline_value IS the timeline value. Broker
// points arrive from the broker's public API only; BrokerTimelineSync is
// the single place that pairs a broker with a timeline and rejects
// foreign points (broker_id mismatch) before touching the timeline.
// Values handed to the timeline must increase monotonically (every
// broker mint/issue increments its clock, so this holds by construction
// when points are signalled in mint order).
//
// Who signals, honestly: a timeline value may only be signalled once the
// submitting backend's work for the sender is queued/complete. The
// submit-time form is TimelineSemaphoreSubmitInfo on the sender's
// submission (see VulkanTimelineSemaphore::Handle); the host-signal form
// (ITimeline::Signal -> vkSignalSemaphore) is correct only after the
// sender's completion is already known on the host (device wait, CPU
// work, fake timeline in tests). BrokerTimelineSync::SignalPoint does
// not choose for the caller -- BROKER_INTEGRATION.md gives the exact
// handoff sequences for both forms. Note the broker itself never waits:
// AcceptHandoff checks point identity, not GPU completion, so the
// receiver must WaitFor the point before accepting. That external wait
// is the caller's obligation, pinned by the sequence docs and tests.
//
// Validity guard (defense-in-depth, NOT the gate): BrokerTimelineSync
// consults ITimeline::valid() before every timeline-touching operation
// and fails fast without calling into the impl when it is false (see the
// class comment below). This cannot replace the caller's own checks:
// the bool returns are discardable and this adapter cannot see or veto
// an AcceptHandoff. Any future production handoff caller must still
// check ProductionBrokerStack::timeline_valid() before arming a handoff
// and must observe a successful WaitFor before AcceptHandoff (the S5
// consumer spec); BrokerTimelineSync only ensures that an invalid
// timeline can never signal, wait, or read as completed through it.

#include "graphics/native_backend/resourceBroker/resourceTypes.h"

#include <atomic>
#include <cstdint>
#include <mutex>

#if defined(ANYPS5_KYTY)
#include "graphics/host_gpu/vulkanCommon.h"
#endif

namespace Libs::Graphics::NativeBackend {

class ResourceBroker;

struct ITimeline {
	virtual ~ITimeline() = default;
	// True when this timeline is usable, i.e. its underlying object/handle
	// was successfully created. The default is true because timelines with
	// no fallible creation step (FakeTimeline) are always usable; a subclass
	// whose creation can fail (e.g. a null semaphore handle) MUST override
	// this -- inheriting the default would mask that failure.
	[[nodiscard]] virtual bool valid() const noexcept { return true; }
	// Highest completed/signalled value (0 = nothing signalled yet).
	[[nodiscard]] virtual uint64_t CompletedValue() const = 0;
	// Records `value` as completed. False for value 0 or a failed signal;
	// signalling a value at/below the completed value is a no-op success.
	virtual bool Signal(uint64_t value) = 0;
	// Waits until CompletedValue() >= value or the timeout elapses
	// (timeout_ns == 0 polls once). True iff the value was reached.
	virtual bool Wait(uint64_t value, uint64_t timeout_ns) const = 0;
};

// GPU-free timeline for tests and host-side bookkeeping: Signal() marks
// the value completed immediately (the test decides when "GPU work" is
// done by calling Signal/AdvanceTo). Wait polls with short sleeps.
class FakeTimeline final : public ITimeline {
public:
	FakeTimeline() = default;
	FakeTimeline(const FakeTimeline&) = delete;
	FakeTimeline& operator=(const FakeTimeline&) = delete;

	[[nodiscard]] uint64_t CompletedValue() const override { return completed_.load(std::memory_order_acquire); }
	bool Signal(uint64_t value) override {
		if (value == 0) return false;
		AdvanceTo(value);
		return true;
	}
	// Test/driver knob: mark every value up to `value` complete.
	void AdvanceTo(uint64_t value) {
		uint64_t current = completed_.load(std::memory_order_acquire);
		while (current < value &&
		       !completed_.compare_exchange_weak(current, value, std::memory_order_acq_rel,
		                                         std::memory_order_acquire)) {
		}
	}
	bool Wait(uint64_t value, uint64_t timeout_ns) const override;

private:
	std::atomic<uint64_t> completed_ {0};
};

// Pairs one ResourceBroker with one ITimeline. broker_id is captured at
// construction; points minted by any other broker are rejected here
// before the timeline is touched (the broker repeats this check itself).
//
// Validity: every timeline-touching operation (SignalPoint, WaitFor,
// IsCompleted, CompletedValue) first checks timeline_.valid(). On an
// invalid timeline it returns that API's existing failure encoding
// immediately -- false for the bool operations, 0 ("nothing signalled
// yet") for CompletedValue -- WITHOUT calling the impl's Signal/Wait/
// CompletedValue, so WaitFor cannot spin/block on polling inside a
// broken impl and IsCompleted cannot read as complete from a stale
// counter. This is defense-in-depth only, not the handoff gate (see
// the file header): callers must still check timeline_valid() before
// arming handoffs and WaitFor successfully before AcceptHandoff.
// MintPoint()/SignalTimeline() do not touch the timeline (broker clock
// only) and are unaffected; a point minted against an invalid timeline
// simply can never complete through this adapter. Valid timelines
// (including FakeTimeline, whose valid() is the ITimeline default true)
// are behaviour-identical to before this guard.
class BrokerTimelineSync final {
public:
	BrokerTimelineSync(ResourceBroker& broker, ITimeline& timeline) noexcept:
		broker_(broker), timeline_(timeline) {}
	BrokerTimelineSync(const BrokerTimelineSync&) = delete;
	BrokerTimelineSync& operator=(const BrokerTimelineSync&) = delete;

	[[nodiscard]] uint64_t broker_id() const noexcept;
	// Mints the next broker point. Does NOT signal the timeline: the
	// caller decides when the sender's work is queued/done (see header).
	[[nodiscard]] SyncPoint MintPoint() const;
	// Alias of MintPoint() named after the broker operation it wraps;
	// foreign points are still rejected by SignalPoint/WaitFor below.
	[[nodiscard]] SyncPoint SignalTimeline() const { return MintPoint(); }
	// 0 without touching the impl when the timeline is invalid.
	[[nodiscard]] uint64_t CompletedValue() const;
	// Signals the timeline at the point's value (host-signal form).
	// False without touching the impl when the timeline is invalid.
	bool SignalPoint(const SyncPoint& point);
	// False without querying the impl when the timeline is invalid.
	[[nodiscard]] bool IsCompleted(const SyncPoint& point) const;
	// The receiver-side gate for handoffs: block until the point's value
	// completes on the timeline. Must be true before AcceptHandoff.
	// False immediately (no wait/poll) when the timeline is invalid.
	bool WaitFor(const SyncPoint& point, uint64_t timeout_ns) const;

private:
	ResourceBroker& broker_;
	ITimeline& timeline_;
};

#if defined(ANYPS5_KYTY)
// VkTimelineSemaphore-backed timeline on the renderer device. Creates
// its semaphore at construction (initial value 0) and destroys it at
// destruction; creation failure leaves valid()==false and every
// operation fails cleanly (no EXIT -- the broker adapter must not kill
// the submit path). Signal() is the host signal (vkSignalSemaphore);
// submit-time signalling uses Handle() with
// VkTimelineSemaphoreSubmitInfo, as documented in the header comment.
// Host signals are serialized internally and tracked in a high-water
// mark (LastSignalledValue); a value already signalled host-side or
// submit-side (NoteSubmittedValue) or already completed is a no-op
// success, never a duplicate vkSignalSemaphore. Values must still be
// signalled in broker mint order: the adapter cannot reorder a
// submit-time signal the caller has already queued.
class VulkanTimelineSemaphore final : public ITimeline {
public:
	explicit VulkanTimelineSemaphore(vk::Device device);
	~VulkanTimelineSemaphore() override;
	VulkanTimelineSemaphore(const VulkanTimelineSemaphore&) = delete;
	VulkanTimelineSemaphore& operator=(const VulkanTimelineSemaphore&) = delete;

	[[nodiscard]] bool valid() const noexcept override { return semaphore_ != nullptr; }
	[[nodiscard]] vk::Semaphore Handle() const noexcept { return semaphore_; }
	[[nodiscard]] vk::Device Device() const noexcept { return device_; }

	[[nodiscard]] uint64_t CompletedValue() const override;
	bool Signal(uint64_t value) override;
	bool Wait(uint64_t value, uint64_t timeout_ns) const override;

	// Submit-time accounting: when the caller signals Handle() from a
	// submission via VkTimelineSemaphoreSubmitInfo at `value`, it must call
	// this so a later host Signal() of the same (or a lower) value is a
	// no-op instead of an illegal duplicate vkSignalSemaphore. Returns the
	// new last-signalled high-water mark. Thread-safe; values must still be
	// submitted in broker mint order by the caller.
	uint64_t NoteSubmittedValue(uint64_t value);
	[[nodiscard]] uint64_t LastSignalledValue() const noexcept {
		return last_signalled_.load(std::memory_order_acquire);
	}

private:
	vk::Device device_;
	vk::Semaphore semaphore_ = nullptr;
	mutable std::atomic<uint64_t> last_known_ {0};
	std::atomic<uint64_t> last_signalled_ {0};
	// Serializes host Signal()/NoteSubmittedValue() high-water updates; the
	// Vulkan timeline counter itself only ever moves forward.
	mutable std::mutex signal_mutex_;
};
#endif // defined(ANYPS5_KYTY)

} // namespace Libs::Graphics::NativeBackend
