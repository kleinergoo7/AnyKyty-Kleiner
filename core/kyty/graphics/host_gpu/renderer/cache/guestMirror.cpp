#include "graphics/host_gpu/renderer/gpuBreadcrumbs.h"

#include "graphics/host_gpu/renderer/cache/guestMirror.h"
#include "prx/libSceAgcDriver/Execution/include/FrameCaptureHook.hpp"

#include "common/alignment.h"
#include "common/assert.h"
#include "common/frameProfile.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/threadSafety.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/stallSnapshot.h"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <thread>

namespace Libs::Graphics {

namespace {

constexpr auto     BufferUsage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc |
                             vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eShaderDeviceAddress |
                             vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eUniformTexelBuffer |
                             vk::BufferUsageFlagBits::eStorageTexelBuffer | vk::BufferUsageFlagBits::eIndexBuffer |
                             vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eIndirectBuffer;
constexpr auto     BufferFlags = vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency;
constexpr uint64_t ProbeWaitNs = 5'000'000'000;
constexpr size_t ResidencyTraceMaxDecisions = 64;
constexpr size_t ResidencyTraceMaxCandidates = 65'536;
constexpr size_t ResidencyTraceMaxChunks = 4'096;
constexpr size_t ResidencyTraceMaxBytes = 16u << 20u;
constexpr size_t ResidencyTraceMaxBinderEvents = 2'048;
constexpr size_t ResidencyTraceMaxBinderRanges = 512;

// vkCmdUpdateBuffer must be refused into every mirror segment, not just the first one.
struct MirrorBuffers {
	std::array<std::atomic<VkBuffer>, GuestMirror::MaxSegments> handles;

	MirrorBuffers() noexcept {
		for (auto& handle: handles) handle.store(VK_NULL_HANDLE, std::memory_order_relaxed);
	}
	void Set(uint32_t segment, vk::Buffer buffer) noexcept {
		assert(segment < GuestMirror::MaxSegments);
		handles[segment].store(static_cast<VkBuffer>(buffer), std::memory_order_relaxed);
	}
	void Clear(uint32_t segment, vk::Buffer buffer) noexcept {
		assert(segment < GuestMirror::MaxSegments);
		auto expected = static_cast<VkBuffer>(buffer);
		if (expected != VK_NULL_HANDLE) handles[segment].compare_exchange_strong(expected, VK_NULL_HANDLE);
	}
	[[nodiscard]] bool Contains(VkBuffer buffer) const noexcept {
		if (buffer == VK_NULL_HANDLE) return false;
		for (const auto& handle: handles) {
			if (handle.load(std::memory_order_relaxed) == buffer) return true;
		}
		return false;
	}
};

MirrorBuffers                     g_mirror_buffers;
Common::AnnotatedMutex            g_mirror_mutex;
std::atomic<PFN_vkCmdUpdateBuffer> g_update_buffer {nullptr};

bool WaitForDedicatedSparseBindsOnHost(const GraphicContext& graphics) {
#if defined(_WIN32) && defined(ANYPS5_KYTY)
	static const bool requested = [] {
		const char* value = std::getenv("KYTY_SYNC_SPARSE_BINDS");
		return value != nullptr && std::strcmp(value, "1") == 0;
	}();
	return requested && graphics.GetPhysicalDeviceProperties().vendorID == 0x10de;
#else
	(void)graphics;
	return false;
#endif
}

bool IsMirrorBuffer(VkBuffer buffer) {
	return g_mirror_buffers.Contains(buffer);
}

void VKAPI_CALL UpdateOutsideMirror(VkCommandBuffer command, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size,
                                    const void* data) {
	if (IsMirrorBuffer(buffer)) {
		EXIT("[kyty-mirror] vkCmdUpdateBuffer into the mirror at 0x%" PRIx64 " (%" PRIu64
		     " bytes): write through a stream buffer and vkCmdCopyBuffer\n",
		     static_cast<uint64_t>(offset), static_cast<uint64_t>(size));
	}
	const auto update = g_update_buffer.load(std::memory_order_acquire);
	EXIT_IF(update == nullptr);
	update(command, buffer, offset, size, data);
}

uint64_t Now() {
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

void ResidencyTraceLimit(uint64_t mirror, const char* reason) noexcept {
	std::fprintf(stderr, "[kyty-residency] {\"type\":\"limit\",\"version\":1,\"mirror\":%" PRIu64
	                     ",\"reason\":\"%s\"}\n", mirror, reason);
}

struct ResidencyTraceLine {
	std::span<char> data;
	size_t          size    = 0;
	bool            clipped = false;

	template <typename... Args>
	void Append(fmt::format_string<Args...> pattern, Args&&... args) {
		if (clipped || size == data.size()) {
			clipped = true;
			return;
		}
		const auto remaining = data.size() - size;
		const auto count = fmt::format_to_n(data.data() + size, remaining, pattern, std::forward<Args>(args)...).size;
		if (count > remaining) {
			clipped = true;
		} else {
			size += count;
		}
	}
};

class ResidencyBinderRanges {
	struct Range {
		uint64_t first;
		uint64_t count;
	};

public:
	explicit ResidencyBinderRanges(bool enabled):
	    m_ranges(enabled ? new (std::nothrow) Range[ResidencyTraceMaxBinderRanges] : nullptr) {}

	void Add(uint64_t first, uint64_t count) {
		if (!m_ranges || m_clipped) return;
		if (m_size != 0) {
			auto& last = m_ranges[m_size - 1];
			if (last.first + last.count == first) {
				last.count += count;
				return;
			}
		}
		if (m_size == ResidencyTraceMaxBinderRanges) {
			m_clipped = true;
			return;
		}
		m_ranges[m_size++] = {first, count};
	}

	void Append(ResidencyTraceLine& line) const {
		if (!m_ranges || m_clipped) return;
		line.Append(",\"runs\":[");
		for (size_t index = 0; index < m_size; index++) {
			const auto& [first, count] = m_ranges[index];
			line.Append("{}[{},{}]", index == 0 ? "" : ",", first, count);
		}
		line.Append("]");
	}

private:
	std::unique_ptr<Range[]> m_ranges;
	size_t m_size = 0;
	bool m_clipped = false;
};

template <typename... Args>
void WriteResidencyBinderEvent(const ResidencyBinderRanges& ranges, const char* type, uint64_t mirror,
                               uint64_t time, uint64_t blocks, fmt::format_string<Args...> fields, Args&&... args) {
	std::array<char, 256 + ResidencyTraceMaxBinderRanges * 44> buffer;
	ResidencyTraceLine line {buffer};
	line.Append("[kyty-residency] {{\"type\":\"{}\",\"version\":1,\"mirror\":{},\"t_ns\":{},\"block_count\":{}",
	            type, mirror, time, blocks);
	line.Append(fields, std::forward<Args>(args)...);
	ranges.Append(line);
	line.Append("}}\n");
	if (!line.clipped) std::fwrite(buffer.data(), 1, line.size, stderr);
}

std::string Gib(uint64_t bytes) {
	return bytes % GuestMirror::GiB == 0 ? fmt::format("{} GiB", bytes / GuestMirror::GiB)
	                                     : fmt::format("{:.2f} GiB", static_cast<double>(bytes) / GuestMirror::GiB);
}

uint32_t PickMemoryType(const vk::PhysicalDeviceMemoryProperties& memory, uint32_t bits) {
	for (uint32_t pass = 0; pass < 2; pass++) {
		for (uint32_t type = 0; type < memory.memoryTypeCount; type++) {
			if ((bits & (1u << type)) == 0) continue;
			if (pass == 1 || (memory.memoryTypes[type].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
				return type;
			}
		}
	}
	return UINT32_MAX;
}

enum class Outcome { Bound, Lost, Failed, Stuck };

uint64_t PhysicalMaxBufferSize(const GraphicContext& graphics) {
	vk::PhysicalDeviceVulkan13Properties properties13 {};
	vk::PhysicalDeviceProperties2        properties {.pNext = &properties13};
	graphics.physical_device.getProperties2(&properties);
	return properties13.maxBufferSize;
}

// Probes a whole segmented layout: `count` sparse buffers of at most `bank_size` bytes cover
// `logical` bytes. All segments share the probe memory and one bind/unbind pair, so a refusal
// on a later bank rejects the whole spec (upstream sparse-layout retry).
Outcome ProbeOnce(const GraphicContext& graphics, uint64_t logical, uint64_t bank_size, uint32_t count,
                  uint64_t headroom, uint64_t buffer_limit, std::string& detail) {
	assert(count != 0 && count <= GuestMirror::MaxSegments);
	assert(bank_size != 0 && logical != 0);
	const float priority = 1.0f;
	const vk::DeviceQueueCreateInfo queue_info {
	    .queueFamilyIndex = graphics.sparse_family, .queueCount = 1, .pQueuePriorities = &priority};
	vk::PhysicalDeviceVulkan12Features features12 {.bufferDeviceAddress = VK_TRUE};
	vk::PhysicalDeviceFeatures         features {};
	features.sparseBinding         = VK_TRUE;
	features.sparseResidencyBuffer = VK_TRUE;
	const vk::DeviceCreateInfo device_info {.pNext                = &features12,
	                                        .queueCreateInfoCount = 1,
	                                        .pQueueCreateInfos    = &queue_info,
	                                        .pEnabledFeatures     = &features};
	vk::Device device;
	if (const auto made = graphics.physical_device.createDevice(&device_info, nullptr, &device);
	    made != vk::Result::eSuccess) {
		detail = fmt::format("probe device refused ({})", vk::to_string(made));
		return Outcome::Failed;
	}
	auto dispatch = std::make_unique<vk::detail::DispatchLoaderDynamic>(
	    static_cast<VkInstance>(graphics.instance), VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
	    static_cast<VkDevice>(device));
	const auto&  d       = *dispatch;
	vk::Queue    queue   = device.getQueue(graphics.sparse_family, 0, d);
	std::vector<vk::Buffer> buffers(count, nullptr);
	std::vector<vk::SparseMemoryBind> binds;
	std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
	vk::Buffer      room   = nullptr;
	vk::DeviceMemory memory = nullptr;
	vk::Fence       fence  = nullptr;
	Outcome         outcome = Outcome::Failed;
	MemoryTelemetry::Allocation charge;
	const auto cleanup = [&](bool device_usable) {
		if (!device_usable) return;
		if (fence) device.destroyFence(fence, nullptr, d);
		if (room) device.destroyBuffer(room, nullptr, d);
		for (auto& buffer: buffers) {
			if (buffer) device.destroyBuffer(buffer, nullptr, d);
		}
		if (memory) {
			device.freeMemory(memory, nullptr, d);
			charge.Release();
		}
		device.destroy(nullptr, d);
	};
	uint32_t types         = UINT32_MAX;
	uint64_t block_size    = 0;
	uint64_t first_address = 0;
	uint64_t last_address  = 0;
	uint64_t last_size     = 0;
	for (uint32_t segment = 0; segment < count; ++segment) {
		const auto offset = uint64_t {segment} * bank_size;
		if (offset >= logical) break;
		const auto size = std::min(bank_size, logical - offset);
		const vk::BufferCreateInfo info {.flags = BufferFlags, .size = size, .usage = BufferUsage};
		vk::Buffer buffer;
		if (const auto made = device.createBuffer(&info, nullptr, &buffer, d); made != vk::Result::eSuccess) {
			detail = fmt::format("buffer {} of {} ({}) refused ({})", segment, count, Gib(size), vk::to_string(made));
			cleanup(true);
			return Outcome::Failed;
		}
		buffers[segment] = buffer;
		vk::MemoryRequirements requirements {};
		device.getBufferMemoryRequirements(buffer, &requirements, d);
		const vk::BufferDeviceAddressInfo address_info {.buffer = buffer};
		const auto address = device.getBufferAddress(&address_info, d);
		if (!std::has_single_bit(requirements.alignment) || requirements.alignment > GuestMirror::WindowSize ||
		    size % requirements.alignment != 0 || address == 0) {
			detail = fmt::format("buffer {} has unsupported page size {} or no device address", segment,
			                     requirements.alignment);
			cleanup(true);
			return Outcome::Failed;
		}
		if (segment == 0) first_address = address;
		last_address = address;
		last_size    = size;
		types &= requirements.memoryTypeBits;
		block_size = std::max(block_size, requirements.alignment);
		binds.push_back({.resourceOffset = size - requirements.alignment, .size = requirements.alignment});
		buffer_binds.push_back({.buffer = buffer, .bindCount = 1});
	}
	const auto where = binds.size() == 1
	                       ? fmt::format("at 0x{:x}, end 0x{:x}", first_address, first_address + logical)
	                       : fmt::format("{} storage buffers of {} at 0x{:x}..0x{:x}", binds.size(), Gib(bank_size),
	                                     first_address, last_address + last_size);
	const auto type = PickMemoryType(graphics.physical_device_memory_properties, types);
	if (type == UINT32_MAX || binds.empty() || binds.size() > UINT32_MAX || binds.size() > UINT64_MAX / block_size) {
		detail = fmt::format("{}: no common memory type or unsupported page count", where);
		cleanup(true);
		return Outcome::Failed;
	}
	const vk::MemoryAllocateFlagsInfo allocate_flags {.flags = vk::MemoryAllocateFlagBits::eDeviceAddress};
	const vk::MemoryAllocateInfo      allocate {
	         .pNext = &allocate_flags, .allocationSize = block_size * binds.size(), .memoryTypeIndex = type};
	const vk::FenceCreateInfo fence_info {};
	if (device.allocateMemory(&allocate, nullptr, &memory, d) == vk::Result::eSuccess) {
		charge.Add(MemoryTelemetry::Kind::Other, graphics.IsLocalMemoryType(type), allocate.allocationSize);
	}
	if (!charge.bytes || device.createFence(&fence_info, nullptr, &fence, d) != vk::Result::eSuccess) {
		detail = "no memory for the probe pages or fence";
		cleanup(true);
		return Outcome::Failed;
	}
	for (size_t i = 0; i < binds.size(); ++i) {
		binds[i].memory      = memory;
		binds[i].memoryOffset = i * block_size;
		buffer_binds[i].pBinds = &binds[i];
	}
	const vk::BindSparseInfo bind_info {.bufferBindCount = static_cast<uint32_t>(buffer_binds.size()),
	                                    .pBufferBinds    = buffer_binds.data()};
	auto result = queue.bindSparse(1, &bind_info, fence, d);
	if (result == vk::Result::eSuccess) {
		result = device.waitForFences(1, &fence, VK_TRUE, ProbeWaitNs, d);
	}
	if (result == vk::Result::eSuccess) {
		(void)device.resetFences(1, &fence, d);
		for (auto& bind: binds) {
			bind.memory      = nullptr;
			bind.memoryOffset = 0;
		}
		result = queue.bindSparse(1, &bind_info, fence, d);
		if (result == vk::Result::eSuccess) {
			result = device.waitForFences(1, &fence, VK_TRUE, ProbeWaitNs, d);
		}
	}
	const uint64_t space = graphics.physical_device_properties.limits.sparseAddressSpaceSize;
	const uint64_t room_size =
	    std::min({headroom, buffer_limit, space > logical ? space - logical : 0}) & ~(block_size - 1);
	if (result == vk::Result::eSuccess && room_size >= block_size) {
		(void)device.resetFences(1, &fence, d);
		const vk::BufferCreateInfo room_info {.flags = BufferFlags, .size = room_size, .usage = BufferUsage};
		if (device.createBuffer(&room_info, nullptr, &room, d) != vk::Result::eSuccess) {
			room = nullptr;
			cleanup(true);
			detail = fmt::format("{}: bound, but no room for {} of other memory beside it", where, Gib(room_size));
			return Outcome::Failed;
		}
		vk::MemoryRequirements requirements {};
		device.getBufferMemoryRequirements(room, &requirements, d);
		if (requirements.alignment == 0 || requirements.alignment > block_size ||
		    room_size % requirements.alignment != 0 || (requirements.memoryTypeBits & (1u << type)) == 0) {
			detail = fmt::format("{}: no compatible sparse headroom buffer of {}", where, Gib(room_size));
			cleanup(true);
			return Outcome::Failed;
		}
		const vk::SparseMemoryBind room_bind {.resourceOffset = room_size - requirements.alignment,
		                                      .size           = requirements.alignment,
		                                      .memory         = memory,
		                                      .memoryOffset   = 0};
		const vk::SparseBufferMemoryBindInfo room_buffer {.buffer = room, .bindCount = 1, .pBinds = &room_bind};
		const vk::BindSparseInfo             room_bind_info {.bufferBindCount = 1, .pBufferBinds = &room_buffer};
		result = queue.bindSparse(1, &room_bind_info, fence, d);
		if (result == vk::Result::eSuccess) {
			result = device.waitForFences(1, &fence, VK_TRUE, ProbeWaitNs, d);
		}
	}
	switch (result) {
		case vk::Result::eSuccess:
			outcome = Outcome::Bound;
			detail  = fmt::format("{}: bound, {} of room beside it", where, Gib(room_size));
			break;
		case vk::Result::eErrorDeviceLost:
			outcome = Outcome::Lost;
			detail  = where + ": device lost";
			break;
		case vk::Result::eTimeout:
			outcome = Outcome::Stuck;
			detail  = fmt::format("no answer after {} s", ProbeWaitNs / 1'000'000'000);
			break;
		default:
			outcome = Outcome::Failed;
			detail  = vk::to_string(result);
			break;
	}
	cleanup(outcome != Outcome::Stuck);
	return outcome;
}

}

std::string GuestMirror::Unsupported(const GraphicContext& graphics) {
	if (!graphics.sparse_buffers_enabled) {
		return "the device has no sparseBinding or no sparseResidencyBuffer";
	}
	if (graphics.sparse_family == static_cast<uint32_t>(-1) || !graphics.sparse_queue) {
		return "no queue family can bind sparse memory";
	}
	return {};
}

GuestMirror::ProbeResult GuestMirror::Probe(const GraphicContext& graphics, std::span<const uint64_t> sizes,
                                            uint64_t headroom, uint64_t storage_limit) {
	ProbeResult result;
	result.refusal = Unsupported(graphics);
	if (!result.refusal.empty()) return result;
	// The probe's headroom is a real sparse buffer too. A driver may accept
	// sparse buffers larger than maxBufferSize (RADV Polaris accepts 40 GiB)
	// but it still refuses an allocation past its own per-buffer limit. Capping
	// the probe room by the reported maxBufferSize keeps the capability probe
	// from failing on a headroom-only allocation while still exercising the
	// mirror layout it is meant to test.
	uint64_t buffer_limit = PhysicalMaxBufferSize(graphics);
	if (buffer_limit == 0) buffer_limit = UINT64_MAX;
	const uint64_t mirror_limit = storage_limit == 0 ? UINT64_MAX : std::min(buffer_limit, storage_limit) & ~(WindowSize - 1);
	const auto     start        = Now();
	const uint64_t space        = graphics.physical_device_properties.limits.sparseAddressSpaceSize;
	uint64_t       previous_size = 0;
	for (size_t i = 0; i < sizes.size(); ++i) {
		const auto requested = sizes[i];
		if (requested == 0 || requested > space) {
			result.trials += fmt::format("{}{}: above the {} of sparse address space", result.trials.empty() ? "" : ", ",
			                             Gib(requested), Gib(space));
			continue;
		}
		const auto logical = storage_limit == 0 ? requested : requested & ~(WindowSize - 1);
		const auto bank = std::min(logical, mirror_limit);
		if (bank == 0 || (storage_limit != 0 && logical == previous_size)) continue;
		previous_size = logical;
		const auto count = static_cast<uint32_t>((logical + bank - 1) / bank);
		if (count > MaxSegments) {
			result.trials += fmt::format("{}{}: {} banks of {} exceed the limit of {}", result.trials.empty() ? "" : ", ",
			                             Gib(logical), count, Gib(bank), MaxSegments);
			continue;
		}
		std::string detail;
		const auto  outcome = ProbeOnce(graphics, logical, bank, count, headroom, buffer_limit, detail);
		result.trials += fmt::format("{}{}: {}", result.trials.empty() ? "" : ", ", Gib(logical), detail);
		if (outcome == Outcome::Bound) {
			result.size            = logical;
			result.segment_size    = bank;
			result.segment_count   = count;
			result.storage_size    = bank;
			result.candidate_index = i;
			break;
		}
		if (outcome == Outcome::Stuck) break;
	}
	result.ms = static_cast<double>(Now() - start) / 1e6;
	if (result.size == 0) {
		result.refusal = fmt::format("no size bound on a probe device ({})", result.trials);
	}
	return result;
}

GuestMirror::ProbeResult GuestMirror::Probe(const GraphicContext& graphics, std::span<const SegmentSpec> specs,
                                            uint64_t headroom, uint64_t storage_limit) {
	ProbeResult result;
	result.refusal = Unsupported(graphics);
	if (!result.refusal.empty()) return result;
	const auto     start      = Now();
	const uint64_t space      = graphics.physical_device_properties.limits.sparseAddressSpaceSize;
	const uint64_t max_buffer = PhysicalMaxBufferSize(graphics);
	uint64_t       buffer_limit = storage_limit != 0 && storage_limit < max_buffer ? storage_limit : max_buffer;
	if (buffer_limit == 0) buffer_limit = UINT64_MAX;
	const auto add = [&](std::string text) {
		result.trials += fmt::format("{}{}", result.trials.empty() ? "" : ", ", std::move(text));
	};
	for (size_t index = 0; index < specs.size(); ++index) {
		const auto spec = specs[index];
		if (spec.count == 0 || spec.count > MaxSegments) {
			add(fmt::format("{} x {}: {} segments exceed the limit of {}", spec.count, Gib(spec.bytes), spec.count,
			                MaxSegments));
			continue;
		}
		if (spec.bytes == 0) {
			add(fmt::format("{} x 0: an empty segment", spec.count));
			continue;
		}
		// A segment cannot exceed the physical maxBufferSize or the requested storage cap. Round down to
		// whole 16 MiB windows so a segment boundary never splits a mirror window; a single segment keeps
		// its exact size instead.
		auto   segment = std::min({spec.bytes, buffer_limit, MaxMirrorSize});
		auto   windows = segment >> WindowBits;
		if (windows == 0) windows = 1;
		if (!std::has_single_bit(windows)) windows = uint64_t {1} << (std::bit_width(windows) - 1);
		segment = windows << WindowBits;
		// A segment clamp must not shrink the requested total: add segments to keep
		// the same virtual capacity (Game 6 needs ~5.4 GiB even when maxBufferSize is 2 GiB).
		const uint64_t requested_total = spec.bytes * spec.count;
		auto           count = spec.count;
		if (segment < spec.bytes) {
			count = static_cast<uint32_t>((requested_total + segment - 1) / segment);
		}
		if (count > MaxSegments) {
			add(fmt::format("{} x {}: {} segments exceed the limit of {}", spec.count, Gib(segment), count,
			                MaxSegments));
			continue;
		}
		const auto total = segment * count;
		if (total > MaxMirrorSize) {
			add(fmt::format("{} x {}: {} exceeds the {} window limit", spec.count, Gib(segment), Gib(total),
			                MaxSlotCount));
			continue;
		}
		if (total > space) {
			add(fmt::format("{} x {}: {} is above the {} of sparse address space", spec.count, Gib(segment),
			                Gib(total), Gib(space)));
			continue;
		}
		std::string detail;
		const auto  outcome = ProbeOnce(graphics, total, segment, count, headroom, buffer_limit, detail);
		add(fmt::format("{} x {}: {}", spec.count, Gib(segment), detail));
		if (outcome == Outcome::Bound) {
			result.size            = total;
			result.segment_size    = segment;
			result.segment_count   = count;
			result.storage_size    = segment;
			result.candidate_index = index;
			break;
		}
		if (outcome == Outcome::Stuck) break;
	}
	result.ms = static_cast<double>(Now() - start) / 1e6;
	if (result.size == 0) {
		result.refusal = fmt::format("no multi-segment spec bound on a probe device ({})", result.trials);
	}
	return result;
}

GuestMirror::GuestMirror(GraphicContext& graphics, std::span<const uint64_t> sizes, uint64_t base, uint64_t guest_span,
                         uint64_t headroom, uint64_t storage_limit)
    : m_graphics(graphics), m_base(base) {
	for (;;) {
		const auto probe = Probe(graphics, sizes, headroom, storage_limit);
		Initialize(probe, guest_span);
		if (probe.size == 0 || Available() || storage_limit == 0) return;
		if (probe.candidate_index + 1 >= sizes.size()) return;
		sizes = sizes.subspan(probe.candidate_index + 1);
	}
}

GuestMirror::GuestMirror(GraphicContext& graphics, std::span<const SegmentSpec> specs, uint64_t base,
                         uint64_t guest_span, uint64_t headroom, uint64_t storage_limit)
    : m_graphics(graphics), m_base(base) {
	for (;;) {
		const auto probe = Probe(graphics, specs, headroom, storage_limit);
		Initialize(probe, guest_span);
		if (probe.size == 0 || Available() || storage_limit == 0) return;
		if (probe.candidate_index + 1 >= specs.size()) return;
		specs = specs.subspan(probe.candidate_index + 1);
	}
}

void GuestMirror::Initialize(const ProbeResult& probe, uint64_t guest_span) {
	if (probe.size == 0) {
		m_description = fmt::format("no mirror: {}", probe.refusal);
		return;
	}
	m_size          = probe.size;
	m_segment_size  = probe.segment_size != 0 ? probe.segment_size : probe.size;
	m_storage_size  = probe.storage_size != 0 ? probe.storage_size : m_segment_size;
	m_segment_count = probe.segment_count != 0 ? probe.segment_count : 1;
	EXIT_IF(m_segment_count == 0 || m_segment_count > MaxSegments);
	EXIT_IF(m_size == 0 || m_size > MaxMirrorSize);
	EXIT_IF(m_segment_size == 0 || m_segment_size > m_size);
	if (!CreateBuffers()) {
		m_size = 0;
		return;
	}
	m_guest_span = guest_span != 0 ? guest_span : m_size;
	if (guest_span != 0) m_windows.emplace(guest_span, m_size);
	m_shared_queue = m_graphics.sparse_queue == m_graphics.queue;
	m_words        = ((m_guest_span >> m_block_bits) + 63) / 64;
	m_bound          = std::make_unique<std::atomic<uint64_t>[]>(m_words);
	m_unbind_pending = std::make_unique<std::atomic<uint32_t>[]>((m_guest_span + WindowSize - 1) >> WindowBits);
	m_ready          = std::make_unique<std::atomic<uint64_t>[]>(m_words);
	m_owned          = std::make_unique<std::atomic<uint64_t>[]>(((m_guest_span >> PageBits) + 63) / 64);
	m_host           = std::make_unique<std::atomic<uint64_t>[]>(m_words);
	m_used.Resize(m_words * 64);
	m_device.assign(m_words, 0);
	vk::PhysicalDeviceVulkan13Properties properties13 {};
	vk::PhysicalDeviceProperties2        properties {.pNext = &properties13};
	m_graphics.physical_device.getProperties2(&properties);
	if (m_segment_count == 1) {
		m_description = fmt::format(
		    "sparse mirror of {} at guest address 0x{:x}, device address 0x{:x} to 0x{:x} (probe {:.1f} ms: {}), blocks of {} KiB, "
		    "{} queue of family {}, memory types 0x{:x}, every usage of the cache's buffers, shared with the readback family{}",
		    Gib(m_size), m_base, DeviceAddress(0), DeviceAddress(0) + m_size, probe.ms, probe.trials, BlockSize() >> 10u,
		    m_shared_queue ? "the work" : fmt::format("its own (index {})", m_graphics.sparse_queue_index),
		    m_graphics.sparse_family, m_memory_types,
		    m_size > properties13.maxBufferSize ? fmt::format(", above maxBufferSize ({})", Gib(properties13.maxBufferSize))
		                                        : std::string {});
	} else {
		m_description = fmt::format(
		    "segmented sparse mirror of {} in {} sparse buffers of {} at guest address 0x{:x}, device addresses 0x{:x}..0x{:x} "
		    "(probe {:.1f} ms: {}), blocks of {} KiB, {} queue of family {}, memory types 0x{:x}, every usage of the cache's "
		    "buffers, shared with the readback family",
		    Gib(m_size), m_segment_count, Gib(m_segment_size), m_base, DeviceAddress(0),
		    DeviceAddress(m_segment_count - 1) + m_segment_size, probe.ms, probe.trials, BlockSize() >> 10u,
		    m_shared_queue ? "the work" : fmt::format("its own (index {})", m_graphics.sparse_queue_index),
		    m_graphics.sparse_family, m_memory_types);
	}
	if (!m_shared_queue && WaitForDedicatedSparseBindsOnHost(m_graphics)) {
		m_description += "; waiting for dedicated sparse binds on the host (KYTY_SYNC_SPARSE_BINDS=1)";
	}
	{
		const Common::ScopedLock lock(g_mirror_mutex);
		auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
		if (dispatch.vkCmdUpdateBuffer != UpdateOutsideMirror) {
			g_update_buffer.store(dispatch.vkCmdUpdateBuffer, std::memory_order_release);
			dispatch.vkCmdUpdateBuffer = UpdateOutsideMirror;
		}
		for (uint32_t segment = 0; segment < m_segment_count; ++segment) {
			g_mirror_buffers.Set(segment, m_buffers[segment]);
		}
	}

	StallSnapshot::Name(m_semaphore, "the mirror's sparse binds", true);
	StallSnapshot::Register(this, "mirror", &GuestMirror::WriteSnapshot);
	m_binder = std::jthread([this](std::stop_token stop) { BinderThread(stop); });
}

GuestMirror::~GuestMirror() {
	StallSnapshot::Unregister(this);
	StallSnapshot::Forget(m_semaphore);
	if (m_binder.joinable()) {
		m_binder.request_stop();
		m_changed.notify_all();
		m_binder.join();
	}
	DestroyBuffers();
}

bool GuestMirror::CreateBuffers() {
	assert(m_segment_count != 0 && m_segment_count <= MaxSegments);
	const auto                    device = m_graphics.device;
	const std::array<uint32_t, 2> families {m_graphics.queue_family, m_graphics.readback_family};
	vk::BufferCreateInfo          info {.flags = BufferFlags, .size = m_segment_size, .usage = BufferUsage};
	if (m_graphics.readback_family != static_cast<uint32_t>(-1) && m_graphics.readback_family != m_graphics.queue_family) {
		info.sharingMode           = vk::SharingMode::eConcurrent;
		info.queueFamilyIndexCount = static_cast<uint32_t>(families.size());
		info.pQueueFamilyIndices   = families.data();
	}
	uint32_t types = UINT32_MAX;
	uint64_t block_size = 0;
	for (uint32_t segment = 0; segment < m_segment_count; segment++) {
		const auto made = device.createBuffer(&info, nullptr, &m_buffers[segment]);
		if (made != vk::Result::eSuccess) {
			m_buffers[segment] = nullptr;
			m_description = m_segment_count == 1
			                    ? fmt::format("no mirror: the device refused a sparse buffer of {} ({})",
			                                  Gib(m_segment_size), vk::to_string(made))
			                    : fmt::format("no mirror: the device refused sparse buffer {} of {} ({})", segment,
			                                  Gib(m_segment_size), vk::to_string(made));
			DestroyBuffers();
			return false;
		}
		const vk::BufferDeviceAddressInfo address_info {.buffer = m_buffers[segment]};
		m_device_addresses[segment] = device.getBufferAddress(&address_info);
		vk::MemoryRequirements requirements {};
		device.getBufferMemoryRequirements(m_buffers[segment], &requirements);
		if (!std::has_single_bit(requirements.alignment) || requirements.alignment > WindowSize ||
		    m_device_addresses[segment] == 0) {
			m_description = fmt::format("no mirror: unsupported page of {} bytes or missing device address",
			                            requirements.alignment);
			DestroyBuffers();
			return false;
		}
		types &= requirements.memoryTypeBits;
		block_size = std::max(block_size, requirements.alignment);
	}
	vk::MemoryRequirements requirements {};
	device.getBufferMemoryRequirements(m_buffers[0], &requirements);
	m_block_bits = std::max(MinBlockBits, static_cast<uint32_t>(std::bit_width(block_size) - 1));
	m_memory_types = types;
	const auto slots = m_segment_size >> WindowBits;
	m_segment_bits   = m_segment_count > 1 && slots != 0 && std::has_single_bit(slots)
	                       ? static_cast<uint32_t>(std::countr_zero(slots))
	                       : 0;
	// slots == 1 is valid for a multi-segment mirror and yields bits == 0; only a
	// segment smaller than one window (slots == 0) is unusable.
	EXIT_IF(m_segment_count > 1 && slots == 0);
	const vk::FenceCreateInfo         fence_info {};
	vk::SemaphoreTypeCreateInfo       timeline {.semaphoreType = vk::SemaphoreType::eTimeline, .initialValue = 0};
	const vk::SemaphoreCreateInfo     semaphore_info {.pNext = &timeline};
	if (m_memory_types == 0 ||
	    device.createFence(&fence_info, nullptr, &m_fence) != vk::Result::eSuccess ||
	    device.createSemaphore(&semaphore_info, nullptr, &m_semaphore) != vk::Result::eSuccess) {
		m_description = fmt::format("no mirror: memory types 0x{:x}, or no timeline semaphore", m_memory_types);
		DestroyBuffers();
		return false;
	}
	return true;
}

void GuestMirror::DestroyBuffers() {
	const auto device = m_graphics.device;
	for (uint32_t segment = 0; segment < m_segment_count; ++segment) {
		g_mirror_buffers.Clear(segment, m_buffers[segment]);
	}
	for (auto& buffer: m_buffers) {
		if (buffer) device.destroyBuffer(buffer);
		buffer = nullptr;
	}
	m_device_addresses.fill(0);
	for (auto& chunk: m_chunks) {
		if (chunk.allocation) {
			vmaFreeMemory(chunk.allocator, chunk.allocation);
			chunk.charge.Release();
		}
	}
	if (m_fence) device.destroyFence(m_fence);
	if (m_semaphore) device.destroySemaphore(m_semaphore);
	m_fence     = nullptr;
	m_semaphore = nullptr;
	MemoryTelemetry::resident.fetch_sub(m_bound_blocks.exchange(0, std::memory_order_relaxed) << m_block_bits, std::memory_order_relaxed);
	m_chunks.clear();
}

GuestMirror::StorageSpan GuestMirror::Storage(uint64_t logical_offset) const noexcept {
	if (logical_offset >= m_size || m_segment_count == 0) return {};
	const auto segment = SegmentOf(logical_offset);
	const auto offset  = OffsetInSegment(logical_offset);
	return {m_buffers[segment], m_device_addresses[segment] + offset, offset,
	        std::min(m_storage_size - offset, m_size - logical_offset)};
}

uint64_t GuestMirror::Offset(uint64_t address) const noexcept {
	if (address < m_base || address - m_base >= m_guest_span) return UINT64_MAX;
	return m_windows ? m_windows->Offset(address - m_base) : address - m_base;
}

uint64_t GuestMirror::Address(uint64_t offset) const noexcept {
	if (offset >= m_size) return UINT64_MAX;
	const auto relative = m_windows ? m_windows->GuestOffset(offset) : offset;
	return relative < m_guest_span ? m_base + relative : UINT64_MAX;
}

uint64_t GuestMirror::ContiguousSize(uint64_t address, uint64_t bytes) const noexcept {
	const auto first = Offset(address);
	if (first >= m_size) return 0;
	bytes = std::min({bytes, Storage(first).bytes, m_guest_span - (address - m_base)});
	// Flat offsets stay contiguous across a segment boundary, but device addresses do not: a copy or a shader
	// access cannot span two VkBuffers.
	const auto segment_left = Storage(first).bytes;
	auto       contiguous = std::min({bytes, WindowRemaining(address), segment_left});
	while (contiguous < bytes && contiguous < segment_left && Offset(address + contiguous) == first + contiguous) {
		contiguous += std::min({bytes - contiguous, WindowSize, segment_left - contiguous});
	}
	return contiguous;
}

void GuestMirror::FreeWindow(uint64_t address) {
	if (!m_windows || address < m_base) return;
	// P6: dropping the guest->slot translation must drop page ownership
	// with it. Otherwise a later Place at a different slot leaves
	// Owned() true while BufferCache's residency word still encodes the
	// old slot, and RequestRange's Owned() early return skips the
	// promotion/upload marking. Disown is a no-op when nothing is owned.
	const uint64_t begin = Common::AlignDown(address, WindowSize);
	const uint64_t end   = std::min(begin + WindowSize, m_base + m_guest_span);
	if (begin < end) Disown(begin, end);
	m_windows->Free(address - m_base);
}

void GuestMirror::RetirePins(uint64_t completed_tick) noexcept {
	if (m_windows) m_windows->RetirePins(completed_tick);
}

void GuestMirror::ReleasePendingPins(uint64_t submitted_tick) noexcept {
	if (m_windows) m_windows->ReleasePendingPins(submitted_tick);
}

bool GuestMirror::WindowBound(uint32_t window) const noexcept {
	if (!m_windows || m_bound == nullptr) return false;
	const uint64_t begin = uint64_t {window} << WindowBits;
	if (begin >= m_guest_span) return false;
	const uint64_t end   = std::min(begin + WindowSize, m_guest_span);
	const uint64_t first = begin >> m_block_bits;
	const uint64_t last  = (end - 1) >> m_block_bits;
	for (uint64_t word = first / 64; word <= last / 64; ++word) {
		const uint64_t low  = word == first / 64 ? first % 64 : 0;
		const uint64_t high = word == last / 64 ? last % 64 : 63;
		const uint64_t mask = (high == 63 ? ~uint64_t {0} : (uint64_t {2} << high) - 1) & ~((uint64_t {1} << low) - 1);
		if ((m_bound[word].load(std::memory_order_acquire) & mask) != 0) return true;
	}
	return false;
}

bool GuestMirror::WindowInFlight(uint32_t window) const noexcept {
	return m_windows && m_unbind_pending && window < ((m_guest_span + WindowSize - 1) >> WindowBits) &&
	       m_unbind_pending[window].load(std::memory_order_acquire) != 0;
}

uint32_t GuestMirror::NoteReclaimAttempt(uint64_t address, uint64_t size) noexcept {
	// Key on the whole 16 MiB windows touched, not the exact byte range: callers ask for slightly different
	// aligned sizes of the same two guest ranges (for example 0x6a1c000 and 0x6a20000), and those must share
	// the same no-progress budget or the thrash would evade the limit.
	const auto first_window = (address - m_base) >> WindowBits;
	const auto last_window = (address - m_base + size - 1) >> WindowBits;
	const auto key_address = m_base + (first_window << WindowBits);
	const auto key_size = (last_window - first_window + 1) << WindowBits;
	const auto now = Now();
	std::lock_guard lock(m_reclaim_mutex);
	ReclaimAttempt* record = nullptr;
	for (auto& attempt: m_reclaim_attempts) {
		if (attempt.address == key_address && attempt.size == key_size) {
			record = &attempt;
			break;
		}
	}
	if (record == nullptr) {
		record = &m_reclaim_attempts[m_reclaim_next++ % m_reclaim_attempts.size()];
		*record = {.address = key_address, .size = key_size, .first_ns = now, .last_ns = now, .attempts = 1};
		return 1;
	}
	if (now - record->last_ns > ReclaimWindowNs) {
		*record = {.address = key_address, .size = key_size, .first_ns = now, .last_ns = now, .attempts = 1};
		return 1;
	}
	if (record->attempts >= MaxReclaimsPerRange) return 0;
	record->last_ns = now;
	return ++record->attempts;
}

bool GuestMirror::MapWindows(uint64_t address, uint64_t size, bool pin, const Reclaimer& reclaimer, uint64_t pin_tick) {
	if (!Holds(address, size)) return false;
	if (!m_windows) return true;
	constexpr auto bits  = MirrorWindowTable::WindowBits;
	const auto     slots = m_size >> bits;
	assert(slots <= MaxSlotCount);
	if (slots == 0 || slots > MaxSlotCount) {
		::Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-mirror] cannot map guest range {:#x}+{:#x}: the {} mirror has {} windows, above the {} the 16-bit "
		    "residency field can address\n",
		    address, size, Gib(m_size), slots, MaxSlotCount));
		return false;
	}
	const auto first = (address - m_base) >> bits;
	const auto last  = (address - m_base + size - 1) >> bits;
	// A window may be dropped only when none of its mirror blocks are requested and no sparse unbind of them is
	// still in flight: then no shader-visible residency word refers to its slot, and the next GPU access re-admits
	// and re-binds it.
	const auto droppable = [this](uint32_t window) { return !WindowBound(window) && !WindowInFlight(window); };
	// A window whose submission pin retired is movable, but if it still owns blocks Map may only change its slot
	// translation. PlanReclaim returns such requested windows so the reclaimer can unbind them first.
	const auto resident = [this](uint32_t window) { return WindowBound(window) || WindowInFlight(window); };
	// P6 defensive repair: Relocate only moves/drops windows the droppable
	// predicate approved (no bound blocks, no unbind in flight), and bound
	// windows reach a move only after the reclaimer unbound them. If that
	// invariant is ever broken, the moved/dropped window's BufferCache
	// residency word still encodes the old slot while Owned() stays true,
	// so the next request would skip promotion and read the recycled
	// slot's previous tenant. Drop ownership here (forcing the re-Own ->
	// SetResident(true) path, whose stale-slot repair re-marks the pages
	// CPU-modified) and say so, throttled. GuestMirror cannot mark
	// CPU-modified itself: the tracker lives in BufferCache, which implements
	// the upload side of the repair in RequestRange.
	const auto note_bound_rehomed = [](uint64_t begin, bool was_dropped) {
		static std::atomic<int64_t> last_report {0};
		const auto                  now      = static_cast<int64_t>(Now());
		const auto                  previous = last_report.load(std::memory_order_relaxed);
		if (previous == 0 || now - previous >= 1'000'000'000) {
			last_report.store(now, std::memory_order_relaxed);
			::Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty-mirror] {} window {:#x} still had bound blocks when rehomed; ownership dropped so the "
			    "next request re-promotes and re-uploads it\n",
			    was_dropped ? "dropped" : "moved", begin));
		}
	};
	const auto apply = [&](std::vector<MirrorWindowTable::Move>& moves, std::vector<uint32_t>& dropped) {
		for (const auto& move: moves) {
			const uint64_t window_begin = m_base + (uint64_t {move.window} << bits);
			if (WindowBound(move.window)) {
				Disown(window_begin, std::min(window_begin + WindowSize, m_base + m_guest_span));
				note_bound_rehomed(window_begin, false);
			}
			::Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty-mirror] guest range {:#x}+{:#x}: window {:#x} (no GPU use yet) moved from slot {:#x} to slot {:#x} {}\n", address,
			    size, m_base + (uint64_t {move.window} << bits), move.from, move.to,
			    move.window >= first && move.window <= last ? "to sit next to the other windows of the range"
			                                                 : "to free a slot the range needs"));
		}
		for (const auto window: dropped) {
			// The drop removed the guest -> slot translation, so any page ownership recorded for the window must
			// go too: a later request has to notice the blocks are gone and upload/bind them again.
			const auto begin = m_base + (uint64_t {window} << bits);
			const bool bound = WindowBound(window);
			Disown(begin, std::min(begin + WindowSize, m_base + m_guest_span));
			if (bound) note_bound_rehomed(begin, true);
			::Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty-mirror] guest range {:#x}+{:#x}: dropped window {:#x} from its former slot to admit the range\n",
			    address, size, begin));
		}
	};
	std::vector<MirrorWindowTable::Move> moves;
	std::vector<uint32_t>                dropped;
	if (m_windows->Map(address - m_base, size, pin, &moves, &dropped, droppable, pin_tick)) {
		apply(moves, dropped);
		return true;
	}
	// Normal placement can fail when the only place for the range is occupied by resident, unpinned windows.
	// Plan which of them to vacate, ask the owner of the residency metadata to unbind/download them, wait until
	// every queued sparse unbind has passed its fence, and only then retry admission. Each attempt frees at least
	// one planned window, so this terminates even when concurrent requests pin some of the plan.
	if (reclaimer) {
		constexpr unsigned MaxReclaimIterations = 8;
		std::vector<uint32_t> previous;
		bool counted = false;
		uint32_t attempt_no = 0;
		for (unsigned iteration = 0; iteration < MaxReclaimIterations; ++iteration) {
			std::vector<uint32_t> reclaim;
			if (!m_windows->PlanReclaim(address - m_base, size, &reclaim, resident)) break;
			if (reclaim == previous) {
				::Log::WriteToConsoleAndLog(fmt::format(
				    "[kyty-mirror] guest range {:#x}+{:#x}: reclamation made no progress on the same {} window(s); "
				    "refusing the range instead of looping\n",
				    address, size, reclaim.size()));
				break;
			}
			previous = reclaim;
			// Count one attempt per admission, not per internal retry. A range that needs the same repack over and
			// over is a livelock (two ranges dragging a shared pinned window), not a transient admission.
			if (!counted) {
				attempt_no = NoteReclaimAttempt(address, size);
				if (attempt_no == 0) {
					// Two overlapping ranges can keep repacking the same shared window: each one moves it to
					// sit next to a different neighbour, so neither layout is stable. Moving is not enough.
					// Drop only this range's own scattered windows (after eviction) and place them fresh in a
					// free run, leaving the shared neighbour where the other range anchored it. A window with
					// GPU work is never dropped; in that case fall back to the old refusal.
					std::vector<uint64_t> victims;
					bool                  pinned = false;
					for (uint32_t window = first; window <= last; ++window) {
						const uint64_t relative = uint64_t {window} << bits;
						if (m_windows->Offset(relative) == UINT64_MAX) continue;
						if (m_windows->Pinned(relative)) {
							pinned = true;
							break;
						}
						victims.push_back(m_base + relative);
					}
					if (!pinned && !victims.empty()) {
						::Log::WriteToConsoleAndLog(fmt::format(
						    "[kyty-mirror] guest range {:#x}+{:#x}: already repacked {} times within {} s; dropping "
						    "its {} scattered window(s) to place the range in a free run\n",
						    address, size, MaxReclaimsPerRange, static_cast<double>(ReclaimWindowNs) / 1e9,
						    victims.size()));
						if (reclaimer(victims)) {
							WaitIdle();
							std::vector<uint32_t> dropped;
							dropped.reserve(victims.size());
							for (const auto victim: victims) {
								m_windows->Free(victim - m_base);
								dropped.push_back(static_cast<uint32_t>((victim - m_base) >> bits));
							}
							std::vector<MirrorWindowTable::Move> no_moves;
							apply(no_moves, dropped);
							moves.clear();
							dropped.clear();
							if (m_windows->Map(address - m_base, size, pin, &moves, &dropped, droppable, pin_tick)) {
								apply(moves, dropped);
								return true;
							}
						}
					}
					::Log::WriteToConsoleAndLog(fmt::format(
					    "[kyty-mirror] guest range {:#x}+{:#x}: already repacked {} times within {} s; refusing the "
					    "range instead of thrashing the mirror and exhausting memory\n",
					    address, size, MaxReclaimsPerRange,
					    static_cast<double>(ReclaimWindowNs) / 1e9));
					break;
				}
				counted = true;
			}
			std::vector<uint64_t> windows;
			windows.reserve(reclaim.size());
			size_t repacked = 0;
			for (const auto window: reclaim) {
				windows.push_back(m_base + (uint64_t {window} << bits));
				if (window >= first && window <= last && m_windows->Pinned(uint64_t {window} << bits)) ++repacked;
			}
			::Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty-mirror] guest range {:#x}+{:#x}: reclaiming {} resident window(s), {} of them pinned windows of "
			    "the range (attempt {}), to admit the range\n",
			    address, size, windows.size(), repacked, attempt_no));
			if (!reclaimer(windows)) break;
			// The callback unbinds the blocks, but the binder owns the actual vkQueueBindSparse/fence pair.
			// Do not let the table reuse a slot while one of its unbinds is still in flight.
			WaitIdle();
			moves.clear();
			dropped.clear();
			if (m_windows->Map(address - m_base, size, pin, &moves, &dropped, droppable, pin_tick)) {
				apply(moves, dropped);
				return true;
			}
		}
	}
	const auto use = [&](uint64_t window) {
		return m_windows->Pinned(window << bits) ? "GPU work" : "no GPU use yet";
	};
	const auto owner = [&](uint64_t slot) {
		const auto guest = m_windows->GuestOffset(slot << bits);
		if (guest == UINT64_MAX) return std::string("nothing");
		return fmt::format("window {:#x} ({})", m_base + (guest & ~(WindowSize - 1)), use(guest >> bits));
	};
	const auto counts = m_windows->Counts();
	::Log::WriteToConsoleAndLog(fmt::format(
	    "[kyty-mirror] refused guest range {:#x}+{:#x}: no run of adjacent free or movable slots of the {} mirror can hold its {} "
	    "windows; windows with GPU work keep their slots; occupancy {}/{} slots used ({} pinned, {} unpinned, {} free)\n",
	    address, size, Gib(m_size), last - first + 1, counts.used, counts.slots, counts.pinned, counts.used - counts.pinned,
	    counts.slots - counts.used));
	for (auto window = first == 0 ? 0 : first - 1; window <= last + 1 && window <= first + 10 && (window << bits) < m_guest_span;
	     window++) {
		const auto offset = m_windows->Offset(window << bits);
		::Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-mirror]   window {:#x}: {}; home slot {:#x} held by {}; next slot held by {}\n", m_base + (window << bits),
		    offset == UINT64_MAX ? std::string("no slot") : fmt::format("slot {:#x} ({})", offset >> bits, use(window)),
		    window % slots, owner(window % slots), offset == UINT64_MAX ? std::string("-") : owner((offset >> bits) + 1)));
	}
	return false;
}

bool GuestMirror::IsBound(uint64_t vaddr) const noexcept {
	const auto block = (vaddr - m_base) >> m_block_bits;
	return vaddr >= m_base && block / 64 < m_words && (m_bound[block / 64].load(std::memory_order_relaxed) & (uint64_t {1} << (block % 64))) != 0;
}

bool GuestMirror::AllSet(const std::atomic<uint64_t>* bits, uint32_t shift, uint64_t vaddr, uint64_t size) const noexcept {
	if (!Holds(vaddr, size)) return false;
	const auto first = (vaddr - m_base) >> shift;
	const auto last  = (vaddr - m_base + size - 1) >> shift;
	for (auto word = first / 64; word <= last / 64; word++) {
		const auto low  = word == first / 64 ? first % 64 : 0;
		const auto high = word == last / 64 ? last % 64 : 63;
		const auto mask = (high == 63 ? ~uint64_t {0} : (uint64_t {2} << high) - 1) & ~((uint64_t {1} << low) - 1);
		if ((bits[word].load(std::memory_order_acquire) & mask) != mask) return false;
	}
	return true;
}

bool GuestMirror::Requested(uint64_t vaddr, uint64_t size) const noexcept {
	return AllSet(m_bound.get(), m_block_bits, vaddr, size);
}

bool GuestMirror::Ready(uint64_t vaddr, uint64_t size) const noexcept {
	return AllSet(m_ready.get(), m_block_bits, vaddr, size);
}

bool GuestMirror::Owned(uint64_t vaddr, uint64_t size) const noexcept {
	return AllSet(m_owned.get(), PageBits, vaddr, size);
}

bool GuestMirror::AnyOwned(uint64_t vaddr, uint64_t size) const noexcept {
	bool any = false;
	ForEachOwned(vaddr, size, [&any](uint64_t, uint64_t) { any = true; });
	return any;
}

void GuestMirror::Own(uint64_t vaddr, uint64_t size, Runs* fresh) {
	if (!Holds(vaddr, size)) return;
	const auto first = (vaddr - m_base) >> PageBits;
	const auto last  = (vaddr - m_base + size - 1) >> PageBits;
	for (auto word = first / 64; word <= last / 64; word++) {
		const auto low   = word == first / 64 ? first % 64 : 0;
		const auto high  = word == last / 64 ? last % 64 : 63;
		const auto mask  = (high == 63 ? ~uint64_t {0} : (uint64_t {2} << high) - 1) & ~((uint64_t {1} << low) - 1);
		const auto value = m_owned[word].load(std::memory_order_relaxed);
		auto       added = mask & ~value;
		if (added == 0) continue;
		m_owned[word].store(value | mask, std::memory_order_release);
		while (fresh != nullptr && added != 0) {
			const auto start  = static_cast<uint64_t>(std::countr_zero(added));
			const auto length = static_cast<uint64_t>(std::countr_one(added >> start));
			const auto begin  = m_base + ((word * 64 + start) << PageBits);
			const auto end    = begin + (length << PageBits);
			if (!fresh->empty() && fresh->back().second == begin) {
				fresh->back().second = end;
			} else {
				fresh->emplace_back(begin, end);
			}
			added = start + length >= 64 ? 0 : added & ~((uint64_t {1} << (start + length)) - 1);
		}
	}
}

void GuestMirror::Disown(uint64_t begin, uint64_t end) noexcept {
	if (begin >= end || !Holds(begin, end - begin)) return;
	const auto first = Common::AlignDown(begin - m_base, BlockSize()) >> PageBits;
	const auto last  = (Common::AlignUp(end - m_base, BlockSize()) - 1) >> PageBits;
	for (auto word = first / 64; word <= last / 64; word++) {
		const auto low  = word == first / 64 ? first % 64 : 0;
		const auto high = word == last / 64 ? last % 64 : 63;
		const auto mask = (high == 63 ? ~uint64_t {0} : (uint64_t {2} << high) - 1) & ~((uint64_t {1} << low) - 1);
		m_owned[word].fetch_and(~mask, std::memory_order_release);
	}
}

bool GuestMirror::AnyRequested(uint64_t vaddr, uint64_t size) const noexcept {
	bool any = false;
	ForEachRequested(vaddr, size, [&any](uint64_t, uint64_t) { any = true; });
	return any;
}

void GuestMirror::Use(uint64_t vaddr, uint64_t size) noexcept {
	if (!Holds(vaddr, size)) return;
	m_used.Mark((vaddr - m_base) >> m_block_bits, (vaddr - m_base + size - 1) >> m_block_bits);
}

void GuestMirror::NoteDevice(uint64_t vaddr, uint64_t size) noexcept {
	if (!Holds(vaddr, size)) return;
	const auto first = (vaddr - m_base) >> m_block_bits;
	const auto last  = (vaddr - m_base + size - 1) >> m_block_bits;
	for (auto block = first; block <= last; block++) {
		m_device[block / 64] |= uint64_t {1} << (block % 64);
	}
}

void GuestMirror::Age(uint32_t frame) {
	m_used.Fold(frame);
}

uint64_t GuestMirror::ResidencyTraceId() noexcept {
	const char* trace = std::getenv("KYTY_MIRROR_RESIDENCY_TRACE");
	if (trace == nullptr || std::strcmp(trace, "1") != 0) return 0;
	static std::atomic<uint64_t> next {1};
	return next.fetch_add(1, std::memory_order_relaxed);
}

bool GuestMirror::TakeResidencyBinderEvent() noexcept {
	if (m_residency_trace == 0 || m_residency_trace_events > ResidencyTraceMaxBinderEvents) return false;
	if (m_residency_trace_events++ < ResidencyTraceMaxBinderEvents) return true;
	ResidencyTraceLimit(m_residency_trace, "binder_events");
	return false;
}

void GuestMirror::StopResidencyTrace(const char* reason) noexcept {
	m_residency_trace_stopped = true;
	ResidencyTraceLimit(m_residency_trace, reason);
}

void GuestMirror::PickVictims(uint64_t over, uint32_t older_than, Runs& victims, const EvictionContext* context) {
	victims.clear();
	if (m_size == 0) return;
	const auto  slots  = static_cast<uint32_t>(std::max<uint64_t>(ChunkBytes >> m_block_bits, 1));
	std::unique_ptr<char[]> trace_buffer;
	ResidencyTraceLine decision {};
	const auto& chosen = m_picker.Pick(
	    m_words, [this](uint64_t word) { return m_bound[word].load(std::memory_order_acquire); },
	    [this](uint64_t word) { return m_device[word]; }, [this](uint64_t word) { return m_host[word].load(std::memory_order_acquire); },
	    m_used, older_than, over, slots, BlockSize(),
	    [this] {
		    m_settles.fetch_add(1, std::memory_order_relaxed);
		    WaitIdle();
	    },
	    [this](uint64_t block) {
		    const auto found = m_block_slots.find(block);
		    return found == m_block_slots.end() ? MirrorEviction::NoChunk : found->second.chunk;
	    },
	    [this](std::vector<MirrorEviction::ChunkState>& chunks) {
		    chunks.resize(m_chunks.size());
		    for (size_t index = 0; index < m_chunks.size(); index++) {
			    chunks[index] = {m_chunks[index].memory ? m_chunks[index].used : 0u, m_chunks[index].local};
		    }
	    },
	    [&](std::span<const MirrorEviction::Candidate> candidates, std::span<const MirrorEviction::ChunkState> chunks) {
		    if (m_residency_trace == 0 || m_residency_trace_stopped) return;
		    if (m_residency_trace_decisions == ResidencyTraceMaxDecisions) return StopResidencyTrace("decisions");
		    if (candidates.size() > ResidencyTraceMaxCandidates) return StopResidencyTrace("candidates");
		    if (chunks.size() > ResidencyTraceMaxChunks) return StopResidencyTrace("chunks");
		    const auto maximum = 512 + 128 * candidates.size() + 32 * chunks.size();
		    const auto capacity = std::min(maximum, ResidencyTraceMaxBytes - m_residency_trace_bytes);
		    if (capacity == 0) return StopResidencyTrace("bytes");
		    trace_buffer.reset(new (std::nothrow) char[capacity]);
		    if (!trace_buffer) return StopResidencyTrace("allocation");
		    decision.data = {trace_buffer.get(), capacity};
		    decision.Append(
		        "[kyty-residency] {{\"type\":\"decision\",\"version\":1,\"mirror\":{},\"decision\":{},"
		        "\"t_ns\":{},\"over\":{},\"slots\":{},\"block_bytes\":{},",
		        m_residency_trace, m_residency_trace_decisions + 1, Now(), over, slots, BlockSize());
		    if (context != nullptr) {
			    decision.Append("\"frame\":{},\"heap_usage\":{},\"heap_target\":{},",
			                    context->frame, context->heap_usage, context->heap_target);
		    }
		    decision.Append("\"candidates\":[");
		    for (size_t index = 0; index < candidates.size(); index++) {
			    const auto& candidate = candidates[index];
			    decision.Append("{}[{},{},{},{},{}]", index == 0 ? "" : ",", candidate.block,
			                    candidate.chunk, candidate.age, candidate.device, candidate.host);
		    }
		    decision.Append("],\"chunks\":[");
		    for (size_t index = 0; index < chunks.size(); index++) {
			    decision.Append("{}[{},{}]", index == 0 ? "" : ",", chunks[index].live, chunks[index].local);
		    }
		    decision.Append("],\"chosen\":[");
	    });
	if (trace_buffer) {
		for (size_t index = 0; index < chosen.size(); index++) {
			decision.Append("{}{}", index == 0 ? "" : ",", chosen[index]);
		}
		decision.Append("]}}\n");
		if (decision.clipped) {
			StopResidencyTrace("bytes");
		} else if (std::fwrite(decision.data.data(), 1, decision.size, stderr) == decision.size) {
			m_residency_trace_bytes += decision.size;
			m_residency_trace_decisions++;
		} else {
			m_residency_trace_stopped = true;
		}
	}
	for (const auto block: chosen) {
		const auto begin = m_base + (block << m_block_bits);
		if (!victims.empty() && victims.back().second == begin) {
			victims.back().second += BlockSize();
		} else {
			victims.emplace_back(begin, begin + BlockSize());
		}
	}
}

void GuestMirror::FilterAgeVictims(Runs& victims) const {
	Runs cold;
	for (const auto& [begin, end]: victims) {
		for (auto address = begin; address < end; address += BlockSize()) {
			const auto block = (address - m_base) >> m_block_bits;
			if (m_used.Pending(block)) continue;
			if (!cold.empty() && cold.back().second == address) {
				cold.back().second += BlockSize();
			} else {
				cold.emplace_back(address, address + BlockSize());
			}
		}
	}
	victims.swap(cold);
}

void GuestMirror::Release(const Runs& runs) {
	if (m_size == 0 || runs.empty()) return;
	Flush();
	std::vector<Run> blocks;
	for (const auto& [begin, end]: runs) {
		if (begin >= end || !Holds(begin, end - begin)) continue;
		const auto first = (begin - m_base) >> m_block_bits;
		const auto last  = (end - m_base - 1) >> m_block_bits;
		for (auto block = first; block <= last; block++) {
			const auto bit = uint64_t {1} << (block % 64);
			if ((m_bound[block / 64].load(std::memory_order_relaxed) & bit) == 0) continue;
			m_ready[block / 64].fetch_and(~bit, std::memory_order_acq_rel);
			m_bound[block / 64].fetch_and(~bit, std::memory_order_relaxed);
			m_device[block / 64] &= ~bit;
			if (!blocks.empty() && blocks.back().first + blocks.back().count == block) {
				blocks.back().count++;
			} else {
				blocks.push_back({block, 1});
			}
		}
	}
	// Account for the queued unbind per run before posting it: vkQueueBindSparse resolves each slot when the
	// binder thread executes the command, so the window must not move or be dropped until then.
	if (m_unbind_pending) {
		for (const auto& run: blocks) {
			const auto begin_byte = uint64_t {run.first} << m_block_bits;
			const auto end_byte   = uint64_t {run.first + run.count} << m_block_bits;
			const auto first      = begin_byte >> WindowBits;
			const auto last       = (end_byte - 1) >> WindowBits;
			for (auto window = first; window <= last; ++window) {
				m_unbind_pending[window].fetch_add(1, std::memory_order_release);
			}
		}
	}
	for (const auto& [begin, end]: runs) Disown(begin, end);
	if (!blocks.empty()) Post({.kind = Kind::Unbind, .runs = std::move(blocks)});
}

void GuestMirror::NoteRange(uint64_t vaddr, uint64_t size, Runs* fresh, uint64_t pin_tick) {
	if (m_size == 0 || size == 0 || UINT64_MAX - vaddr < size) return;
	const uint64_t blocks = m_guest_span >> m_block_bits;
	if (vaddr < m_base) {
		m_outside_blocks += ((std::min(vaddr + size, m_base) - vaddr + BlockSize() - 1) >> m_block_bits);
		if (vaddr + size <= m_base) return;
		size -= m_base - vaddr;
		vaddr = m_base;
	}
	const uint64_t first  = (vaddr - m_base) >> m_block_bits;
	uint64_t       last   = (vaddr - m_base + size - 1) >> m_block_bits;
	if (first >= blocks) {
		m_outside_blocks += last - first + 1;
		return;
	}
	if (last >= blocks) {
		m_outside_blocks += last - blocks + 1;
		last = blocks - 1;
	}
	for (auto block = first; block <= last; block++) {
		auto&      word  = m_bound[block / 64];
		const auto bit   = uint64_t {1} << (block % 64);
		const auto value = word.load(std::memory_order_relaxed);
		if ((value & bit) != 0) continue;
		word.store(value | bit, std::memory_order_relaxed);
		if (fresh != nullptr) {
			const auto begin = m_base + (block << m_block_bits);
			if (!fresh->empty() && fresh->back().second == begin) {
				fresh->back().second += BlockSize();
			} else {
				fresh->emplace_back(begin, begin + BlockSize());
			}
		}
		if (m_pending.empty()) m_first_pending.store(Now(), std::memory_order_relaxed);
		m_pending_blocks.fetch_add(1, std::memory_order_relaxed);
		if (!m_pending.empty() && m_pending.back().first + m_pending.back().count == block) {
			m_pending.back().count++;
		} else {
			m_pending.push_back({block, 1});
		}
	}
	// Pin after the blocks are requested, not just when the range was mapped: a concurrent release that unpins a
	// fully unbound window must not leave a freshly requested window movable. The tick scopes the pin to this
	// submission instead of the resource lifetime.
	if (m_windows) m_windows->PinUntil(vaddr - m_base, (last - first + 1) << m_block_bits, pin_tick);
}

void GuestMirror::Post(Command&& command) {
	{
		Common::ScopedLock lock(m_mutex);
		if (m_closed.load(std::memory_order_acquire)) return;
		if (command.kind == Kind::Bind && !m_commands.empty() && m_commands.back().kind == Kind::Bind) {
			auto& queued = m_commands.back();
			queued.runs.insert(queued.runs.end(), command.runs.begin(), command.runs.end());
			queued.value     = std::max(queued.value, command.value);
			queued.requested = std::min(queued.requested, command.requested);
		} else {
			m_commands.push_back(std::move(command));
		}
	}
	m_changed.notify_all();
}

GuestMirror::Wait GuestMirror::Submit() {
	if (m_size == 0) return {};
	Flush();
	const auto posted = m_bind_posted.load(std::memory_order_relaxed);
	if (m_bind_signaled.load(std::memory_order_acquire) >= posted) return {};
	m_waits.fetch_add(1, std::memory_order_relaxed);
	if (m_shared_queue) {
		WaitBound(posted);
		return {};
	}
	if (WaitForDedicatedSparseBindsOnHost(m_graphics)) WaitBound(posted);
	return {.semaphore = m_semaphore,
	        .value     = posted,
	        .gate      = [](void* owner, uint64_t value) { return static_cast<GuestMirror*>(owner)->WaitQueued(value); },
	        .owner     = this};
}

void GuestMirror::Flush() {
	if (m_pending.empty()) return;
	m_pending_blocks.store(0, std::memory_order_relaxed);
	Post({.kind  = Kind::Bind,
	      .runs  = std::move(m_pending),
	      .value = m_bind_posted.fetch_add(1, std::memory_order_relaxed) + 1,
	      .requested = m_first_pending.load(std::memory_order_relaxed)});
	m_pending.clear();
}

void GuestMirror::WaitIdle() {
	if (m_size == 0) return;
	KYTY_FRAME_STAGE(WaitMirror);
	Common::UniqueLock lock(m_mutex);
	m_changed.wait(lock.Native(), [this]() KYTY_REQUIRES(m_mutex) { return m_commands.empty() && !m_busy; });
}

void GuestMirror::WaitBound(uint64_t value) {
	if (m_size == 0) return;
	KYTY_FRAME_STAGE(WaitMirror);
	Common::UniqueLock lock(m_mutex);
	m_changed.wait(lock.Native(), [this, value]() KYTY_REQUIRES(m_mutex) {
		return m_closed.load(std::memory_order_acquire) || m_bind_signaled.load(std::memory_order_acquire) >= value;
	});
}

bool GuestMirror::WaitQueued(uint64_t value) {
	if (m_bind_queued.load(std::memory_order_acquire) >= value) return true;
	Common::UniqueLock lock(m_mutex);
	m_changed.wait(lock.Native(), [this, value]() KYTY_REQUIRES(m_mutex) {
		return m_closed.load(std::memory_order_acquire) || m_bind_queued.load(std::memory_order_acquire) >= value;
	});
	return m_bind_queued.load(std::memory_order_acquire) >= value;
}

void GuestMirror::BinderThread(std::stop_token stop) {
	KYTY_PROFILER_THREAD("Thread_GuestMirror");
	for (;;) {
		Command command;
		{
			Common::UniqueLock lock(m_mutex);
			m_changed.wait(lock.Native(), stop, [this]() KYTY_REQUIRES(m_mutex) { return !m_commands.empty(); });
			if (m_commands.empty()) return;
			command = std::move(m_commands.front());
			m_commands.pop_front();
			m_busy = true;
		}
		uint64_t blocks = 0;
		for (const auto& run: command.runs) blocks += run.count;
		m_run_value.store(command.value, std::memory_order_relaxed);
		m_run_blocks.store(blocks, std::memory_order_relaxed);
		m_run_ranges.store(command.runs.size(), std::memory_order_relaxed);
		m_run_since.store(Now(), std::memory_order_relaxed);
		m_run_kind.store(command.kind == Kind::Bind ? 1u : 2u, std::memory_order_release);
		{
			KYTY_FRAME_STAGE(Mirror);
			switch (command.kind) {
				case Kind::Bind: Bind(command); break;
				case Kind::Unbind: Unbind(command); break;
			}
		}
		if (AgcDriver::FrameCaptureHook::SparseActive()) {
			for (const auto& run: command.runs) {
				AgcDriver::FrameCaptureHook::SparseBindState state;
				state.resource         = AgcDriver::FrameCaptureHook::SparseResourceKind::GuestRange;
				state.resourceId       = command.value;
				state.address          = m_base + (run.first << m_block_bits);
				state.bytes            = run.count << m_block_bits;
				state.pageSize         = BlockSize();
				state.bindingId        = command.value;
				state.offset           = run.first << m_block_bits;
				state.queueFamily      = m_graphics.sparse_family;
				state.bind             = command.kind == Kind::Bind;
				state.rendererObserved = true;
				AgcDriver::FrameCaptureHook::EmitSparseBind(state);
			}
		}
		m_run_kind.store(0, std::memory_order_release);
		Enter(Stage::Idle);
		m_commands_done.fetch_add(1, std::memory_order_relaxed);
		{
			Common::ScopedLock lock(m_mutex);
			if (command.kind == Kind::Bind) m_bind_signaled.store(command.value, std::memory_order_release);
			m_busy = false;
		}
		m_changed.notify_all();
	}
}

GuestMirror::Grant GuestMirror::Allocate(uint64_t wanted) {
	const auto slots = static_cast<uint32_t>(std::max<uint64_t>(ChunkBytes >> m_block_bits, 1));
	if (const auto limit = s_test_block_limit.load(std::memory_order_relaxed); limit != 0) {
		if (m_live_slots >= limit) {
			m_last_failure = VK_ERROR_OUT_OF_DEVICE_MEMORY;
			return {};
		}
		wanted = std::min(wanted, limit - m_live_slots);
	}
	if (m_current_chunk != UINT32_MAX && m_chunks[m_current_chunk].next < slots) {
		auto&      chunk = m_chunks[m_current_chunk];
		const auto count = static_cast<uint32_t>(std::min<uint64_t>(wanted, slots - chunk.next));
		const auto first = chunk.next;
		chunk.next += count;
		chunk.used += count;
		m_live_slots += count;
		return {m_current_chunk, first, count};
	}
	const auto take = [this](std::vector<Slot>& free) -> Grant {
		const auto slot = free.back();
		free.pop_back();
		m_chunks[slot.chunk].used++;
		m_live_slots++;
		return {slot.chunk, slot.index, 1};
	};
	if (!m_free_slots.empty()) return take(m_free_slots);
	const VkMemoryRequirements requirements {.size = uint64_t {slots} << m_block_bits, .alignment = BlockSize(),
	                                         .memoryTypeBits = m_memory_types};
	uint32_t host_types = 0;
	for (uint32_t type = 0; type < VK_MAX_MEMORY_TYPES; type++) {
		if ((m_memory_types >> type & 1u) != 0 && !m_graphics.IsLocalMemoryType(type)) host_types |= 1u << type;
	}
	const bool can_spill = host_types != 0 && m_graphics.spill_allocator != nullptr && m_graphics.CanReportMemoryUsage();
	bool       local = true;
	if (can_spill) {
		const auto sample = m_graphics.GetLocalMemoryUsage();
		local = m_admission.Local({sample.usage, sample.target, sample.taken}, requirements.size, static_cast<int64_t>(Now()));
		const auto limit = m_bound_limit.load(std::memory_order_relaxed);
		if (local && MirrorEviction::SpillAtLimit(m_bound_blocks.load(std::memory_order_relaxed) << m_block_bits, limit)) {
			local = false;
		}
	}
	if ((!can_spill || !local) && !m_spill_slots.empty()) return take(m_spill_slots);
	VmaAllocationCreateInfo allocation {};
	allocation.flags          = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
	allocation.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
	allocation.priority       = m_graphics.memory_priority_ext_enabled ? 0.5f : 0.0f;
	Chunk chunk {.allocator = m_graphics.allocator};
	VmaAllocationInfo info {};
	auto result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
	if (!local) {
		auto host = requirements;
		host.memoryTypeBits = host_types;
		auto host_allocation = allocation;
		host_allocation.preferredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
		host_allocation.priority       = m_graphics.memory_priority_ext_enabled ? 0.1f : 0.0f;
		result = vmaAllocateMemory(m_graphics.spill_allocator, &host, &host_allocation, &chunk.allocation, &info);
		if (result == VK_SUCCESS) chunk.allocator = m_graphics.spill_allocator;
	}
	if (result != VK_SUCCESS) result = vmaAllocateMemory(chunk.allocator, &requirements, &allocation, &chunk.allocation, &info);
	if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY && m_graphics.spill_allocator != nullptr) {
		chunk.allocator = m_graphics.spill_allocator;
		if (host_types != 0) {
			auto host = requirements;
			host.memoryTypeBits = host_types;
			allocation.preferredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
			allocation.priority       = m_graphics.memory_priority_ext_enabled ? 0.1f : 0.0f;
			result = vmaAllocateMemory(chunk.allocator, &host, &allocation, &chunk.allocation, &info);
		}
		if (result != VK_SUCCESS) {
			allocation.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
			allocation.priority       = m_graphics.memory_priority_ext_enabled ? 0.5f : 0.0f;
			result = vmaAllocateMemory(chunk.allocator, &requirements, &allocation, &chunk.allocation, &info);
		}
	}
	if (result != VK_SUCCESS) {
		m_last_failure = result;
		return {};
	}
	EXIT_IF(info.offset != 0);
	chunk.local = m_graphics.IsLocalMemoryType(info.memoryType);
	chunk.charge.Add(MemoryTelemetry::Kind::Mirror, chunk.local, info.size);
	chunk.memory = info.deviceMemory;
	if (!chunk.local) m_spilled_chunks.fetch_add(1, std::memory_order_relaxed);
	if (!m_free_chunks.empty()) {
		m_current_chunk = m_free_chunks.back();
		m_free_chunks.pop_back();
		m_chunks[m_current_chunk] = chunk;
	} else {
		m_current_chunk = static_cast<uint32_t>(m_chunks.size());
		m_chunks.push_back(chunk);
	}
	m_chunk_count.fetch_add(1, std::memory_order_relaxed);
	return Allocate(wanted);
}

GuestMirror::Grant GuestMirror::Recover(uint64_t wanted, const Command& command) {
	if (!m_binds.empty()) {
		Execute(m_binds, "bind", 0);
		m_binds.clear();
	}
	Enter(Stage::Starved);
	const auto since = Now();
	const auto bytes = std::max<uint64_t>(wanted << m_block_bits, ChunkBytes);
	const auto starvation = m_starvations.fetch_add(1, std::memory_order_relaxed) + 1;
	m_starved.store(bytes, std::memory_order_release);
	m_changed.notify_all();
	const auto live_mib = [this] { return static_cast<double>(m_live_slots << m_block_bits) / static_cast<double>(1u << 20u); };
	std::fprintf(stderr,
	             "[kyty-mirror] could not allocate %" PRIu64 " MiB for the mirror (%s) for bind %" PRIu64
	             " with %.1f MiB bound in %" PRIu64 " chunks: waiting up to %.1f s for blocks given back (starvation %" PRIu64 ")\n",
	             bytes >> 20u, vk::to_string(static_cast<vk::Result>(m_last_failure)).c_str(), command.value, live_mib(),
	             m_chunk_count.load(std::memory_order_relaxed), static_cast<double>(StarveGraceNs) / 1e9, starvation);
	uint64_t early    = 0;
	uint64_t reported = since;
	Grant    grant {};
	for (;;) {
		early += RunQueuedUnbinds();
		m_binds.clear();
		Enter(Stage::Starved);
		grant = Allocate(wanted);
		if (grant.count != 0 || Closed()) break;
		const auto now = Now();
		if (now - since >= StarveGraceNs) break;
		if (now - reported >= StarveReportNs) {
			reported = now;
			std::fprintf(stderr, "[kyty-mirror] still waiting for %" PRIu64 " MiB after %.1f s, %" PRIu64 " blocks given back so far\n",
			             bytes >> 20u, static_cast<double>(now - since) / 1e9, early);
		}
		Common::UniqueLock lock(m_mutex);
		m_changed.wait_for(lock.Native(), std::chrono::nanoseconds(StarvePollNs), [this]() KYTY_REQUIRES(m_mutex) {
			return m_closed.load(std::memory_order_acquire) ||
			       std::any_of(m_commands.begin(), m_commands.end(), [](const Command& queued) { return queued.kind == Kind::Unbind; });
		});
	}
	const auto waited = Now() - since;
	m_starved.store(0, std::memory_order_release);
	m_starved_ns.fetch_add(waited, std::memory_order_relaxed);
	m_early_unbinds.fetch_add(early, std::memory_order_relaxed);
	std::fprintf(stderr,
	             "[kyty-mirror] %s after %.1f ms: %" PRIu64 " blocks (%.1f MiB) given back before the bind, %.1f MiB bound in %" PRIu64
	             " chunks\n",
	             grant.count != 0 ? "recovered" : Closed() ? "closed" : "gave up waiting, the rest of the bind stays unbound",
	             static_cast<double>(waited) / 1e6, early,
	             static_cast<double>(early << m_block_bits) / static_cast<double>(1u << 20u), live_mib(),
	             m_chunk_count.load(std::memory_order_relaxed));
	m_changed.notify_all();
	Enter(Stage::Allocating);
	return grant;
}

uint64_t GuestMirror::RunQueuedUnbinds() {
	std::vector<Command> unbinds;
	{
		Common::ScopedLock lock(m_mutex);
		for (auto queued = m_commands.begin(); queued != m_commands.end();) {
			if (queued->kind == Kind::Unbind) {
				unbinds.push_back(std::move(*queued));
				queued = m_commands.erase(queued);
			} else {
				++queued;
			}
		}
	}
	if (unbinds.empty()) return 0;
	const auto before = m_unbound_blocks.load(std::memory_order_relaxed);
	for (const auto& unbind: unbinds) Unbind(unbind);
	m_commands_done.fetch_add(unbinds.size(), std::memory_order_relaxed);
	m_changed.notify_all();
	return m_unbound_blocks.load(std::memory_order_relaxed) - before;
}

void GuestMirror::Spoil(uint64_t first, uint64_t count) {
	{
		Common::ScopedLock lock(m_mutex);
		const auto begin = m_base + (first << m_block_bits);
		const auto end   = m_base + ((first + count) << m_block_bits);
		if (!m_spoiled.empty() && m_spoiled.back().second == begin) {
			m_spoiled.back().second = end;
		} else {
			m_spoiled.emplace_back(begin, end);
		}
	}
	m_spoiled_blocks.fetch_add(count, std::memory_order_relaxed);
	m_spoiled_blocks_pending.fetch_add(count, std::memory_order_release);
}

GuestMirror::Runs GuestMirror::TakeSpoiled() {
	Runs runs;
	Common::ScopedLock lock(m_mutex);
	runs.swap(m_spoiled);
	m_spoiled_blocks_pending.store(0, std::memory_order_release);
	return runs;
}

uint64_t GuestMirror::UnrequestedBytes(uint64_t vaddr, uint64_t size) const noexcept {
	if (m_size == 0 || size == 0 || vaddr >= m_base + m_guest_span || vaddr + size <= m_base) return 0;
	const auto begin = std::max(vaddr, m_base);
	const auto end   = std::min(vaddr + size, m_base + m_guest_span);
	const auto first = (begin - m_base) >> m_block_bits;
	const auto last  = (end - m_base - 1) >> m_block_bits;
	uint64_t   count = 0;
	for (auto word = first / 64; word <= last / 64; word++) {
		const auto low  = word == first / 64 ? first % 64 : 0;
		const auto high = word == last / 64 ? last % 64 : 63;
		const auto mask = (high == 63 ? ~uint64_t {0} : (uint64_t {2} << high) - 1) & ~((uint64_t {1} << low) - 1);
		count += static_cast<uint64_t>(std::popcount(~m_bound[word].load(std::memory_order_relaxed) & mask));
	}
	return count << m_block_bits;
}

void GuestMirror::PickCold(uint64_t bytes, uint32_t older_than, Runs& victims,
                           const std::function<bool(uint64_t)>& eligible) const {
	victims.clear();
	if (m_size == 0 || bytes == 0 || older_than == 0) return;
	std::vector<MirrorEviction::Candidate> candidates;
	MirrorEviction::Collect(
	    m_words, [this](uint64_t word) { return m_bound[word].load(std::memory_order_acquire); },
	    [this](uint64_t word) { return m_device[word]; }, [this](uint64_t word) { return m_host[word].load(std::memory_order_acquire); },
	    m_used, older_than, candidates);
	std::sort(candidates.begin(), candidates.end(), [](const MirrorEviction::Candidate& a, const MirrorEviction::Candidate& b) {
		return a.age != b.age ? a.age < b.age : a.block < b.block;
	});
	const auto wanted = (bytes + BlockSize() - 1) >> m_block_bits;
	std::vector<uint64_t> chosen;
	for (const auto& candidate: candidates) {
		if (chosen.size() >= wanted) break;
		if (eligible(m_base + (candidate.block << m_block_bits))) chosen.push_back(candidate.block);
	}
	std::sort(chosen.begin(), chosen.end());
	for (const auto block: chosen) {
		const auto begin = m_base + (block << m_block_bits);
		if (!victims.empty() && victims.back().second == begin) {
			victims.back().second += BlockSize();
		} else {
			victims.emplace_back(begin, begin + BlockSize());
		}
	}
}

void GuestMirror::Enter(Stage stage) noexcept {
	m_stage_since.store(Now(), std::memory_order_relaxed);
	m_run_stage.store(static_cast<uint32_t>(stage), std::memory_order_release);
}

void GuestMirror::Bind(const Command& command) {
	Enter(Stage::Allocating);
	m_binds.clear();
	uint64_t blocks = 0;
	bool     spoiling = false;
	ResidencyBinderRanges ranges {m_residency_trace != 0 && m_residency_trace_events < ResidencyTraceMaxBinderEvents};
	for (const auto& run: command.runs) {
		auto block = run.first;
		auto left  = run.count;
		while (left != 0) {
			if (m_block_slots.contains(block)) {
				block++;
				left--;
				continue;
			}
			if ((m_bound[block / 64].load(std::memory_order_acquire) & (uint64_t {1} << (block % 64))) == 0) {
				block++;
				left--;
				continue;
			}
			uint64_t fresh = 1;
			while (fresh < left && !m_block_slots.contains(block + fresh) &&
			       (m_bound[(block + fresh) / 64].load(std::memory_order_acquire) & (uint64_t {1} << ((block + fresh) % 64))) != 0) {
				fresh++;
			}
			const auto offset = Offset(m_base + (block << m_block_bits));
			const auto window_blocks = (WindowSize - (offset & (WindowSize - 1))) >> m_block_bits;
			const auto segment_blocks = (m_segment_size - OffsetInSegment(offset)) >> m_block_bits;
			const auto room = std::min(window_blocks, segment_blocks);
			auto grant = spoiling ? Grant {} : Allocate(std::min(fresh, room));
			if (grant.count == 0 && !spoiling) grant = Recover(std::min(fresh, room), command);
			if (grant.count == 0) {
				if (Closed()) return;
				spoiling = true;
				Spoil(block, fresh);
				block += fresh;
				left -= fresh;
				continue;
			}
			const auto [chunk, index, count] = grant;
			m_binds.push_back({.segment = SegmentOf(offset),
			                   .bind     = {.resourceOffset = OffsetInSegment(offset),
			                                .size           = uint64_t {count} << m_block_bits,
			                                .memory         = m_chunks[chunk].memory,
			                                .memoryOffset   = uint64_t {index} << m_block_bits}});
			for (uint32_t i = 0; i < count; i++) m_block_slots[block + i] = {chunk, index + i};
			if (!m_chunks[chunk].local) {
				for (uint32_t i = 0; i < count; i++) {
					m_host[(block + i) / 64].fetch_or(uint64_t {1} << ((block + i) % 64), std::memory_order_release);
				}
			}
			ranges.Add(block, count);
			block += count;
			left -= count;
			blocks += count;
		}
	}
	Execute(m_binds, "bind", command.value);
	Enter(Stage::Bookkeeping);
	for (const auto& run: command.runs) {
		for (auto block = run.first; block < run.first + run.count; block++) {
			if ((m_bound[block / 64].load(std::memory_order_relaxed) & (uint64_t {1} << (block % 64))) != 0 &&
			    m_block_slots.contains(block)) {
				m_ready[block / 64].fetch_or(uint64_t {1} << (block % 64), std::memory_order_acq_rel);
			}
		}
	}
	if (command.requested != 0) {
		const auto done = Now();
		const auto waited = done - command.requested;
		m_requests.fetch_add(1, std::memory_order_relaxed);
		m_request_ns.fetch_add(waited, std::memory_order_relaxed);
		auto longest = m_request_longest_ns.load(std::memory_order_relaxed);
		while (waited > longest && !m_request_longest_ns.compare_exchange_weak(longest, waited, std::memory_order_relaxed)) {
		}
		if (blocks != 0 && TakeResidencyBinderEvent()) {
			WriteResidencyBinderEvent(ranges, "bind", m_residency_trace, done, blocks, ",\"duration_ns\":{}", waited);
		}
	}
	m_blocks.fetch_add(blocks, std::memory_order_relaxed);
	Common::FrameProfile::Count(Common::FrameProfile::Counter::MirrorBoundKib, (blocks << m_block_bits) >> 10u);
	MemoryTelemetry::resident.fetch_add(blocks << m_block_bits, std::memory_order_relaxed);
	m_bound_blocks.fetch_add(blocks, std::memory_order_relaxed);
}

void GuestMirror::Unbind(const Command& command) {
	m_binds.clear();
	uint64_t blocks = 0;
	ResidencyBinderRanges ranges {m_residency_trace != 0 && m_residency_trace_events < ResidencyTraceMaxBinderEvents};
	for (const auto& run: command.runs) {
		for (uint64_t done = 0; done < run.count;) {
			const auto offset = Offset(m_base + ((run.first + done) << m_block_bits));
			const auto in_segment = OffsetInSegment(offset);
			const auto count = std::min({run.count - done, (WindowSize - (offset & (WindowSize - 1))) >> m_block_bits,
			                             (m_segment_size - in_segment) >> m_block_bits});
			if (count == 0) {
				EXIT("[kyty-mirror] unbind of block %" PRIu64 " has no room in its mirror segment\n", run.first + done);
			}
			m_binds.push_back({.segment = SegmentOf(offset),
			                   .bind     = {.resourceOffset = in_segment, .size = count << m_block_bits}});
			done += count;
		}
	}
	if (command.after.semaphore) {
		Enter(Stage::AfterTick);
		const vk::SemaphoreWaitInfo wait {
		    .semaphoreCount = 1, .pSemaphores = &command.after.semaphore, .pValues = &command.after.value};
		if (const auto waited = m_graphics.device.waitSemaphores(&wait, UINT64_MAX); waited != vk::Result::eSuccess) {
			GpuBreadcrumbs::ReportDeviceLost(m_graphics, waited, "vkWaitSemaphores", "mirror unbind", command.after.value);
			EXIT("[kyty-mirror] waiting for tick %" PRIu64 " before an unbind failed: %s\n", command.after.value,
			     vk::to_string(waited).c_str());
		}
	}
	Execute(m_binds, "unbind", 0);
	Enter(Stage::Bookkeeping);
	// The sparse unbind has completed, so the slot is free of device bindings. Once no block is requested and no
	// later unbind of the window is still queued, releasing the pin lets a full table move or drop it.
	if (m_unbind_pending) {
		for (const auto& run: command.runs) {
			const auto begin_byte = uint64_t {run.first} << m_block_bits;
			const auto end_byte   = uint64_t {run.first + run.count} << m_block_bits;
			const auto first      = begin_byte >> WindowBits;
			const auto last       = (end_byte - 1) >> WindowBits;
			for (auto window = first; window <= last; ++window) {
				const auto before = m_unbind_pending[window].fetch_sub(1, std::memory_order_acq_rel);
				if (before == 1 && m_windows && !WindowBound(static_cast<uint32_t>(window))) {
					m_windows->Unpin(window << WindowBits);
				}
			}
		}
	}
	for (const auto& run: command.runs) {
		for (auto block = run.first; block < run.first + run.count; block++) {
			const auto found = m_block_slots.find(block);
			if (found == m_block_slots.end()) continue;
			m_host[block / 64].fetch_and(~(uint64_t {1} << (block % 64)), std::memory_order_release);
			Free(found->second);
			m_block_slots.erase(found);
			ranges.Add(block, 1);
			blocks++;
		}
	}
	std::vector<bool> emptied(m_chunks.size(), false);
	const auto        chunk_bytes = std::max<uint64_t>(ChunkBytes >> m_block_bits, 1) << m_block_bits;
	uint64_t          freed       = 0;
	uint64_t          host_freed  = 0;
	for (uint32_t index = 0; index < m_chunks.size(); index++) {
		auto& chunk = m_chunks[index];
		if (chunk.memory && chunk.used == 0) {
			vmaFreeMemory(chunk.allocator, chunk.allocation);
			chunk.charge.Release();
			if (chunk.local) {
				freed += chunk_bytes;
			} else {
				m_spilled_chunks.fetch_sub(1, std::memory_order_relaxed);
				host_freed += chunk_bytes;
			}
			chunk          = {};
			emptied[index] = true;
			m_free_chunks.push_back(index);
			m_chunk_count.fetch_sub(1, std::memory_order_relaxed);
			if (m_current_chunk == index) m_current_chunk = UINT32_MAX;
		}
	}
	std::erase_if(m_free_slots, [&](const Slot& slot) { return emptied[slot.chunk]; });
	std::erase_if(m_spill_slots, [&](const Slot& slot) { return emptied[slot.chunk]; });
	if (freed != 0) m_admission.Freed(freed, static_cast<int64_t>(Now()));
	m_unbound_blocks.fetch_add(blocks, std::memory_order_relaxed);
	Common::FrameProfile::Count(Common::FrameProfile::Counter::MirrorUnboundKib, (blocks << m_block_bits) >> 10u);
	MemoryTelemetry::resident.fetch_sub(blocks << m_block_bits, std::memory_order_relaxed);
	m_bound_blocks.fetch_sub(std::min(blocks, m_bound_blocks.load(std::memory_order_relaxed)), std::memory_order_relaxed);
	if ((blocks != 0 || freed != 0 || host_freed != 0) && TakeResidencyBinderEvent()) {
		WriteResidencyBinderEvent(ranges, "unbind", m_residency_trace, Now(), blocks,
		                         ",\"local_freed_bytes\":{},\"host_freed_bytes\":{}", freed, host_freed);
	}
}

void GuestMirror::Free(Slot slot) {
	m_chunks[slot.chunk].used--;
	m_live_slots--;
	(m_chunks[slot.chunk].local ? m_free_slots : m_spill_slots).push_back(slot);
}

void GuestMirror::Execute(std::vector<SegmentBind>& binds, const char* what, uint64_t signal) {
	const auto device = m_graphics.device;
	const auto calls  = std::max<size_t>((binds.size() + MaxBindsPerCall - 1) / MaxBindsPerCall, 1);
	for (size_t call = 0; call < calls; call++) {
		const auto begin = call * MaxBindsPerCall;
		const auto count = std::min(MaxBindsPerCall, binds.size() - begin);
		const auto label = count == 0 ? std::string("0x0")
		                             : m_segment_count == 1
		                                   ? fmt::format("0x{:x}", binds[begin].bind.resourceOffset)
		                                   : fmt::format("segment {} at 0x{:x}", binds[begin].segment,
		                                                 binds[begin].bind.resourceOffset);
		// Group the slice by buffer so every touched segment goes into the same vkQueueBindSparse, with one fence
		// and one timeline signal as in the single-buffer case.
		std::array<std::vector<vk::SparseMemoryBind>, MaxSegments> grouped;
		for (size_t index = 0; index < count; index++) {
			const auto& entry = binds[begin + index];
			EXIT_IF(entry.segment >= m_segment_count);
			grouped[entry.segment].push_back(entry.bind);
		}
		std::array<vk::SparseBufferMemoryBindInfo, MaxSegments> buffer_binds {};
		uint32_t buffer_bind_count = 0;
		for (uint32_t segment = 0; segment < m_segment_count; segment++) {
			if (grouped[segment].empty()) continue;
			buffer_binds[buffer_bind_count++] = {.buffer = m_buffers[segment],
			                                     .bindCount = static_cast<uint32_t>(grouped[segment].size()),
			                                     .pBinds    = grouped[segment].data()};
		}
		const bool signals = call + 1 == calls && signal != 0;
		vk::TimelineSemaphoreSubmitInfo timeline {.signalSemaphoreValueCount = signals ? 1u : 0u,
		                                          .pSignalSemaphoreValues    = &signal};
		const vk::BindSparseInfo info {.pNext                = &timeline,
		                               .bufferBindCount      = buffer_bind_count,
		                               .pBufferBinds         = buffer_binds.data(),
		                               .signalSemaphoreCount = signals ? 1u : 0u,
		                               .pSignalSemaphores    = &m_semaphore};
		const auto start = Now();
		Enter(Stage::Binding);
		vk::Result result;
		if (m_shared_queue) {
			Common::LockGuard lock(m_graphics.queue_mutex);
			result = m_graphics.sparse_queue.bindSparse(1, &info, m_fence);
		} else {
			result = m_graphics.sparse_queue.bindSparse(1, &info, m_fence);
		}
		const auto called = Now();
		if (result == vk::Result::eSuccess && signals) {
			{
				Common::ScopedLock lock(m_mutex);
				m_bind_queued.store(signal, std::memory_order_release);
			}
			m_changed.notify_all();
		}
		Enter(Stage::Fence);
		if (result == vk::Result::eSuccess) {
			constexpr uint64_t StallNs = 10'000'000'000ull;
			result = device.waitForFences(1, &m_fence, VK_TRUE, StallNs);
			if (result == vk::Result::eTimeout) {
				static std::atomic_flag reported = ATOMIC_FLAG_INIT;
				if (!reported.test_and_set()) {
					std::fprintf(stderr,
					             "[kyty-mirror] a sparse %s of %zu ranges at %s"
					             " has not finished in 10 s (it signals bind %" PRIu64 "): the submissions that wait for it wait too\n",
					             what, count, label.c_str(), signals ? signal : 0);
				}
				result = device.waitForFences(1, &m_fence, VK_TRUE, UINT64_MAX);
			}
		}
		if (result != vk::Result::eSuccess) {
			GpuBreadcrumbs::ReportDeviceLost(m_graphics, result, "sparse bind or fence wait", "mirror", signal);
			EXIT("[kyty-mirror] vkQueueBindSparse (%s of %zu ranges at %s) failed: %s\n", what, count, label.c_str(),
			     vk::to_string(result).c_str());
		}
		(void)device.resetFences(1, &m_fence);
		const auto done = Now();
		if (count == 0) continue;
		m_calls.fetch_add(1, std::memory_order_relaxed);
		m_call_ns.fetch_add(called - start, std::memory_order_relaxed);
		m_done_ns.fetch_add(done - start, std::memory_order_relaxed);
		auto longest = m_longest_ns.load(std::memory_order_relaxed);
		while (done - start > longest &&
		       !m_longest_ns.compare_exchange_weak(longest, done - start, std::memory_order_relaxed)) {
		}
	}
}

GuestMirror::TeardownStats GuestMirror::Teardown() {
	TeardownStats stats {.size = m_size};
	if (m_size == 0) return stats;
	{
		Common::ScopedLock lock(m_mutex);
		if (m_closed.exchange(true, std::memory_order_acq_rel)) return {};
		m_commands.clear();
	}
	m_changed.notify_all();
	if (m_binder.joinable()) {
		m_binder.request_stop();
		m_binder.join();
	}
	for (uint32_t segment = 0; segment < m_segment_count; segment++) {
		g_mirror_buffers.Clear(segment, m_buffers[segment]);
	}
	std::vector<uint64_t> blocks;
	blocks.reserve(m_block_slots.size());
	for (const auto& [block, slot]: m_block_slots) blocks.push_back(block);
	std::sort(blocks.begin(), blocks.end());
	std::vector<SegmentBind> binds;
	for (size_t at = 0; at < blocks.size();) {
		const auto offset = Offset(m_base + (blocks[at] << m_block_bits));
		const auto in_segment = OffsetInSegment(offset);
		const auto room   = std::min((WindowSize - (offset & (WindowSize - 1))) >> m_block_bits,
		                             (m_segment_size - in_segment) >> m_block_bits);
		uint64_t   count  = 1;
		while (at + count < blocks.size() && count < room && blocks[at + count] == blocks[at] + count) count++;
		binds.push_back({.segment = SegmentOf(offset),
		                 .bind     = {.resourceOffset = in_segment, .size = count << m_block_bits}});
		at += count;
	}
	const auto unbind_start = Now();
	std::vector<SegmentBind> slice;
	for (size_t at = 0; at < binds.size(); at += TeardownBindsPerCall) {
		if (at != 0) std::this_thread::sleep_for(std::chrono::nanoseconds(TeardownPauseNs));
		slice.assign(binds.begin() + static_cast<std::ptrdiff_t>(at),
		             binds.begin() + static_cast<std::ptrdiff_t>(std::min(binds.size(), at + TeardownBindsPerCall)));
		const auto call_start = Now();
		Execute(slice, "teardown unbind", 0);
		stats.longest_ns = std::max(stats.longest_ns, Now() - call_start);
		stats.calls++;
	}
	stats.unbind_ns = Now() - unbind_start;
	stats.blocks    = blocks.size();
	m_block_slots.clear();
	m_free_slots.clear();
	m_spill_slots.clear();
	m_free_chunks.clear();
	m_current_chunk = UINT32_MAX;
	const auto free_start = Now();
	for (auto& chunk: m_chunks) {
		if (!chunk.allocation) continue;
		vmaFreeMemory(chunk.allocator, chunk.allocation);
		chunk.charge.Release();
		chunk = {};
		stats.chunks++;
	}
	m_chunks.clear();
	m_chunk_count.store(0, std::memory_order_relaxed);
	m_spilled_chunks.store(0, std::memory_order_relaxed);
	stats.free_ns = Now() - free_start;
	const auto destroy_start = Now();
	StallSnapshot::Unregister(this);
	StallSnapshot::Forget(m_semaphore);
	DestroyBuffers();
	stats.destroy_ns = Now() - destroy_start;
	m_unbound_blocks.fetch_add(stats.blocks, std::memory_order_relaxed);
	return stats;
}

GuestMirror::Stats GuestMirror::Totals() const {
	return {.bound_blocks       = m_bound_blocks.load(std::memory_order_relaxed),
	        .chunks             = m_chunk_count.load(std::memory_order_relaxed),
	        .calls              = m_calls.load(std::memory_order_relaxed),
	        .blocks             = m_blocks.load(std::memory_order_relaxed),
	        .unbound_blocks     = m_unbound_blocks.load(std::memory_order_relaxed),
	        .call_ns            = m_call_ns.load(std::memory_order_relaxed),
	        .done_ns            = m_done_ns.load(std::memory_order_relaxed),
	        .longest_ns         = m_longest_ns.load(std::memory_order_relaxed),
	        .requests           = m_requests.load(std::memory_order_relaxed),
	        .request_ns         = m_request_ns.load(std::memory_order_relaxed),
	        .request_longest_ns = m_request_longest_ns.load(std::memory_order_relaxed),
	        .waits              = m_waits.load(std::memory_order_relaxed),
	        .unbound_reads      = m_unbound_reads.load(std::memory_order_relaxed),
	        .spilled_chunks     = m_spilled_chunks.load(std::memory_order_relaxed),
	        .settles            = m_settles.load(std::memory_order_relaxed),
	        .starvations        = m_starvations.load(std::memory_order_relaxed),
	        .starved_ns         = m_starved_ns.load(std::memory_order_relaxed),
	        .early_unbinds      = m_early_unbinds.load(std::memory_order_relaxed),
	        .spoiled_blocks     = m_spoiled_blocks.load(std::memory_order_relaxed)};
}

GuestMirror::Stats GuestMirror::TakeStats() {
	const auto totals = Totals();
	Stats      delta  = totals;
	delta.calls              = totals.calls - m_taken.calls;
	delta.blocks             = totals.blocks - m_taken.blocks;
	delta.unbound_blocks     = totals.unbound_blocks - m_taken.unbound_blocks;
	delta.call_ns            = totals.call_ns - m_taken.call_ns;
	delta.done_ns            = totals.done_ns - m_taken.done_ns;
	delta.requests           = totals.requests - m_taken.requests;
	delta.request_ns         = totals.request_ns - m_taken.request_ns;
	delta.waits              = totals.waits - m_taken.waits;
	delta.unbound_reads      = totals.unbound_reads - m_taken.unbound_reads;
	delta.settles            = totals.settles - m_taken.settles;
	delta.starvations        = totals.starvations - m_taken.starvations;
	delta.starved_ns         = totals.starved_ns - m_taken.starved_ns;
	delta.early_unbinds      = totals.early_unbinds - m_taken.early_unbinds;
	delta.spoiled_blocks     = totals.spoiled_blocks - m_taken.spoiled_blocks;
	m_taken                  = totals;
	delta.longest_ns         = m_longest_ns.exchange(0, std::memory_order_relaxed);
	delta.request_longest_ns = m_request_longest_ns.exchange(0, std::memory_order_relaxed);
	return delta;
}

void GuestMirror::WriteSnapshot(void* self, std::FILE* file) {
	auto&      mirror = *static_cast<GuestMirror*>(self);
	const auto now    = Now();
	const auto ago    = [now](uint64_t then) { return then == 0 || then > now ? 0.0 : static_cast<double>(now - then) / 1e9; };
	uint64_t   counter = 0;
	const auto read    = mirror.m_graphics.device.getSemaphoreCounterValue(mirror.m_semaphore, &counter);
	std::fprintf(file, "%s\n", mirror.m_description.c_str());
	std::fprintf(file,
	             "binds posted %" PRIu64 ", finished by the binder %" PRIu64 ", the bind semaphore is at %s; %" PRIu64
	             " blocks requested and not posted yet (first %.3f s ago); %" PRIu64 " commands done\n",
	             mirror.m_bind_posted.load(std::memory_order_relaxed), mirror.m_bind_signaled.load(std::memory_order_acquire),
	             read == vk::Result::eSuccess ? std::to_string(counter).c_str() : vk::to_string(read).c_str(),
	             mirror.m_pending_blocks.load(std::memory_order_relaxed),
	             mirror.m_pending_blocks.load(std::memory_order_relaxed) != 0 ? ago(mirror.m_first_pending.load(std::memory_order_relaxed))
	                                                                            : 0.0,
	             mirror.m_commands_done.load(std::memory_order_relaxed));
	static constexpr const char* Stages[] {"idle",
	                                       "allocating the memory of its blocks",
	                                       "in vkQueueBindSparse",
	                                       "waiting for the fence of vkQueueBindSparse",
	                                       "waiting for a tick before an unbind",
	                                       "updating its tables or freeing emptied chunks",
	                                       "waiting for device memory given back"};
	const auto kind  = mirror.m_run_kind.load(std::memory_order_acquire);
	const auto stage = std::min<uint32_t>(mirror.m_run_stage.load(std::memory_order_acquire), std::size(Stages) - 1);
	if (kind == 0) {
		std::fprintf(file, "binder: no command in hand\n");
	} else {
		std::fprintf(file,
		             "binder: %s of %" PRIu64 " blocks in %" PRIu64 " ranges (bind %" PRIu64 "), started %.3f s ago, %s for %.3f s\n",
		             kind == 1 ? "bind" : "unbind", mirror.m_run_blocks.load(std::memory_order_relaxed),
		             mirror.m_run_ranges.load(std::memory_order_relaxed), mirror.m_run_value.load(std::memory_order_relaxed),
		             ago(mirror.m_run_since.load(std::memory_order_relaxed)), Stages[stage],
		             ago(mirror.m_stage_since.load(std::memory_order_relaxed)));
	}
	std::unique_lock<Common::AnnotatedMutex> lock(mirror.m_mutex, std::defer_lock);
	for (int attempt = 0; attempt < 100 && !lock.try_lock(); attempt++) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	if (!lock.owns_lock()) {
		std::fprintf(file, "queued commands: their lock is held, not read\n");
	} else {
		std::fprintf(file, "queued commands: %zu, binder %s\n", mirror.m_commands.size(), mirror.m_busy ? "busy" : "free");
		size_t shown = 0;
		for (const auto& command: mirror.m_commands) {
			if (shown++ == 16) {
				std::fprintf(file, "...\n");
				break;
			}
			uint64_t blocks = 0;
			for (const auto& run: command.runs) blocks += run.count;
			std::fprintf(file, "  %s of %" PRIu64 " blocks in %zu ranges, bind %" PRIu64 ", requested %.3f s ago\n",
			             command.kind == Kind::Bind ? "bind" : "unbind", blocks, command.runs.size(), command.value,
			             ago(command.requested));
		}
		lock.unlock();
	}
	const auto totals = mirror.Totals();
	std::fprintf(file,
	             "totals: %" PRIu64 " blocks bound, %" PRIu64 " chunks, %" PRIu64 " vkQueueBindSparse calls, longest since the last "
	             "summary %.3f ms, %" PRIu64 " submissions waited for a bind, %" PRIu64 " blocks unbound\n",
	             totals.bound_blocks, totals.chunks, totals.calls, static_cast<double>(totals.longest_ns) / 1e6, totals.waits,
	             totals.unbound_blocks);
}

}
