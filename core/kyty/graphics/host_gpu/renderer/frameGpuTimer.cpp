#include "graphics/host_gpu/renderer/frameGpuTimer.h"

#include "graphics/host_gpu/graphicContext.h"

#include <cstdio>
#include <vector>

namespace Libs::Graphics {

std::unique_ptr<FrameGpuTimer> FrameGpuTimer::Create(GraphicContext& graphics) {
	if (!graphics.occlusion_queries_enabled) {
		std::fprintf(stderr, "[kyty-frame-profile] GPU time off: the device has no host query reset\n");
		return nullptr;
	}
	uint32_t count = 0;
	graphics.physical_device.getQueueFamilyProperties(&count, nullptr);
	std::vector<vk::QueueFamilyProperties> families(count);
	graphics.physical_device.getQueueFamilyProperties(&count, families.data());
	const uint32_t bits = graphics.queue_family < count ? families[graphics.queue_family].timestampValidBits : 0;
	if (bits == 0) {
		std::fprintf(stderr, "[kyty-frame-profile] GPU time off: the graphics queue has no timestamps\n");
		return nullptr;
	}
	vk::QueryPoolCreateInfo info {.queryType = vk::QueryType::eTimestamp, .queryCount = Slots * Pairs * 2};
	vk::QueryPool           pool = nullptr;
	if (graphics.device.createQueryPool(&info, nullptr, &pool) != vk::Result::eSuccess) {
		std::fprintf(stderr, "[kyty-frame-profile] GPU time off: cannot create the query pool\n");
		return nullptr;
	}
	graphics.device.resetQueryPool(pool, 0, Slots * Pairs * 2);
	const uint64_t mask      = bits >= 64 ? UINT64_MAX : (uint64_t {1} << bits) - 1;
	const double   period_ms = static_cast<double>(graphics.physical_device_properties.limits.timestampPeriod) / 1e6;
	return std::unique_ptr<FrameGpuTimer>(new FrameGpuTimer(graphics.device, pool, mask, period_ms));
}

FrameGpuTimer::FrameGpuTimer(vk::Device device, vk::QueryPool pool, uint64_t mask, double period_ms)
    : m_device(device), m_pool(pool), m_mask(mask), m_period_ms(period_ms) {}

FrameGpuTimer::~FrameGpuTimer() {
	m_device.destroyQueryPool(m_pool, nullptr);
}

void FrameGpuTimer::OnBegin(const CommandRecorder& command) {
	if (m_armed && m_active < 0) {
		m_armed = false;
		for (uint32_t slot = 0; slot < Slots; ++slot) {
			if (m_slots[slot].state.load(std::memory_order_acquire) != Free) continue;
			m_device.resetQueryPool(m_pool, slot * Pairs * 2, Pairs * 2);
			m_slots[slot].pairs.store(0, std::memory_order_relaxed);
			m_slots[slot].state.store(Recording, std::memory_order_release);
			m_active = static_cast<int32_t>(slot);
			m_used   = 0;
			break;
		}
	}
	if (m_active < 0 || m_closing || m_used >= Pairs) return;
	const auto pool  = m_pool;
	const auto query = static_cast<uint32_t>(m_active) * Pairs * 2 + m_used * 2;
	command.Custom([pool, query](vk::CommandBuffer buffer) {
		buffer.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, pool, query);
	});
	m_open = true;
}

void FrameGpuTimer::OnSubmit(const CommandRecorder& command) {
	if (m_open) {
		const auto pool  = m_pool;
		const auto query = static_cast<uint32_t>(m_active) * Pairs * 2 + m_used * 2 + 1;
		command.Custom([pool, query](vk::CommandBuffer buffer) {
			buffer.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, pool, query);
		});
		m_used++;
		m_open = false;
	}
	if (m_closing) Close();
}

void FrameGpuTimer::Close() {
	auto& slot = m_slots[static_cast<uint32_t>(m_active)];
	slot.pairs.store(m_used, std::memory_order_relaxed);
	slot.state.store(Closed, std::memory_order_release);
	m_active  = -1;
	m_closing = false;
}

int32_t FrameGpuTimer::OnFlip(uint64_t ending_frame, uint32_t every) {
	int32_t slot = -1;
	if (m_active >= 0 && !m_closing) {
		slot      = m_active;
		m_closing = true;
		if (!m_open) Close();
	}
	m_armed = every != 0 && (ending_frame + 1) % every == 0;
	return slot;
}

FrameGpuTimer::Result FrameGpuTimer::Read(int32_t index, double& milliseconds) {
	if (index < 0 || static_cast<uint32_t>(index) >= Slots) return Result::Lost;
	auto&      slot  = m_slots[static_cast<uint32_t>(index)];
	const auto state = slot.state.load(std::memory_order_acquire);
	if (state == Recording) return Result::Pending;
	if (state != Closed) return Result::Lost;
	const auto pairs = slot.pairs.load(std::memory_order_relaxed);
	if (pairs == 0) {
		slot.state.store(Free, std::memory_order_release);
		return Result::Lost;
	}
	std::array<uint64_t, Pairs * 2> ticks {};
	const auto result = m_device.getQueryPoolResults(m_pool, static_cast<uint32_t>(index) * Pairs * 2, pairs * 2,
	                                                 sizeof(uint64_t) * pairs * 2, ticks.data(), sizeof(uint64_t),
	                                                 vk::QueryResultFlagBits::e64);
	if (result == vk::Result::eNotReady) return Result::Pending;
	slot.state.store(Free, std::memory_order_release);
	if (result != vk::Result::eSuccess) return Result::Lost;
	uint64_t total = 0;
	for (uint32_t pair = 0; pair < pairs; ++pair) total += (ticks[pair * 2 + 1] - ticks[pair * 2]) & m_mask;
	milliseconds = static_cast<double>(total) * m_period_ms;
	return Result::Ready;
}

}
