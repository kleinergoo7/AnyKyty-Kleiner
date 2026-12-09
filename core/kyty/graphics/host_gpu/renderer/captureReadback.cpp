#include "graphics/host_gpu/renderer/captureReadback.h"

#include "common/alignment.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/render.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Libs::Graphics {

namespace {

void RecordHostReadBarrier(CommandRecorder command, vk::Buffer buffer, uint64_t offset,
                           uint64_t size) {
	if (buffer == nullptr || size == 0) {
		return;
	}
	const vk::BufferMemoryBarrier2 barrier {
	    .srcStageMask        = vk::PipelineStageFlagBits2::eAllCommands,
	    .srcAccessMask       = vk::AccessFlagBits2::eMemoryWrite,
	    .dstStageMask        = vk::PipelineStageFlagBits2::eHost,
	    .dstAccessMask       = vk::AccessFlagBits2::eHostRead,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .buffer              = buffer,
	    .offset              = offset,
	    .size                = size,
	};
	const vk::DependencyInfo dependency {
	    .bufferMemoryBarrierCount = 1,
	    .pBufferMemoryBarriers    = &barrier,
	};
	command.pipelineBarrier2(dependency);
}

bool CaptureTrace() {
	static const bool enabled = [] {
		const auto* value = std::getenv("KYTY_CAPTURE_READBACK_TRACE");
		return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

const char* StatusText(CaptureReadback::Status status) {
	switch (status) {
		case CaptureReadback::Status::Pending: return "pending";
		case CaptureReadback::Status::Ready: return "ready";
		case CaptureReadback::Status::Partial: return "partial";
		case CaptureReadback::Status::Missing: return "missing";
		case CaptureReadback::Status::Unsupported: return "unsupported";
		case CaptureReadback::Status::TooLarge: return "too-large";
		case CaptureReadback::Status::Busy: return "busy";
		case CaptureReadback::Status::Failed: return "failed";
	}
	return "unknown";
}

}

CaptureReadback::CaptureReadback(GraphicContext& graphics, CommandScheduler& scheduler,
                                 BufferCache& buffers, TextureCache& textures)
    : m_graphics(graphics), m_scheduler(scheduler), m_buffers(buffers), m_textures(textures) {
	vk::SemaphoreTypeCreateInfo type {};
	type.semaphoreType = vk::SemaphoreType::eTimeline;
	type.initialValue  = 0;
	const vk::SemaphoreCreateInfo create {.pNext = &type};
	const auto created = m_graphics.device.createSemaphore(create, nullptr);
	EXIT_IF(created.result != vk::Result::eSuccess);
	m_semaphore = created.value;
	m_slots.resize(SlotCount);
	// Staging is allocated once, on the renderer's owning thread.  A frame-point
	// hook therefore never allocates Vulkan memory or queues a host destroy while
	// a submission is being assembled.
	for (uint32_t index = 0; index < m_slots.size(); ++index) {
		auto&      slot = m_slots[index];
		const auto bytes = index < SmallSlotCount ? SmallSlotBytes : LargeSlotBytes;
		slot.buffer = std::make_unique<Buffer>(
		    m_graphics, m_scheduler, MemoryUsage::Download, 0,
		    vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc |
		        vk::BufferUsageFlagBits::eStorageBuffer,
		    bytes, MemoryTelemetry::Kind::Download);
		m_staging_bytes += bytes;
	}
	m_scheduler.SetFramePointHook(
	    [](void* data, CommandBuffer& command, SubmitInfo& submit) {
		    static_cast<CaptureReadback*>(data)->RecordFramePoint(command, submit);
	    },
	    this);
}

CaptureReadback::~CaptureReadback() {
	m_scheduler.SetFramePointHook(nullptr, nullptr);
	{
		std::lock_guard lock(m_mutex);
		for (auto& ticket: m_queue) {
			ticket->status = Status::Failed;
			ticket->detail = "capture service shut down before the request was recorded";
		}
		for (auto& slot: m_slots) {
			if (slot.active && slot.active->status == Status::Pending) {
				slot.active->status = Status::Failed;
				slot.active->detail = "capture service shut down with the request in flight";
			}
			slot.active.reset();
		}
		m_queue.clear();
		m_slots.clear();
		m_staging_bytes = 0;
	}
	if (m_semaphore != nullptr && m_graphics.device != nullptr) {
		m_graphics.device.destroySemaphore(m_semaphore, nullptr);
	}
	m_semaphore = nullptr;
}

CaptureReadback::Ticket CaptureReadback::Request(uint64_t address, uint64_t size) {
	auto ticket      = std::make_shared<Result>();
	ticket->address  = address;
	ticket->size     = size;

	if (size == 0) {
		ticket->status = Status::Missing;
		ticket->detail = "zero-sized capture request";
		return ticket;
	}
	if (address > UINT64_MAX - size) {
		ticket->status = Status::Missing;
		ticket->detail = "capture range overflows the guest address space";
		return ticket;
	}
	if (size > MaxRequestBytes) {
		ticket->status = Status::TooLarge;
		ticket->detail = fmt::format("request 0x{:x} exceeds the {} MiB capture slot limit", size,
		                             MaxRequestBytes >> 20u);
		return ticket;
	}
	std::lock_guard lock(m_mutex);
	if (m_queue.size() >= MaxQueuedRequests) {
		ticket->status = Status::Busy;
		ticket->detail = "capture request queue is full";
		return ticket;
	}
	m_queue.push_back(ticket);
	if (CaptureTrace()) {
		std::fprintf(stderr, "[capture-readback] request %016llx+%llx queued\n",
		             static_cast<unsigned long long>(address),
		             static_cast<unsigned long long>(size));
	}
	return ticket;
}

std::vector<CaptureReadback::Ticket>
CaptureReadback::RequestRanges(std::span<const GuestRange> ranges) {
	std::vector<Ticket> tickets;
	tickets.reserve(ranges.size());
	for (const auto& range: ranges) {
		tickets.push_back(Request(range.address, range.size));
	}
	return tickets;
}

bool CaptureReadback::PollSignal(uint64_t signal) {
	if (m_semaphore == nullptr) {
		return false;
	}
	uint64_t       value  = 0;
	const vk::Result result = m_graphics.device.getSemaphoreCounterValue(m_semaphore, &value);
	return result == vk::Result::eSuccess && value >= signal;
}

bool CaptureReadback::Poll(const Ticket& ticket) {
	if (!ticket) {
		return true;
	}
	std::lock_guard lock(m_mutex);
	if (ticket->status != Status::Pending) {
		return true;
	}
	if (ticket->slot == InvalidSlot || ticket->signal == 0 || !PollSignal(ticket->signal)) {
		return false;
	}
	auto& slot = m_slots[ticket->slot];
	if (slot.buffer == nullptr) {
		ticket->status = Status::Failed;
		ticket->detail = "capture staging slot disappeared";
		ticket->slot   = InvalidSlot;
		ticket->signal = 0;
		ReleaseSlotLocked(slot);
		return true;
	}
	if (ticket->slot_offset > slot.buffer->Size() ||
	    ticket->captured_size > slot.buffer->Size() - ticket->slot_offset) {
		ticket->status = Status::Failed;
		ticket->detail = "capture result lies outside its staging buffer";
		ticket->slot   = InvalidSlot;
		ticket->signal = 0;
		ReleaseSlotLocked(slot);
		return true;
	}
	if (ticket->captured_size == 0) {
		ticket->status = Status::Missing;
		ticket->detail = "the resolved resource has no bytes over the watched range";
		ticket->slot   = InvalidSlot;
		ticket->signal = 0;
		ReleaseSlotLocked(slot);
		return true;
	}
	const auto mapped = slot.buffer->Mapped();
	if (mapped.size() < ticket->slot_offset + ticket->captured_size) {
		ticket->status = Status::Failed;
		ticket->detail = "capture staging buffer is not host visible";
		ticket->slot   = InvalidSlot;
		ticket->signal = 0;
		ReleaseSlotLocked(slot);
		return true;
	}
	slot.buffer->Invalidate(ticket->slot_offset, ticket->captured_size);
	ticket->bytes.resize(ticket->captured_size);
	std::memcpy(ticket->bytes.data(), mapped.data() + ticket->slot_offset,
	            static_cast<size_t>(ticket->captured_size));
	if (ticket->captured_size == ticket->size) {
		ticket->status = Status::Ready;
	} else {
		ticket->status = Status::Partial;
		ticket->detail = fmt::format(
		    "captured 0x{:x} of 0x{:x} requested bytes; the remainder is outside the "
		    "resolved resource and is reported missing, not zero-filled",
		    ticket->captured_size, ticket->size);
	}
	ticket->slot   = InvalidSlot;
	ticket->signal = 0;
	ReleaseSlotLocked(slot);
	if (CaptureTrace()) {
		std::fprintf(stderr, "[capture-readback] result %016llx %s bytes=%zu\n",
		             static_cast<unsigned long long>(ticket->address),
		             StatusText(ticket->status), ticket->bytes.size());
	}
	return true;
}

void CaptureReadback::ReleaseSlotLocked(Slot& slot) {
	slot.active.reset();
	slot.signal        = 0;
	slot.captured_size = 0;
	slot.slot_offset   = 0;
	slot.reserved      = false;
}

void CaptureReadback::ReapLocked() {
	for (auto& slot: m_slots) {
		if (!slot.active || !slot.active->abandoned || slot.reserved) {
			continue;
		}
		if (slot.signal == 0 || PollSignal(slot.signal)) {
			if (slot.active->status == Status::Pending) {
				slot.active->status = Status::Failed;
				slot.active->detail = "capture request was abandoned before its result was read";
			}
			slot.active->slot   = InvalidSlot;
			slot.active->signal = 0;
			ReleaseSlotLocked(slot);
		}
	}
}

void CaptureReadback::Cancel(const Ticket& ticket) {
	if (!ticket) {
		return;
	}
	std::lock_guard lock(m_mutex);
	if (ticket->status != Status::Pending) {
		return;
	}
	ticket->abandoned = true;
	if (ticket->slot == InvalidSlot) {
		const auto at = std::ranges::find(m_queue, ticket);
		if (at != m_queue.end()) {
			m_queue.erase(at);
			ticket->status = Status::Failed;
			ticket->detail = "capture request was cancelled before it was recorded";
		}
		return;
	}
	ReapLocked();
}

bool CaptureReadback::RecordImage(Result& result, uint64_t address, uint64_t size) {
	const auto image_id = m_textures.FindImageFromRange(address, size, true);
	if (!image_id) {
		// An image registered at the address but not GPU-settled must not fall
		// back to host backing or mirror bytes: both can be stale.
		if (const auto registered = m_textures.FindImageFromRange(address, size, false); registered) {
			Complete(result, Status::Missing,
			         "image is registered at the range but is not GPU-settled");
			return false;
		}
		return false;
	}

	auto&      slot        = m_slots[result.slot];
	const auto capacity    = slot.buffer != nullptr ? slot.buffer->Size() : 0;
	uint64_t   image_addr  = 0;
	uint64_t   image_size  = 0;
	std::string reason;
	const auto capture = m_textures.CaptureImageToGuestBuffer(
	    image_id, *slot.buffer, 0, capacity, image_addr, image_size, reason);
	switch (capture) {
		case TextureCache::CaptureResult::Missing:
			Complete(result, Status::Missing, std::move(reason));
			return false;
		case TextureCache::CaptureResult::Unsupported:
			Complete(result, Status::Unsupported, std::move(reason));
			return false;
		case TextureCache::CaptureResult::TooLarge:
			Complete(result, Status::TooLarge, std::move(reason));
			return false;
		case TextureCache::CaptureResult::Ok: break;
	}
	if (image_addr > address || address - image_addr >= image_size) {
		Complete(result, Status::Missing, "watched range does not overlap the image footprint");
		return false;
	}
	result.slot_offset   = address - image_addr;
	result.captured_size = std::min(size, image_size - result.slot_offset);
	if (CaptureTrace()) {
		std::fprintf(stderr,
		             "[capture-readback] image %016llx image=%016llx+%llx captured=%llx\n",
		             static_cast<unsigned long long>(address),
		             static_cast<unsigned long long>(image_addr),
		             static_cast<unsigned long long>(image_size),
		             static_cast<unsigned long long>(result.captured_size));
	}
	if (result.captured_size == 0) {
		Complete(result, Status::Missing, "image footprint is empty over the watched range");
		return false;
	}
	return true;
}

bool CaptureReadback::RecordBuffer(Result& result, uint64_t address, uint64_t size) {
	const auto [buffer, offset] = m_buffers.CaptureBufferRange(address, size);
	if (buffer == nullptr) {
		Complete(result, Status::Missing,
		         "guest buffer range is not resident in the renderer mirror");
		return false;
	}
	auto& slot = m_slots[result.slot];
	if (slot.buffer == nullptr || size > slot.buffer->Size()) {
		Complete(result, Status::TooLarge, "guest buffer range exceeds the capture slot");
		return false;
	}
	if (!buffer->HoldsOffsets(offset, size)) {
		Complete(result, Status::Missing, "guest buffer range is outside its Vulkan buffer");
		return false;
	}

	m_scheduler.EndRendering();
	auto command = m_scheduler.Current().Handle();
	const vk::BufferMemoryBarrier2 before {
	    .srcStageMask        = vk::PipelineStageFlagBits2::eAllCommands,
	    .srcAccessMask       = vk::AccessFlagBits2::eMemoryRead |
	                           vk::AccessFlagBits2::eMemoryWrite |
	                           vk::AccessFlagBits2::eTransferWrite |
	                           vk::AccessFlagBits2::eShaderWrite |
	                           vk::AccessFlagBits2::eHostWrite,
	    .dstStageMask        = vk::PipelineStageFlagBits2::eTransfer,
	    .dstAccessMask       = vk::AccessFlagBits2::eTransferRead,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .buffer              = buffer->Handle(),
	    .offset              = offset,
	    .size                = size,
	};
	const vk::DependencyInfo dependency {
	    .bufferMemoryBarrierCount = 1,
	    .pBufferMemoryBarriers    = &before,
	};
	command.pipelineBarrier2(dependency);
	const vk::BufferCopy copy {offset, 0, size};
	command.copyBuffer(buffer->Handle(), slot.buffer->Handle(), 1, &copy);

	result.slot_offset   = 0;
	result.captured_size = size;
	if (CaptureTrace()) {
		std::fprintf(stderr, "[capture-readback] buffer %016llx+%llx\n",
		             static_cast<unsigned long long>(address),
		             static_cast<unsigned long long>(size));
	}
	return true;
}

void CaptureReadback::Complete(Result& result, Status status, std::string detail) {
	std::lock_guard lock(m_mutex);
	result.status = status;
	result.detail = std::move(detail);
	if (result.slot != InvalidSlot && result.slot < m_slots.size()) {
		auto& slot = m_slots[result.slot];
		if (slot.active && slot.active.get() == &result) {
			ReleaseSlotLocked(slot);
		}
		result.slot = InvalidSlot;
	}
}

void CaptureReadback::RecordFramePoint(CommandBuffer&, SubmitInfo& submit) {
	struct Work {
		Ticket ticket;
		size_t slot = InvalidSlot;
	};
	std::vector<Work> work;
	{
		std::lock_guard lock(m_mutex);
		ReapLocked();
		if (m_queue.empty()) {
			return;
		}
		auto at = m_queue.begin();
		while (at != m_queue.end() && work.size() < SlotCount) {
			auto& ticket = *at;
			// A recorder chunk can be smaller than the image it resolves to.
			// Choose the slot from the full image footprint so the image is
			// captured once and the chunk is sliced out by slot_offset.
			uint64_t required = ticket->size;
			if (const auto image_id =
			        m_textures.FindImageFromRange(ticket->address, ticket->size, false);
			    image_id) {
				uint64_t image_address = 0;
				uint64_t image_size    = 0;
				if (m_textures.CaptureImageFootprint(image_id, image_address, image_size)) {
					required = std::max(required, image_size);
				}
			}
			size_t best  = InvalidSlot;
			uint64_t best_bytes = UINT64_MAX;
			for (size_t index = 0; index < m_slots.size(); ++index) {
				auto& candidate = m_slots[index];
				if (candidate.reserved || candidate.signal != 0 || candidate.active != nullptr ||
				    candidate.buffer == nullptr || candidate.buffer->Size() < required) {
					continue;
				}
				if (candidate.buffer->Size() < best_bytes) {
					best       = index;
					best_bytes = candidate.buffer->Size();
				}
			}
			if (best == InvalidSlot) {
				break;
			}
			auto&      slot   = m_slots[best];
			slot.reserved         = true;
			slot.active           = ticket;
			slot.signal           = 0;
			slot.captured_size    = 0;
			slot.slot_offset      = 0;
			ticket->slot          = best;
			ticket->signal        = 0;
			ticket->captured_size = 0;
			ticket->slot_offset   = 0;
			ticket->abandoned     = false;
			work.push_back({ticket, best});
			at = m_queue.erase(at);
		}
	}
	if (work.empty()) {
		return;
	}

	std::vector<Work> recorded;
	for (const auto& item: work) {
		auto& result = *item.ticket;
		bool  ok     = false;
		if (result.status == Status::Pending) {
			// Image resolution may internally fall through to the buffer path
			// when no image is registered at the watched address.
			ok = RecordImage(result, result.address, result.size);
			if (!ok && result.status == Status::Pending) {
				ok = RecordBuffer(result, result.address, result.size);
			}
		}
		if (ok) {
			const auto& slot = m_slots[item.slot];
			m_scheduler.EndRendering();
			RecordHostReadBarrier(m_scheduler.Current().Handle(), slot.buffer->Handle(), 0,
			                      slot.buffer->Size());
			recorded.push_back(item);
		} else if (result.status == Status::Pending) {
			Complete(result, Status::Failed, "capture recording failed");
		}
	}
	if (recorded.empty()) {
		return;
	}

	uint64_t signal = 0;
	{
		std::lock_guard lock(m_mutex);
		signal = m_next_signal++;
		for (const auto& item: recorded) {
			auto& slot          = m_slots[item.slot];
			slot.signal         = signal;
			slot.captured_size  = item.ticket->captured_size;
			slot.slot_offset    = item.ticket->slot_offset;
			slot.reserved       = false;
			item.ticket->signal = signal;
		}
	}
	submit.AddSignal(m_semaphore, signal);
}

uint64_t CaptureReadback::PendingRequests() const {
	std::lock_guard lock(m_mutex);
	return m_queue.size();
}

uint64_t CaptureReadback::StagingBytes() const {
	std::lock_guard lock(m_mutex);
	return m_staging_bytes;
}

const char* CaptureReadback::StatusName(Status status) noexcept {
	return StatusText(status);
}

}
