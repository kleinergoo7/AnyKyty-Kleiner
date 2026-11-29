#include "TestVulkanDevice.h"
#include "common/assert.h"
#include "common/emulatorConfig.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "kernel/memory.h"
#include "prx/libkernel/include/Api.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace Libs::Graphics {

struct VramBudgetTestAccess {
	static void SetReportedMemory(GraphicContext& graphics, uint64_t budget, uint64_t usage) {
		graphics.m_memory_override_enabled = true;
		graphics.m_memory_budget_override  = budget;
		graphics.m_memory_usage_override   = usage;
	}

	static uint64_t TextureTrigger(const TextureCache& cache) { return cache.m_trigger_gc_memory; }
	static uint64_t TexturePressure(const TextureCache& cache) { return cache.m_pressure_gc_memory; }
	static uint64_t TextureCritical(const TextureCache& cache) { return cache.m_critical_gc_memory; }
	static uint64_t BufferTrigger(const BufferCache& cache) { return cache.m_trigger_gc_memory; }
	static uint64_t BufferCritical(const BufferCache& cache) { return cache.m_critical_gc_memory; }

	static std::vector<vk::DescriptorPool> PendingDescriptorPools(const DescriptorHeap& heap) {
		std::vector<vk::DescriptorPool> pools;
		for (const auto& [pool, tick]: heap.m_pending_pools) {
			pools.push_back(pool.pool);
		}
		return pools;
	}

	static ImageId CreateImage(TextureCache& cache, const ImageInfo& info) {
		Common::ScopedLock lock {cache.m_lock};
		return cache.InsertImage(info);
	}

	static void Collect(TextureCache& cache, std::chrono::steady_clock::time_point now) {
		cache.CollectAt(now);
	}

	static bool IsImageRegistered(TextureCache& cache, ImageId id) {
		Common::ScopedLock lock {cache.m_lock};
		const auto*        image = cache.m_slot_images.try_get(id);
		return image != nullptr && image->registered;
	}
};

}

namespace {

using namespace Libs::Graphics;

constexpr uint64_t GiB          = 1024ull * 1024 * 1024;
constexpr uint64_t GuestBytes   = 0x20000;
constexpr int      CpuReadWrite = 0x03;
constexpr uint64_t MiB          = 1024ull * 1024;
constexpr uint64_t ProbeBytes   = 64 * MiB;

PFN_vkGetPhysicalDeviceMemoryProperties2KHR g_unwrapped_memory_properties = nullptr;
PFN_vkGetBufferMemoryRequirements2KHR g_get_buffer_requirements2 = nullptr;
PFN_vkCreateBuffer g_create_buffer = nullptr;
PFN_vkAllocateMemory g_allocate_memory = nullptr;
std::atomic<uint32_t> g_main_requests {0};
std::atomic<uint32_t> g_spill_requests {0};
std::atomic<uint32_t> g_main_rejections {0};
std::atomic<uint32_t> g_spill_rejections {0};
std::atomic<uint32_t> g_dedicated_requests {0};
std::atomic<uint32_t> g_main_allocations {0};
std::atomic<bool> g_reject_all_main {false};
std::atomic<bool> g_reject_all_spill {false};
std::atomic<bool> g_reject_first_spill {true};

void VKAPI_CALL RequireDedicatedBufferMemory(VkDevice device,
                                              const VkBufferMemoryRequirementsInfo2* info,
                                              VkMemoryRequirements2* requirements) {
	g_get_buffer_requirements2(device, info, requirements);
	for (auto* next = reinterpret_cast<VkBaseOutStructure*>(requirements->pNext); next != nullptr;
	     next = next->pNext) {
		if (next->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS) {
			auto* dedicated = reinterpret_cast<VkMemoryDedicatedRequirements*>(next);
			dedicated->requiresDedicatedAllocation = VK_TRUE;
			g_dedicated_requests.fetch_add(1, std::memory_order_relaxed);
		}
	}
}

VkResult VKAPI_CALL CreateMainBuffer(VkDevice device, const VkBufferCreateInfo* info,
                                     const VkAllocationCallbacks* callbacks, VkBuffer* buffer) {
	g_main_requests.fetch_add(1, std::memory_order_relaxed);
	return g_create_buffer(device, info, callbacks, buffer);
}

VkResult VKAPI_CALL CreateSpillBuffer(VkDevice device, const VkBufferCreateInfo* info,
                                      const VkAllocationCallbacks* callbacks, VkBuffer* buffer) {
	g_spill_requests.fetch_add(1, std::memory_order_relaxed);
	return g_create_buffer(device, info, callbacks, buffer);
}

VkResult VKAPI_CALL AllocateMainMemory(VkDevice device, const VkMemoryAllocateInfo* info,
                                       const VkAllocationCallbacks* callbacks, VkDeviceMemory* memory) {
	if (g_reject_all_main.load(std::memory_order_relaxed) ||
	    g_main_requests.load(std::memory_order_relaxed) == 1) {
		g_main_rejections.fetch_add(1, std::memory_order_relaxed);
		return VK_ERROR_OUT_OF_DEVICE_MEMORY;
	}
	return g_allocate_memory(device, info, callbacks, memory);
}

VkResult VKAPI_CALL CountMainMemory(VkDevice device, const VkMemoryAllocateInfo* info,
                                    const VkAllocationCallbacks* callbacks, VkDeviceMemory* memory) {
	g_main_allocations.fetch_add(1, std::memory_order_relaxed);
	if (g_reject_all_main.load(std::memory_order_relaxed)) {
		g_main_rejections.fetch_add(1, std::memory_order_relaxed);
		return VK_ERROR_OUT_OF_DEVICE_MEMORY;
	}
	return g_allocate_memory(device, info, callbacks, memory);
}

VkResult VKAPI_CALL AllocateSpillMemory(VkDevice device, const VkMemoryAllocateInfo* info,
                                        const VkAllocationCallbacks* callbacks, VkDeviceMemory* memory) {
	if (g_reject_all_spill.load(std::memory_order_relaxed) ||
	    (g_reject_first_spill.load(std::memory_order_relaxed) &&
	     g_spill_requests.load(std::memory_order_relaxed) == 1)) {
		g_spill_rejections.fetch_add(1, std::memory_order_relaxed);
		return VK_ERROR_OUT_OF_DEVICE_MEMORY;
	}
	return g_allocate_memory(device, info, callbacks, memory);
}

void PrintDriverHeapUsage(VkPhysicalDevice physical, const char* point) {
	VkPhysicalDeviceMemoryBudgetPropertiesEXT budget {
	    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
	VkPhysicalDeviceMemoryProperties2 properties {
	    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget};
	g_unwrapped_memory_properties(physical, &properties);
	for (uint32_t heap = 0; heap < properties.memoryProperties.memoryHeapCount; ++heap) {
		const auto flags = properties.memoryProperties.memoryHeaps[heap].flags;
		std::fprintf(stderr, "spill retry %s: driver heap %u%s usage=%" PRIu64 " budget=%" PRIu64 "\n",
		             point, heap, (flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? " device-local" : " host",
		             static_cast<uint64_t>(budget.heapUsage[heap]),
		             static_cast<uint64_t>(budget.heapBudget[heap]));
	}
}

void VKAPI_CALL ReportTinyDeviceLocalBudget(VkPhysicalDevice physical,
                                            VkPhysicalDeviceMemoryProperties2* properties) {
	g_unwrapped_memory_properties(physical, properties);
	for (auto* next = reinterpret_cast<VkBaseOutStructure*>(properties->pNext); next != nullptr;
	     next = next->pNext) {
		if (next->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) continue;
		auto* budget = reinterpret_cast<VkPhysicalDeviceMemoryBudgetPropertiesEXT*>(next);
		for (uint32_t heap = 0; heap < properties->memoryProperties.memoryHeapCount; heap++) {
			if (properties->memoryProperties.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
				budget->heapBudget[heap] = MiB;
				budget->heapUsage[heap]  = 0;
			}
		}
	}
}

struct FaultAllocators {
	VmaAllocator main  = nullptr;
	VmaAllocator spill = nullptr;

	void Destroy() {
		if (spill != nullptr) {
			vmaDestroyAllocator(spill);
			spill = nullptr;
		}
		if (main != nullptr) {
			vmaDestroyAllocator(main);
			main = nullptr;
		}
	}

	~FaultAllocators() { Destroy(); }
};

uint64_t AllocationCount(VmaAllocator allocator, uint32_t heap_count) {
	std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets {};
	vmaGetHeapBudgets(allocator, budgets.data());
	uint64_t count = 0;
	for (uint32_t heap = 0; heap < heap_count; ++heap) {
		count += budgets[heap].statistics.allocationCount;
	}
	return count;
}

const char* CheckDescriptorPoolRetirement(GraphicContext& graphics) {
	MasterSemaphore timeline(graphics);
	DescriptorHeap heap(graphics, timeline);
	const vk::DescriptorSetLayoutBinding binding {0, vk::DescriptorType::eStorageBuffer, 1,
	                                               vk::ShaderStageFlagBits::eCompute};
	vk::DescriptorSetLayoutCreateInfo create {};
	create.bindingCount = 1;
	create.pBindings = &binding;
	vk::DescriptorSetLayout layout;
	if (graphics.device.createDescriptorSetLayout(&create, nullptr, &layout) != vk::Result::eSuccess) {
		return "could not create the test descriptor layout";
	}
	DescriptorHeap::RegisterLayout(layout, std::span {&binding, 1});
	constexpr uint32_t SetsPerPool = 1024;
	for (uint32_t i = 0; i < 3 * SetsPerPool + 1; i++) {
		(void)heap.Commit(layout);
	}
	const auto first = timeline.NextTick();
	for (uint32_t i = 0; i < SetsPerPool; i++) {
		(void)heap.Commit(layout);
	}
	const auto last = timeline.NextTick();
	const auto pending = VramBudgetTestAccess::PendingDescriptorPools(heap);
	heap.TrimCompletedPools();
	const auto in_flight = VramBudgetTestAccess::PendingDescriptorPools(heap);

	vk::SemaphoreSignalInfo signal {};
	signal.semaphore = timeline.Handle();
	signal.value = first;
	EXIT_IF(graphics.device.signalSemaphore(&signal) != vk::Result::eSuccess);
	heap.TrimCompletedPools();
	const auto partial = VramBudgetTestAccess::PendingDescriptorPools(heap);

	signal.value = last;
	EXIT_IF(graphics.device.signalSemaphore(&signal) != vk::Result::eSuccess);
	heap.TrimCompletedPools();
	const auto ready = VramBudgetTestAccess::PendingDescriptorPools(heap);
	graphics.device.destroyDescriptorSetLayout(layout, nullptr);

	if (pending.size() != 4 || in_flight != pending) {
		return "descriptor trimming did not preserve pools awaiting GPU completion";
	}
	if (partial.size() != 2 || partial[0] != pending[2] || partial[1] != pending[3] ||
	    ready.size() != 1 || ready[0] != pending[3]) {
		return "descriptor trimming failed to retain one completed pool and all pending pools";
	}
	return nullptr;
}

const char* CheckVramBudget(GraphicContext& graphics, TextureCache& textures, BufferCache& buffers) {
	if (const auto* failure = CheckDescriptorPoolRetirement(graphics)) {
		return failure;
	}
	graphics.AdvanceFrame(1);
	const auto tex_trigger_large  = VramBudgetTestAccess::TextureTrigger(textures);
	const auto tex_pressure_large = VramBudgetTestAccess::TexturePressure(textures);
	const auto tex_critical_large = VramBudgetTestAccess::TextureCritical(textures);
	const auto buf_trigger_large  = VramBudgetTestAccess::BufferTrigger(buffers);
	const auto buf_critical_large = VramBudgetTestAccess::BufferCritical(buffers);

	VramBudgetTestAccess::SetReportedMemory(graphics, 6 * GiB, 0);
	textures.RunGarbageCollector();
	buffers.RunGarbageCollector();

	const auto tex_trigger_small  = VramBudgetTestAccess::TextureTrigger(textures);
	const auto tex_pressure_small = VramBudgetTestAccess::TexturePressure(textures);
	const auto tex_critical_small = VramBudgetTestAccess::TextureCritical(textures);
	const auto buf_trigger_small  = VramBudgetTestAccess::BufferTrigger(buffers);
	const auto buf_critical_small = VramBudgetTestAccess::BufferCritical(buffers);

	if (tex_trigger_small >= tex_trigger_large || tex_pressure_small >= tex_pressure_large ||
	    tex_critical_small >= tex_critical_large) {
		return "texture cache GC did not refresh thresholds when reported budget decreased";
	}
	if (tex_trigger_small != 0) {
		return "texture cache trigger threshold was non-zero at <= 8 GiB budget";
	}
	if (buf_trigger_small >= buf_trigger_large || buf_critical_small >= buf_critical_large) {
		return "buffer cache GC did not refresh thresholds when reported budget decreased";
	}

	vk::ImageCreateInfo recycle_info {};
	recycle_info.imageType     = vk::ImageType::e2D;
	recycle_info.format        = vk::Format::eR8G8B8A8Unorm;
	recycle_info.extent        = vk::Extent3D {64, 64, 1};
	recycle_info.mipLevels     = 1;
	recycle_info.arrayLayers   = 1;
	recycle_info.samples       = vk::SampleCountFlagBits::e1;
	recycle_info.tiling        = vk::ImageTiling::eOptimal;
	recycle_info.usage         = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled;
	recycle_info.sharingMode   = vk::SharingMode::eExclusive;
	recycle_info.initialLayout = vk::ImageLayout::eUndefined;

	VulkanImage recycled_image {};
	if (!graphics.CreateImage(recycle_info, recycled_image)) {
		return "could not create recyclable image for recycle pool check";
	}
	graphics.DeleteImage(recycled_image);
	if (graphics.RecycledImageCount() == 0) {
		return "deleted recyclable image did not enter the recycle pool";
	}

	VramBudgetTestAccess::SetReportedMemory(graphics, 6 * GiB, 6 * GiB);
	textures.RunGarbageCollector();
	if (graphics.RecycledImageCount() != 0) {
		return "pressure GC pass did not drain the recycled image pool";
	}
	return nullptr;
}

const char* CheckGuestEviction(GraphicContext& graphics, TextureCache& textures, uint64_t address) {
	ImageInfo info;
	info.data.address = address;
	info.pixel_format = vk::Format::eR8G8B8A8Unorm;
	info.guest_format = Prospero::BufferFormat::k8_8_8_8UNorm;
	info.extent       = vk::Extent3D {64, 64, 1};
	info.pitch        = 64;
	info.UpdateSize();

	auto now = std::chrono::steady_clock::time_point {};
	const auto check_age = [&](uint64_t usage, unsigned idle_passes) -> const char* {
		VramBudgetTestAccess::SetReportedMemory(graphics, 6 * GiB, usage);
		const auto id = VramBudgetTestAccess::CreateImage(textures, info);
		if (!VramBudgetTestAccess::IsImageRegistered(textures, id)) {
			return "test image was not registered";
		}
		for (unsigned pass = 0; pass < idle_passes; ++pass) {
			now += std::chrono::milliseconds(1);
			VramBudgetTestAccess::Collect(textures, now);
		}
		if (!VramBudgetTestAccess::IsImageRegistered(textures, id)) {
			return "texture was evicted before the idle age for its pressure band";
		}
		now += std::chrono::milliseconds(1);
		VramBudgetTestAccess::Collect(textures, now);
		if (VramBudgetTestAccess::IsImageRegistered(textures, id)) {
			return "texture was retained at the idle age for its pressure band";
		}
		return nullptr;
	};
	if (const auto* failure = check_age(3 * GiB, 80)) {
		return failure;
	}
	return check_age(6 * GiB, 160);
}

const char* CheckBudgetLimitAndSpill(GraphicContext& graphics, bool expect_spill, bool& skipped) {
	skipped = false;
	if (graphics.physical_device_properties.deviceType != vk::PhysicalDeviceType::eDiscreteGpu ||
	    graphics.spill_allocator == nullptr) {
		skipped = expect_spill;
		return nullptr;
	}
	constexpr uint64_t LargeHeap = 4ull << 30u;
	bool               has_large = false;
	for (uint32_t heap = 0; heap < graphics.physical_device_memory_properties.memoryHeapCount; ++heap) {
		const auto& info = graphics.physical_device_memory_properties.memoryHeaps[heap];
		if ((info.flags & vk::MemoryHeapFlagBits::eDeviceLocal) && info.size >= LargeHeap) {
			has_large = true;
		}
	}
	if (!has_large) {
		skipped = expect_spill;
		return nullptr;
	}
	constexpr uint64_t MiB = 1024ull * 1024;
	if (!expect_spill) {
		std::array<GraphicContext::HeapUsage, VK_MAX_MEMORY_HEAPS> heaps {};
		const auto count = graphics.GetHeapUsage(heaps);
		uint64_t   cap   = 0;
		for (uint32_t heap = 0; heap < count; ++heap) {
			if (heaps[heap].device_local) {
				const uint64_t size = graphics.physical_device_memory_properties.memoryHeaps[heap].size;
				const uint64_t reserve = size >= LargeHeap ? std::min<uint64_t>(3072ull << 20u, size / 4) : 0;
				cap += std::min<uint64_t>(heaps[heap].budget, size - reserve);
			}
		}
		if (cap != 0 && graphics.GetTotalMemoryBudget() < cap) {
			return "GetTotalMemoryBudget subtracted the eighth reserve on top of the heap limit";
		}
		return nullptr;
	}
	if (graphics.GetTotalMemoryBudget() > MiB) {
		return "KYTY_MEMORY_BUDGET_MB=1 did not cap GetTotalMemoryBudget to 1 MiB";
	}
	std::array<GraphicContext::HeapUsage, VK_MAX_MEMORY_HEAPS> before {};
	const auto count = graphics.GetHeapUsage(before);
	uint32_t   before_host_allocs = 0;
	for (uint32_t heap = 0; heap < count; ++heap) {
		if (!before[heap].device_local) {
			before_host_allocs += before[heap].allocations;
		}
	}
	{
		RenderContext renderer(graphics);
		Buffer        spilled(graphics, renderer.GetCommandScheduler(), MemoryUsage::DeviceLocal, 0, AllFlags,
		                      2 * MiB);
		if (spilled.IsDeviceLocal()) {
			return "2 MiB DeviceLocal buffer did not spill past the 1 MiB heap cap";
		}
		std::array<GraphicContext::HeapUsage, VK_MAX_MEMORY_HEAPS> after {};
		const auto after_count = graphics.GetHeapUsage(after);
		uint32_t after_host_allocs = 0;
		for (uint32_t heap = 0; heap < after_count; ++heap) {
			if (!after[heap].device_local) {
				after_host_allocs += after[heap].allocations;
			}
		}
		if (after_host_allocs <= before_host_allocs) {
			return "GetHeapUsage did not include spilled host-heap allocation";
		}
	}
	return nullptr;
}

const char* CheckBudgetedBufferRetry(GraphicContext& graphics, bool spill_available,
                                     bool zero_host_types, bool& skipped) {
	skipped = false;
	const auto host_types = graphics.NonDeviceLocalMemoryTypes();
	if (spill_available && host_types == 0) {
		skipped = true;
		return nullptr;
	}
	if (spill_available) {
		vk::BufferCreateInfo probe_info {};
		probe_info.size  = ProbeBytes;
		probe_info.usage = AllFlags;
		vk::Buffer probe = nullptr;
		if (graphics.device.createBuffer(&probe_info, nullptr, &probe) != vk::Result::eSuccess) {
			return "could not create the buffer memory type probe";
		}
		const auto requirements = graphics.device.getBufferMemoryRequirements(probe);
		graphics.device.destroyBuffer(probe);
		if ((requirements.memoryTypeBits & host_types) == 0) {
			skipped = true;
			return nullptr;
		}
	}
	g_unwrapped_memory_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2KHR>(
	    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceMemoryProperties2);
	g_get_buffer_requirements2 = reinterpret_cast<PFN_vkGetBufferMemoryRequirements2KHR>(
	    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetBufferMemoryRequirements2);
	g_create_buffer = VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateBuffer;
	g_allocate_memory = VULKAN_HPP_DEFAULT_DISPATCHER.vkAllocateMemory;
	if ((spill_available && g_unwrapped_memory_properties == nullptr) || g_create_buffer == nullptr ||
	    g_allocate_memory == nullptr || (!spill_available && g_get_buffer_requirements2 == nullptr)) {
		return "Vulkan allocation or memory properties query unavailable";
	}
	g_main_requests.store(0, std::memory_order_relaxed);
	g_spill_requests.store(0, std::memory_order_relaxed);
	g_main_rejections.store(0, std::memory_order_relaxed);
	g_spill_rejections.store(0, std::memory_order_relaxed);
	g_dedicated_requests.store(0, std::memory_order_relaxed);
	g_reject_all_main.store(zero_host_types, std::memory_order_relaxed);
	g_reject_first_spill.store(!zero_host_types, std::memory_order_relaxed);
	VmaVulkanFunctions functions {};
	functions.vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr;
	functions.vkGetDeviceProcAddr   = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
	VmaVulkanFunctions main_functions = functions;
	main_functions.vkCreateBuffer = &CreateMainBuffer;
	main_functions.vkAllocateMemory = &AllocateMainMemory;
	if (!spill_available) {
		main_functions.vkGetBufferMemoryRequirements2KHR = &RequireDedicatedBufferMemory;
	}
	VmaVulkanFunctions spill_functions = functions;
	spill_functions.vkCreateBuffer = &CreateSpillBuffer;
	spill_functions.vkAllocateMemory = &AllocateSpillMemory;
	VmaAllocatorCreateInfo create {};
	create.instance         = graphics.instance;
	create.physicalDevice   = graphics.physical_device;
	create.device           = graphics.device;
	create.pVulkanFunctions = &main_functions;
	create.vulkanApiVersion = VULKAN_TARGET_API_VERSION;
	create.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
	if (spill_available) {
		create.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
	}
	create.preferredLargeHeapBlockSize = 64 * MiB;
	std::array<VkDeviceSize, VK_MAX_MEMORY_HEAPS> heap_limits {};
	if (!spill_available) {
		heap_limits.fill(72 * MiB);
		create.pHeapSizeLimit = heap_limits.data();
	}
	FaultAllocators allocators;
	if (vmaCreateAllocator(&create, &allocators.main) != VK_SUCCESS) {
		return "could not create the test main allocator";
	}
	if (spill_available) {
		create.pVulkanFunctions = &spill_functions;
		if (vmaCreateAllocator(&create, &allocators.spill) != VK_SUCCESS) {
			return "could not create the test spill allocator";
		}
	}
	GraphicContext fixture;
	fixture.instance                          = graphics.instance;
	fixture.physical_device                   = graphics.physical_device;
	fixture.physical_device_properties        = graphics.physical_device_properties;
	fixture.physical_device_memory_properties = graphics.physical_device_memory_properties;
	fixture.device                            = graphics.device;
	fixture.allocator                         = allocators.main;
	fixture.spill_allocator                   = allocators.spill;
	fixture.memory_budget_ext_enabled         = spill_available;
	fixture.queue_family                      = graphics.queue_family;
	if (zero_host_types) {
		for (uint32_t heap = 0; heap < fixture.physical_device_memory_properties.memoryHeapCount; ++heap) {
			fixture.physical_device_memory_properties.memoryHeaps[heap].flags |=
			    vk::MemoryHeapFlagBits::eDeviceLocal;
		}
		if (fixture.NonDeviceLocalMemoryTypes() != 0) {
			return "could not mask the non-device-local memory types";
		}
	}
	RenderContext renderer(graphics);
	if (spill_available) {
		PrintDriverHeapUsage(graphics.physical_device, "before");
	}
	const char* failure = nullptr;
	{
		Buffer buffer(fixture, renderer.GetCommandScheduler(), MemoryUsage::DeviceLocal, 0, AllFlags,
		              ProbeBytes);
		if (spill_available) {
			PrintDriverHeapUsage(graphics.physical_device, "while allocated");
		}
		const auto heap_count = graphics.physical_device_memory_properties.memoryHeapCount;
		const auto main_count  = AllocationCount(allocators.main, heap_count);
		const auto spill_count = spill_available ? AllocationCount(allocators.spill, heap_count) : 0;
		std::fprintf(stderr, "spill retry allocation: main=%" PRIu64 " spill=%" PRIu64 " device-local=%u\n",
		             main_count, spill_count, static_cast<unsigned>(buffer.IsDeviceLocal()));
		std::fprintf(stderr, "spill retry synthetic OOM: main calls=%u rejected=%u spill calls=%u rejected=%u\n",
		             g_main_requests.load(std::memory_order_relaxed),
		             g_main_rejections.load(std::memory_order_relaxed),
		             g_spill_requests.load(std::memory_order_relaxed),
		             g_spill_rejections.load(std::memory_order_relaxed));
		std::fprintf(stderr, "spill retry dedicated requirements: %u\n",
		             g_dedicated_requests.load(std::memory_order_relaxed));
		if (zero_host_types) {
			if (main_count != 0 || spill_count != 1 || buffer.IsDeviceLocal() ||
			    g_main_requests.load(std::memory_order_relaxed) != 2 ||
			    g_main_rejections.load(std::memory_order_relaxed) < 2 ||
			    g_spill_requests.load(std::memory_order_relaxed) != 1 ||
			    g_spill_rejections.load(std::memory_order_relaxed) != 0) {
				failure = "zero-host-type fallback did not reach the spill allocator";
			}
		} else if (spill_available) {
			if (main_count != 0 || spill_count != 1 || buffer.IsDeviceLocal() ||
			    g_main_rejections.load(std::memory_order_relaxed) == 0 ||
			    g_spill_rejections.load(std::memory_order_relaxed) == 0) {
				failure = "budget retry used the main allocator or device-local memory";
			}
		} else if (main_count != 1 || spill_count != 0 ||
		           g_main_requests.load(std::memory_order_relaxed) != 2 ||
		           g_main_rejections.load(std::memory_order_relaxed) != 0 ||
		           g_dedicated_requests.load(std::memory_order_relaxed) != 2 ||
		           g_spill_requests.load(std::memory_order_relaxed) != 0) {
			failure = "unbudgeted retry did not clear the main allocator budget limit";
		}
	}
	allocators.Destroy();
	if (spill_available) {
		PrintDriverHeapUsage(graphics.physical_device, "after");
	}
	return failure;
}

const char* CheckReportedBufferBudgetSpill(GraphicContext& graphics) {
	g_unwrapped_memory_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2KHR>(
	    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceMemoryProperties2);
	g_create_buffer = VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateBuffer;
	g_allocate_memory = VULKAN_HPP_DEFAULT_DISPATCHER.vkAllocateMemory;
	if (g_unwrapped_memory_properties == nullptr || g_create_buffer == nullptr ||
	    g_allocate_memory == nullptr) {
		return "Vulkan memory budget or allocation query unavailable";
	}
	VmaVulkanFunctions functions {};
	functions.vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr;
	functions.vkGetDeviceProcAddr   = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
	functions.vkGetPhysicalDeviceMemoryProperties2KHR = &ReportTinyDeviceLocalBudget;
	VmaVulkanFunctions main_functions = functions;
	main_functions.vkCreateBuffer = &CreateMainBuffer;
	main_functions.vkAllocateMemory = &CountMainMemory;
	VmaVulkanFunctions spill_functions = functions;
	spill_functions.vkCreateBuffer = &CreateSpillBuffer;
	spill_functions.vkAllocateMemory = &AllocateSpillMemory;
	VmaAllocatorCreateInfo create {};
	create.instance         = graphics.instance;
	create.physicalDevice   = graphics.physical_device;
	create.device           = graphics.device;
	create.pVulkanFunctions = &main_functions;
	create.vulkanApiVersion = VULKAN_TARGET_API_VERSION;
	create.flags            = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT |
	                          VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
	create.preferredLargeHeapBlockSize = ProbeBytes;
	FaultAllocators allocators;
	if (vmaCreateAllocator(&create, &allocators.main) != VK_SUCCESS) {
		return "could not create the reported-budget test allocators";
	}
	create.pVulkanFunctions = &spill_functions;
	if (vmaCreateAllocator(&create, &allocators.spill) != VK_SUCCESS) {
		return "could not create the reported-budget test allocators";
	}
	std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets {};
	vmaGetHeapBudgets(allocators.main, budgets.data());
	bool tiny_budget = false;
	for (uint32_t heap = 0; heap < graphics.physical_device_memory_properties.memoryHeapCount; heap++) {
		if (graphics.physical_device_memory_properties.memoryHeaps[heap].flags &
		    vk::MemoryHeapFlagBits::eDeviceLocal) {
			tiny_budget |= budgets[heap].budget == MiB;
		}
	}
	if (!tiny_budget) {
		return "synthetic 1 MiB device-local budget was not reported by VMA";
	}
	GraphicContext fixture;
	fixture.instance                          = graphics.instance;
	fixture.physical_device                   = graphics.physical_device;
	fixture.physical_device_properties        = graphics.physical_device_properties;
	fixture.physical_device_memory_properties = graphics.physical_device_memory_properties;
	fixture.device                            = graphics.device;
	fixture.allocator                         = allocators.main;
	fixture.spill_allocator                   = allocators.spill;
	fixture.memory_budget_ext_enabled         = true;
	fixture.queue_family                      = graphics.queue_family;
	const char* failure = nullptr;
	g_reject_all_main.store(false, std::memory_order_relaxed);
	g_reject_all_spill.store(false, std::memory_order_relaxed);
	g_reject_first_spill.store(false, std::memory_order_relaxed);
	g_main_requests.store(0, std::memory_order_relaxed);
	g_main_allocations.store(0, std::memory_order_relaxed);
	g_spill_requests.store(0, std::memory_order_relaxed);
	{
		RenderContext renderer(graphics);
		Buffer buffer(fixture, renderer.GetCommandScheduler(), MemoryUsage::DeviceLocal, 0, AllFlags,
		              ProbeBytes);
		const auto heap_count = graphics.physical_device_memory_properties.memoryHeapCount;
		const auto main_count = AllocationCount(allocators.main, heap_count);
		const auto spill_count = AllocationCount(allocators.spill, heap_count);
		std::fprintf(stderr, "reported-budget buffer: main creates=%u allocations=%u live=%" PRIu64
		                     " spill live=%" PRIu64 " device-local=%u\n",
		             g_main_requests.load(std::memory_order_relaxed),
		             g_main_allocations.load(std::memory_order_relaxed), main_count, spill_count,
		             static_cast<unsigned>(buffer.IsDeviceLocal()));
		if (buffer.IsDeviceLocal() || main_count != 0 || spill_count != 1 ||
		    g_main_requests.load(std::memory_order_relaxed) != 0 ||
		    g_main_allocations.load(std::memory_order_relaxed) != 0) {
			failure = "64 MiB DeviceLocal buffer allocated main memory before the 1 MiB budget spill";
		}
	}
	allocators.Destroy();
	if (failure != nullptr) {
		return failure;
	}
	create.pVulkanFunctions = &main_functions;
	if (vmaCreateAllocator(&create, &allocators.main) != VK_SUCCESS) {
		return "could not create the failed-spill main allocator";
	}
	create.pVulkanFunctions = &spill_functions;
	if (vmaCreateAllocator(&create, &allocators.spill) != VK_SUCCESS) {
		return "could not create the failed-spill spill allocator";
	}
	fixture.allocator       = allocators.main;
	fixture.spill_allocator = allocators.spill;
	g_reject_all_main.store(true, std::memory_order_relaxed);
	g_reject_all_spill.store(true, std::memory_order_relaxed);
	g_main_requests.store(0, std::memory_order_relaxed);
	g_main_allocations.store(0, std::memory_order_relaxed);
	g_spill_requests.store(0, std::memory_order_relaxed);
	g_spill_rejections.store(0, std::memory_order_relaxed);
	bool refused = false;
	try {
		RenderContext renderer(graphics);
		const Common::SoftExitScope soft;
		Buffer buffer(fixture, renderer.GetCommandScheduler(), MemoryUsage::DeviceLocal, 0, AllFlags,
		              ProbeBytes);
	} catch (const Common::SoftExitError&) {
		refused = true;
	}
	g_reject_all_main.store(false, std::memory_order_relaxed);
	g_reject_all_spill.store(false, std::memory_order_relaxed);
	std::fprintf(stderr, "reported-budget failed spill: main creates=%u allocations=%u spill creates=%u "
	                     "rejections=%u refused=%u\n",
	             g_main_requests.load(std::memory_order_relaxed),
	             g_main_allocations.load(std::memory_order_relaxed),
	             g_spill_requests.load(std::memory_order_relaxed),
	             g_spill_rejections.load(std::memory_order_relaxed), static_cast<unsigned>(refused));
	if (!refused || g_main_requests.load(std::memory_order_relaxed) != 1 ||
	    g_spill_requests.load(std::memory_order_relaxed) != 2 ||
	    g_spill_rejections.load(std::memory_order_relaxed) == 0 ||
	    AllocationCount(allocators.main, graphics.physical_device_memory_properties.memoryHeapCount) != 0 ||
	    AllocationCount(allocators.spill, graphics.physical_device_memory_properties.memoryHeapCount) != 0) {
		failure = "failed pre-spill retried the main allocator without its budget limit";
	}
	allocators.Destroy();
	return failure;
}

const char* CheckVramCase(GraphicContext& graphics, uint64_t address) {
	VramBudgetTestAccess::SetReportedMemory(graphics, (address == 0 ? 16 : 6) * GiB, 0);

	RenderContext    renderer(graphics);
	CommandProcessor producer(renderer, 0);
	producer.Reset();
	auto& scheduler = renderer.GetCommandScheduler();
	auto& textures  = renderer.GetTextureCache();
	scheduler.Begin(producer.GetCtx(), producer.GetUcfg(), producer.GetShCtx());

	const auto* failure = address == 0 ? CheckVramBudget(graphics, textures, renderer.GetBufferCache())
	                                  : CheckGuestEviction(graphics, textures, address);
	const auto last = scheduler.CurrentTick();
	scheduler.Wait(last);
	scheduler.WaitPriorityOperations(last);
	return failure;
}

}

extern "C" int RunKytyVramBudgetTest(int mode) {
	const char* name = mode == 1 ? "kyty_shim_vram_budget_guest_eviction"
	                 : mode == 2 ? "kyty_shim_vram_budget_spill"
	                 : mode == 3 ? "kyty_shim_vram_budget_spill_retry"
	                 : mode == 4 ? "kyty_shim_vram_budget_no_spill_retry"
	                 : mode == 5 ? "kyty_shim_vram_budget_zero_host_types"
	                             : "kyty_shim_vram_budget";
	Common::InitializeThreads();
	Config::Initialize();
	Config::Load(Config::ConfigOptions {});
	KytyShimTests::TestVulkanDevice gpu;
	const bool required = std::getenv("ANYPS5_REQUIRE_VULKAN") != nullptr;
	if (const auto* unavailable = gpu.Initialize(false, false, mode == 3 || mode == 5)) {
		std::fprintf(stderr, "%s: %s, no usable Vulkan device (%s)\n",
		             name, required && mode != 3 && mode != 5 ? "FAILED" : "skipped", unavailable);
		return required && mode != 3 && mode != 5 ? 1 : 77;
	}
	if (!gpu.graphics.CreateAllocator()) {
		if (mode == 2) {
			std::fprintf(stderr, "%s: %s, could not create the spill-test allocator\n",
			             name, required ? "FAILED" : "skipped");
			return required ? 1 : 77;
		}
		std::fprintf(stderr, "%s: FAILED: could not create the allocator\n", name);
		return 1;
	}
	if (mode == 3 || mode == 4 || mode == 5) {
		bool skipped = false;
		const char* failure = CheckBudgetedBufferRetry(gpu.graphics, mode != 4, mode == 5, skipped);
		if (failure == nullptr && !skipped && mode == 3) {
			failure = CheckReportedBufferBudgetSpill(gpu.graphics);
		}
		if (failure != nullptr) {
			std::fprintf(stderr, "%s: FAILED: %s\n", name, failure);
			return 1;
		}
		if (skipped) {
			std::fprintf(stderr, "%s: skipped, no compatible non-device-local buffer memory type\n", name);
			return 77;
		}
		std::printf("%s: ok\n", name);
		return 0;
	}
	if (mode != 1) {
		bool skipped = false;
		if (const auto* failure = CheckBudgetLimitAndSpill(gpu.graphics, mode == 2, skipped)) {
			std::fprintf(stderr, "%s: FAILED: %s\n", name, failure);
			return 1;
		}
		if (skipped) {
			std::fprintf(stderr, "%s: skipped, the device reports no supported spill path "
			                     "(requires a discrete GPU, spill allocator, and 4 GiB device-local heap)\n", name);
			return 77;
		}
		if (mode == 2) {
			std::printf("%s: ok\n", name);
			return 0;
		}
	}

	uint64_t address = 0;
	if (mode == 1) {
		void* guest = nullptr;
		if (sceKernelMapFlexibleMemory(&guest, GuestBytes, CpuReadWrite, 0) != 0 || guest == nullptr) {
			std::fprintf(stderr, "%s: FAILED: could not map guest backing\n", name);
			return 1;
		}
		address = reinterpret_cast<uint64_t>(guest);
	}
	const bool invalid_range = mode == 1 && !GuestRange {address, GuestBytes}.Valid();
	const char* failure = invalid_range ? nullptr : CheckVramCase(gpu.graphics, address);
	if (mode == 1 && sceKernelMunmap(address, GuestBytes) != 0) {
		std::fprintf(stderr, "%s: FAILED: could not unmap guest backing\n", name);
		return 1;
	}
	if (invalid_range) {
		std::fprintf(stderr, "%s: skipped, guest range 0x%llx is outside Kyty bounds\n",
		             name, static_cast<unsigned long long>(address));
		return 77;
	}
	if (failure != nullptr) {
		std::fprintf(stderr, "%s: FAILED: %s\n", name, failure);
		return 1;
	}
	std::printf("%s: ok\n", name);
	return 0;
}
