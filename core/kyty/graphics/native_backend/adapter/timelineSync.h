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
	[[nodiscard]] uint64_t CompletedValue() const;
	// Signals the timeline at the point's value (host-signal form).
	bool SignalPoint(const SyncPoint& point);
	[[nodiscard]] bool IsCompleted(const SyncPoint& point) const;
	// The receiver-side gate for handoffs: block until the point's value
	// completes on the timeline. Must be true before AcceptHandoff.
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

	[[nodiscard]] bool valid() const noexcept { return semaphore_ != nullptr; }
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
