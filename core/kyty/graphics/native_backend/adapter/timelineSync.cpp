#include "graphics/native_backend/adapter/timelineSync.h"

#include "graphics/native_backend/resourceBroker/resourceBroker.h"

#include <chrono>
#include <thread>

namespace Libs::Graphics::NativeBackend {

bool FakeTimeline::Wait(uint64_t value, uint64_t timeout_ns) const {
	if (CompletedValue() >= value) return true;
	if (timeout_ns == 0) return false;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout_ns);
	while (std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::microseconds(50));
		if (CompletedValue() >= value) return true;
	}
	return CompletedValue() >= value;
}

uint64_t BrokerTimelineSync::broker_id() const noexcept {
	return broker_.broker_id();
}

SyncPoint BrokerTimelineSync::MintPoint() const {
	return broker_.SignalTimeline();
}

uint64_t BrokerTimelineSync::CompletedValue() const {
	// Invalid timeline: 0 = nothing signalled yet, impl not consulted.
	if (!timeline_.valid()) return 0;
	return timeline_.CompletedValue();
}

bool BrokerTimelineSync::SignalPoint(const SyncPoint& point) {
	if (!timeline_.valid() || !point.valid() || point.broker_id != broker_.broker_id()) return false;
	return timeline_.Signal(point.timeline_value);
}

bool BrokerTimelineSync::IsCompleted(const SyncPoint& point) const {
	if (!timeline_.valid() || !point.valid() || point.broker_id != broker_.broker_id()) return false;
	return timeline_.CompletedValue() >= point.timeline_value;
}

bool BrokerTimelineSync::WaitFor(const SyncPoint& point, uint64_t timeout_ns) const {
	// Invalid timeline fails fast: no impl Wait, so no poll/block/spin.
	if (!timeline_.valid() || !point.valid() || point.broker_id != broker_.broker_id()) return false;
	return timeline_.Wait(point.timeline_value, timeout_ns);
}

#if defined(ANYPS5_KYTY)
VulkanTimelineSemaphore::VulkanTimelineSemaphore(vk::Device device): device_(device) {
	if (device_ == nullptr) return;
	vk::SemaphoreTypeCreateInfo type_info {};
	type_info.semaphoreType = vk::SemaphoreType::eTimeline;
	type_info.initialValue = 0;
	vk::SemaphoreCreateInfo create_info {};
	create_info.pNext = &type_info;
	const vk::Result result = device_.createSemaphore(&create_info, nullptr, &semaphore_);
	if (result != vk::Result::eSuccess) semaphore_ = nullptr;
}

VulkanTimelineSemaphore::~VulkanTimelineSemaphore() {
	if (device_ != nullptr && semaphore_ != nullptr) device_.destroySemaphore(semaphore_, nullptr);
}

uint64_t VulkanTimelineSemaphore::CompletedValue() const {
	if (semaphore_ == nullptr) return last_known_.load(std::memory_order_acquire);
	uint64_t counter = 0;
	if (device_.getSemaphoreCounterValue(semaphore_, &counter) != vk::Result::eSuccess) {
		return last_known_.load(std::memory_order_acquire);
	}
	last_known_.store(counter, std::memory_order_release);
	return counter;
}

namespace {

void BumpHighWater(std::atomic<uint64_t>& high_water, uint64_t value) noexcept {
	uint64_t current = high_water.load(std::memory_order_acquire);
	while (current < value &&
	       !high_water.compare_exchange_weak(current, value, std::memory_order_acq_rel, std::memory_order_acquire)) {
	}
}

} // namespace

uint64_t VulkanTimelineSemaphore::NoteSubmittedValue(uint64_t value) {
	std::lock_guard lock(signal_mutex_);
	BumpHighWater(last_signalled_, value);
	return last_signalled_.load(std::memory_order_acquire);
}

bool VulkanTimelineSemaphore::Signal(uint64_t value) {
	if (semaphore_ == nullptr || value == 0) return false;
	const std::lock_guard lock(signal_mutex_);
	// No-op success when the value is already signalled (host or submit-time)
	// or already completed: vkSignalSemaphore requires a strictly greater
	// value than the current counter, so a duplicate/lower signal must never
	// reach the driver. CompletedValue() may lag a queued submit signal,
	// which is why last_signalled_ is consulted as well.
	if (value <= last_signalled_.load(std::memory_order_acquire) || value <= CompletedValue()) {
		return true;
	}
	vk::SemaphoreSignalInfo info {};
	info.semaphore = semaphore_;
	info.value = value;
	if (device_.signalSemaphore(&info) != vk::Result::eSuccess) return false;
	BumpHighWater(last_signalled_, value);
	return true;
}

bool VulkanTimelineSemaphore::Wait(uint64_t value, uint64_t timeout_ns) const {
	if (semaphore_ == nullptr) return false;
	if (value == 0) return true; // counter starts at 0: trivially complete (matches FakeTimeline)
	if (CompletedValue() >= value) return true;
	if (timeout_ns == 0) return false;
	vk::SemaphoreWaitInfo wait_info {};
	wait_info.semaphoreCount = 1;
	wait_info.pSemaphores = &semaphore_;
	wait_info.pValues = &value;
	return device_.waitSemaphores(&wait_info, timeout_ns) == vk::Result::eSuccess;
}
#endif // defined(ANYPS5_KYTY)

} // namespace Libs::Graphics::NativeBackend
