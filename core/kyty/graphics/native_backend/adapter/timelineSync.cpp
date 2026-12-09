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

bool BrokerTimelineSync::SignalPoint(const SyncPoint& point) {
	if (!point.valid() || point.broker_id != broker_.broker_id()) return false;
	return timeline_.Signal(point.timeline_value);
}

bool BrokerTimelineSync::IsCompleted(const SyncPoint& point) const {
	if (!point.valid() || point.broker_id != broker_.broker_id()) return false;
	return timeline_.CompletedValue() >= point.timeline_value;
}

bool BrokerTimelineSync::WaitFor(const SyncPoint& point, uint64_t timeout_ns) const {
	if (!point.valid() || point.broker_id != broker_.broker_id()) return false;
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

bool VulkanTimelineSemaphore::Signal(uint64_t value) {
	if (semaphore_ == nullptr || value == 0) return false;
	if (value <= CompletedValue()) return true; // already reached; timeline signals must increase
	vk::SemaphoreSignalInfo info {};
	info.semaphore = semaphore_;
	info.value = value;
	return device_.signalSemaphore(&info) == vk::Result::eSuccess;
}

bool VulkanTimelineSemaphore::Wait(uint64_t value, uint64_t timeout_ns) const {
	if (semaphore_ == nullptr || value == 0) return false;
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
