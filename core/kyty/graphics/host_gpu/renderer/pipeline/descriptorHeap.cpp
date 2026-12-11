#include "graphics/host_gpu/renderer/pipeline/descriptorHeap.h"

#include "graphics/host_gpu/renderer/pipeline/descriptorHeapPolicy.h"

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandRecorder.h" // PIN-DESIGN: PinStreamDescriptorSet registry
#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include "graphics/host_gpu/renderer/pipeline/imageHeapSlots.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <utility>

namespace Libs::Graphics {
namespace {

constexpr uint32_t   DescriptorHeapCount = 1024;
constexpr std::array DescriptorPoolSizes = {
    vk::DescriptorPoolSize {vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize {vk::DescriptorType::eUniformBuffer, 4096},
    vk::DescriptorPoolSize {vk::DescriptorType::eSampledImage, DescriptorHeap::MaxSampledImages},
    vk::DescriptorPoolSize {vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize {vk::DescriptorType::eSampler, 1024},
};

constexpr uint32_t LargeSetsPerPool             = 4;
constexpr uint32_t ExactTransientSampledImages = 32768u;
constexpr uint64_t OneShotSampledImageBudget   = 1u << 20u;
constexpr uint32_t TablePoolDescriptors         = 1u << 18u;
constexpr size_t   SpareTablePools              = 4;
constexpr uint32_t TablePoolSets                = 256;
constexpr uint32_t MinRuntimeTableImages        = 4096;

std::mutex                                                                       g_layout_mutex;
std::unordered_map<vk::DescriptorSetLayout, std::vector<vk::DescriptorPoolSize>> g_layout_sizes;
std::unordered_map<vk::DescriptorSetLayout, uint64_t>                            g_layout_signatures;

vk::DescriptorPoolSize* FindSize(std::vector<vk::DescriptorPoolSize>& sizes,
                                 vk::DescriptorType                   type) {
	const auto size = std::find_if(sizes.begin(), sizes.end(),
	                               [&](const auto& size) { return size.type == type; });
	return size == sizes.end() ? nullptr : &*size;
}

bool DescriptorMemoryPressure(vk::Result result) {
	return result == vk::Result::eErrorOutOfHostMemory || result == vk::Result::eErrorOutOfDeviceMemory;
}

bool DescriptorPoolFull(vk::Result result) {
	return result == vk::Result::eErrorOutOfPoolMemory || result == vk::Result::eErrorFragmentedPool;
}

void ReportPersistentDescriptorFailure(const char* operation, vk::Result result,
                                       std::span<const vk::DescriptorPoolSize> sizes, size_t persistent_sets) {
	std::string counts;
	for (const auto& size: sizes) {
		counts += " " + vk::to_string(size.type) + "=" + std::to_string(size.descriptorCount);
	}
	if (!DescriptorMemoryPressure(result) && !DescriptorPoolFull(result)) {
		EXIT("persistent descriptor %s failed: %s (%zu live sets, layout:%s)\n", operation,
		     vk::to_string(result).c_str(), persistent_sets, counts.c_str());
	}
	Log::WriteToConsoleAndLog(fmt::format(
	    "[kyty-descriptors] persistent descriptor {} failed: {} ({} live sets, layout:{})\n",
	    operation, vk::to_string(result), persistent_sets, counts));
}

bool Holds(std::span<const vk::DescriptorPoolSize> pool, std::span<const vk::DescriptorPoolSize> layout) {
	return std::ranges::all_of(layout, [&](const auto& needed) {
		const auto size = std::ranges::find(pool, needed.type, &vk::DescriptorPoolSize::type);
		return size != pool.end() && size->descriptorCount >= needed.descriptorCount;
	});
}

std::vector<vk::DescriptorPoolSize> LargePoolSizes(std::span<const vk::DescriptorPoolSize> layout) {
	std::vector<vk::DescriptorPoolSize> sizes(DescriptorPoolSizes.begin(),
	                                          DescriptorPoolSizes.end());
	for (const auto& needed: layout) {
		const auto count = needed.descriptorCount * LargeSetsPerPool;
		if (auto* size = FindSize(sizes, needed.type); size != nullptr) {
			size->descriptorCount = std::max(size->descriptorCount, count);
		} else {
			sizes.push_back({needed.type, count});
		}
	}
	return sizes;
}

}

void DescriptorHeap::RegisterLayout(vk::DescriptorSetLayout                         layout,
                                    std::span<const vk::DescriptorSetLayoutBinding> bindings) {
	std::vector<vk::DescriptorPoolSize> sizes;
	for (const auto& binding: bindings) {
		if (binding.descriptorCount == 0) {
			continue;
		}
		if (auto* size = FindSize(sizes, binding.descriptorType); size != nullptr) {
			size->descriptorCount += binding.descriptorCount;
		} else {
			sizes.push_back({binding.descriptorType, binding.descriptorCount});
		}
	}
	uint64_t signature = 0xcbf29ce484222325ull;
	for (const auto& binding: bindings) {
		for (const uint64_t value: {uint64_t {binding.binding}, static_cast<uint64_t>(binding.descriptorType),
		                            uint64_t {binding.descriptorCount}, static_cast<uint64_t>(VkShaderStageFlags(binding.stageFlags))}) {
			signature = (signature ^ value) * 0x100000001b3ull;
			signature ^= signature >> 29u;
		}
	}
	std::lock_guard lock(g_layout_mutex);
	g_layout_sizes[layout]      = std::move(sizes);
	g_layout_signatures[layout] = signature | 1u;
}

uint64_t DescriptorHeap::LayoutSignature(vk::DescriptorSetLayout layout) {
	std::lock_guard lock(g_layout_mutex);
	const auto      found = g_layout_signatures.find(layout);
	return found != g_layout_signatures.end() ? found->second : 0u;
}

// PIN-DESIGN: heap-side aliases onto the recorder's global pin registry
// (single refcount per set shared with PinStreamDescriptorSet callers;
// the registry mutex is a leaf -- see commandRecorder.cpp -- so these
// are safe from both the record thread (pin/query) and any future
// replay-thread caller, and never nest inside another heap lock).
void DescriptorHeap::PinDescriptorSet(vk::DescriptorSet set) { // PIN-DESIGN
	PinStreamDescriptorSet(set); // PIN-DESIGN
}

void DescriptorHeap::UnpinDescriptorSet(vk::DescriptorSet set) { // PIN-DESIGN
	UnpinStreamDescriptorSet(set); // PIN-DESIGN
}

bool DescriptorHeap::DescriptorSetPinned(vk::DescriptorSet set) const { // PIN-DESIGN
	return StreamDescriptorSetPinned(set); // PIN-DESIGN
}

void DescriptorHeap::TrackPoolSet(vk::DescriptorPool pool, vk::DescriptorSet set) { // PIN-DESIGN
	if (pool == nullptr || set == nullptr) return; // PIN-DESIGN
	m_pool_sets[pool].push_back(set); // PIN-DESIGN
}

void DescriptorHeap::ForgetPoolSets(vk::DescriptorPool pool) { // PIN-DESIGN
	m_pool_sets.erase(pool); // PIN-DESIGN
}

bool DescriptorHeap::PoolHasPinnedSets(vk::DescriptorPool pool) { // PIN-DESIGN
	const auto found = m_pool_sets.find(pool); // PIN-DESIGN
	if (found == m_pool_sets.end()) return false; // PIN-DESIGN
	return std::ranges::any_of(found->second, [](vk::DescriptorSet set) { // PIN-DESIGN
		return StreamDescriptorSetPinned(set); // PIN-DESIGN: leaf query, lock released before any reset/destroy below
	}); // PIN-DESIGN
}

void DescriptorHeap::FlushDeferredPersistentReleases() { // PIN-DESIGN
	if (m_deferred_persistent_releases.empty()) return; // PIN-DESIGN
	for (auto it = m_deferred_persistent_releases.begin(); it != m_deferred_persistent_releases.end();) { // PIN-DESIGN
		if (DescriptorSetPinned(*it)) { // PIN-DESIGN: still emitted by a future rebind; keep pool alive
			++it; // PIN-DESIGN
			continue; // PIN-DESIGN
		} // PIN-DESIGN
		if (const auto found = m_persistent_pools.find(*it); found != m_persistent_pools.end()) { // PIN-DESIGN
			MemoryTelemetry::Destroy(m_graphics.device, found->second); // PIN-DESIGN
			m_persistent_pools.erase(found); // PIN-DESIGN
		} // PIN-DESIGN
		it = m_deferred_persistent_releases.erase(it); // PIN-DESIGN
	} // PIN-DESIGN
}

DescriptorHeap::DescriptorHeap(GraphicContext& graphics, MasterSemaphore& master_semaphore)
    : m_graphics(graphics), m_master_semaphore(master_semaphore) {
	CreateDescriptorPoolOrExit(DescriptorPoolSizes);
	CreateRuntimeTableLayout();
	if (m_graphics.ray_query_enabled && m_graphics.driver_id == vk::DriverId::eAmdProprietary) {
		const vk::DescriptorSetLayoutBinding binding {
		    0u, vk::DescriptorType::eAccelerationStructureKHR, 1u, vk::ShaderStageFlagBits::eAll, nullptr};
		vk::DescriptorSetLayoutCreateInfo layout_info {};
		layout_info.bindingCount = 1;
		layout_info.pBindings    = &binding;
		EXIT_IF(m_graphics.device.createDescriptorSetLayout(&layout_info, nullptr, &m_graphics.ray_query_layout) !=
		        vk::Result::eSuccess);
	}
}

void DescriptorHeap::CreateRuntimeTableLayout() {
	if (!m_graphics.runtime_descriptor_arrays) return;
	vk::PhysicalDeviceVulkan12Properties properties12 {};
	vk::PhysicalDeviceProperties2        properties {};
	properties.pNext = &properties12;
	m_graphics.physical_device.getProperties2(&properties);
	const auto&    limits = properties.properties.limits;
	const uint64_t fixed = MaxSampledImages;
	uint64_t       heap  = m_graphics.image_heap_capacity;
	if (heap == 0u) {
		vk::PhysicalDeviceVulkan12Features features12 {};
		vk::PhysicalDeviceFeatures2        features {};
		features.pNext = &features12;
		m_graphics.physical_device.getFeatures2(&features);
		const uint32_t device_limit = ImageHeapSlots::DeviceDescriptorLimit({
		    .max_set_update_after_bind_sampled_images       = properties12.maxDescriptorSetUpdateAfterBindSampledImages,
		    .max_per_stage_update_after_bind_sampled_images = properties12.maxPerStageDescriptorUpdateAfterBindSampledImages,
		    .max_per_stage_update_after_bind_resources      = properties12.maxPerStageUpdateAfterBindResources,
		    .max_update_after_bind_descriptors_in_all_pools = properties12.maxUpdateAfterBindDescriptorsInAllPools,
		    .sampled_image_update_after_bind                = m_graphics.image_heap_descriptor_indexing &&
		                                       features12.descriptorBindingSampledImageUpdateAfterBind == VK_TRUE,
		    .partially_bound                                = m_graphics.image_heap_descriptor_indexing &&
		                                       features12.descriptorBindingPartiallyBound == VK_TRUE,
		    .update_unused_while_pending                    = m_graphics.image_heap_descriptor_indexing &&
		                                       features12.descriptorBindingUpdateUnusedWhilePending == VK_TRUE,
		});
		uint64_t       local_budget = m_graphics.GetLocalMemoryUsage().target;
		if (local_budget == 0u) {
			const auto& memory = m_graphics.physical_device_memory_properties;
			for (uint32_t h = 0; h < memory.memoryHeapCount; ++h) {
				if (memory.memoryHeaps[h].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
					local_budget += memory.memoryHeaps[h].size;
				}
			}
		}
		heap = ImageHeapSlots::PlanHeapBudget(device_limit, local_budget).effective_capacity;
	}
	const auto     room   = [](uint64_t limit, uint64_t used) { return limit > used ? limit - used : uint64_t {0}; };
	const auto     count  = std::min<uint64_t>(
        {uint64_t {MaxRuntimeTableImages}, room(limits.maxPerStageDescriptorSampledImages, fixed),
	          room(limits.maxDescriptorSetSampledImages, fixed),
	          room(properties12.maxPerStageDescriptorUpdateAfterBindSampledImages, fixed + heap),
	          room(properties12.maxDescriptorSetUpdateAfterBindSampledImages, fixed + heap),
	          room(limits.maxPerStageResources, fixed + heap + 1u),
	          room(properties12.maxPerStageUpdateAfterBindResources, fixed + heap + 1u)});
	if (count < MinRuntimeTableImages) return;
	const vk::DescriptorBindingFlags flags =
	    vk::DescriptorBindingFlagBits::ePartiallyBound | vk::DescriptorBindingFlagBits::eVariableDescriptorCount;
	vk::DescriptorSetLayoutBindingFlagsCreateInfo flags_info {};
	flags_info.bindingCount  = 1;
	flags_info.pBindingFlags = &flags;
	vk::DescriptorSetLayoutBinding binding {ShaderRecompiler::IR::RuntimeTableBinding, vk::DescriptorType::eSampledImage,
	                                        static_cast<uint32_t>(count), vk::ShaderStageFlagBits::eCompute, nullptr};
	vk::DescriptorSetLayoutCreateInfo layout_info {};
	layout_info.pNext        = &flags_info;
	layout_info.bindingCount = 1;
	layout_info.pBindings    = &binding;
	vk::DescriptorSetVariableDescriptorCountLayoutSupport variable_support {};
	vk::DescriptorSetLayoutSupport                       support {};
	support.pNext = &variable_support;
	m_graphics.device.getDescriptorSetLayoutSupport(&layout_info, &support);
	if (support.supported != VK_TRUE || variable_support.maxVariableDescriptorCount < MinRuntimeTableImages) return;
	binding.descriptorCount = std::min(binding.descriptorCount, variable_support.maxVariableDescriptorCount);
	EXIT_IF(m_graphics.device.createDescriptorSetLayout(&layout_info, nullptr, &m_graphics.runtime_table_layout) !=
	        vk::Result::eSuccess);
	const vk::DescriptorSetLayoutCreateInfo empty_info {};
	EXIT_IF(m_graphics.device.createDescriptorSetLayout(&empty_info, nullptr, &m_graphics.empty_set_layout) !=
	        vk::Result::eSuccess);
	m_graphics.runtime_table_limit = binding.descriptorCount;
	ShaderRecompiler::IR::SetRuntimeImageTableLimit(m_graphics.runtime_table_limit);
	LOGF("Run-time image tables: up to %u sampled images per dispatch\n", m_graphics.runtime_table_limit);
}

vk::Result DescriptorHeap::NextRuntimeTablePool(uint32_t descriptors) {
	if (m_table_pool.pool != nullptr) m_table_pending.emplace_back(m_table_pool, m_master_semaphore.CurrentTick());
	m_table_pool = {};
	++m_table_generation;
	if (!m_table_pending.empty() && !m_master_semaphore.IsFree(m_table_pending.front().second)) {
		m_master_semaphore.Refresh();
	}
	// PIN-DESIGN: a free-by-tick pool with a pinned set is neither reset
	// nor destroyed (its sets may be re-emitted by a later rebind); it
	// stays pending for a later call. FIFO front only -- pins are bounded
	// (tracked entries capped), so the front unpins and the queue drains.
	while (!m_table_pending.empty() && m_master_semaphore.IsFree(m_table_pending.front().second) &&
	       !PoolHasPinnedSets(m_table_pending.front().first.pool)) { // PIN-DESIGN
		const auto pool = m_table_pending.front().first;
		m_table_pending.pop_front();
		ForgetPoolSets(pool.pool); // PIN-DESIGN: unpinned here, handles die with reset/destroy below
		if (m_table_spare.size() < SpareTablePools) {
			EXIT_IF(m_graphics.device.resetDescriptorPool(pool.pool, {}) != vk::Result::eSuccess);
			m_table_spare.push_back(pool);
		} else {
			MemoryTelemetry::Destroy(m_graphics.device, pool.pool);
		}
	}
	const auto spare = std::ranges::find_if(m_table_spare, [&](const TablePool& pool) { return pool.descriptors >= descriptors; });
	if (spare != m_table_spare.end()) {
		m_table_pool = *spare;
		m_table_spare.erase(spare);
	} else {
		const vk::DescriptorPoolSize size {vk::DescriptorType::eSampledImage, std::max(TablePoolDescriptors, descriptors)};
		vk::DescriptorPoolCreateInfo create {};
		create.maxSets       = TablePoolSets;
		create.poolSizeCount = 1;
		create.pPoolSizes    = &size;
		const auto result = MemoryTelemetry::Create(m_graphics.device, create, m_table_pool.pool);
		if (result != vk::Result::eSuccess) return result;
		m_table_pool.descriptors = size.descriptorCount;
	}
	m_table_free      = m_table_pool.descriptors;
	m_table_free_sets = TablePoolSets;
	return vk::Result::eSuccess;
}

vk::DescriptorSet DescriptorHeap::CommitRuntimeTable(uint32_t descriptors, bool under_pressure) {
	EXIT_IF(!m_graphics.runtime_table_layout || descriptors == 0u || descriptors > m_graphics.runtime_table_limit);
	vk::DescriptorSetVariableDescriptorCountAllocateInfo variable {};
	variable.descriptorSetCount = 1;
	variable.pDescriptorCounts  = &descriptors;
	vk::DescriptorSetAllocateInfo allocate {};
	allocate.pNext              = &variable;
	allocate.descriptorSetCount = 1;
	allocate.pSetLayouts        = &m_graphics.runtime_table_layout;
	vk::DescriptorSet set;
	const auto allocate_set = [&] {
		allocate.descriptorPool = m_table_pool.pool;
		return m_graphics.device.allocateDescriptorSets(&allocate, &set);
	};
	auto result = vk::Result::eErrorOutOfPoolMemory;
	if (m_table_pool.pool != nullptr && m_table_free >= descriptors && m_table_free_sets != 0u) {
		result = allocate_set();
	}
	if (!under_pressure && DescriptorPoolFull(result)) {
		result = NextRuntimeTablePool(descriptors);
		if (result == vk::Result::eSuccess) result = allocate_set();
	}
	if (result != vk::Result::eSuccess) {
		if (!DescriptorMemoryPressure(result) && !DescriptorPoolFull(result)) {
			EXIT("runtime table set allocation failed: %s (%u sampled images)\n",
			     vk::to_string(result).c_str(), descriptors);
		}
		const auto reclaimed = ReclaimCompletedPools();
		Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-descriptors] runtime table fallback for {} sampled images after {} ({} pools reclaimed)\n",
		    descriptors, vk::to_string(result), reclaimed));
		const std::array sizes {vk::DescriptorPoolSize {vk::DescriptorType::eSampledImage, descriptors}};
		return AllocateOneShot(m_graphics.runtime_table_layout, sizes, &variable, result);
	}
	m_table_free -= descriptors;
	--m_table_free_sets;
	TrackPoolSet(m_table_pool.pool, set); // PIN-DESIGN: table-pool reset/destroy guards consult this
	return set;
}

vk::DescriptorSet DescriptorHeap::CommitPersistentRuntimeTable(uint32_t descriptors) {
	EXIT_IF(!m_graphics.runtime_table_layout || descriptors == 0u || descriptors > m_graphics.runtime_table_limit);
	const std::array sizes {vk::DescriptorPoolSize {vk::DescriptorType::eSampledImage, descriptors}};
	vk::DescriptorPoolCreateInfo create {};
	create.maxSets       = 1;
	create.poolSizeCount = 1;
	create.pPoolSizes    = sizes.data();
	vk::DescriptorPool pool;
	const auto pool_result = MemoryTelemetry::Create(m_graphics.device, create, pool);
	if (pool_result != vk::Result::eSuccess) {
		m_one_shot_pressure |= DescriptorMemoryPressure(pool_result);
		ReportPersistentDescriptorFailure("runtime table pool creation", pool_result, sizes, m_persistent_pools.size());
		return {};
	}
	vk::DescriptorSetVariableDescriptorCountAllocateInfo variable {};
	variable.descriptorSetCount = 1;
	variable.pDescriptorCounts  = &descriptors;
	vk::DescriptorSetAllocateInfo allocate {};
	allocate.pNext              = &variable;
	allocate.descriptorPool     = pool;
	allocate.descriptorSetCount = 1;
	allocate.pSetLayouts        = &m_graphics.runtime_table_layout;
	vk::DescriptorSet set;
	const auto result = m_graphics.device.allocateDescriptorSets(&allocate, &set);
	if (result != vk::Result::eSuccess) {
		m_one_shot_pressure |= DescriptorMemoryPressure(result);
		MemoryTelemetry::Destroy(m_graphics.device, pool);
		ReportPersistentDescriptorFailure("runtime table set allocation", result, sizes, m_persistent_pools.size());
		return {};
	}
	m_persistent_pools.emplace(set, pool);
	return set;
}

DescriptorHeap::~DescriptorHeap() {
	MemoryTelemetry::Destroy(m_graphics.device, m_table_pool.pool);
	for (const auto& [pool, tick]: m_table_pending) {
		if (tick < m_master_semaphore.CurrentTick()) m_master_semaphore.Wait(tick);
		MemoryTelemetry::Destroy(m_graphics.device, pool.pool);
	}
	for (const auto& pool: m_table_spare) MemoryTelemetry::Destroy(m_graphics.device, pool.pool);
	if (m_graphics.runtime_table_layout) m_graphics.device.destroyDescriptorSetLayout(m_graphics.runtime_table_layout, nullptr);
	if (m_graphics.empty_set_layout) m_graphics.device.destroyDescriptorSetLayout(m_graphics.empty_set_layout, nullptr);
	if (m_graphics.ray_query_layout) m_graphics.device.destroyDescriptorSetLayout(m_graphics.ray_query_layout, nullptr);
	m_graphics.runtime_table_layout = nullptr;
	m_graphics.empty_set_layout     = nullptr;
	m_graphics.ray_query_layout     = nullptr;
	m_graphics.runtime_table_limit  = 0;
	ShaderRecompiler::IR::SetRuntimeImageTableLimit(0);
	MemoryTelemetry::Destroy(m_graphics.device, m_current_pool.pool);
	// PIN-DESIGN: teardown only -- deferred persistent pools are still in
	// m_persistent_pools and die here; pin guards above are runtime paths.
	for (const auto& [set, pool]: m_persistent_pools) {
		MemoryTelemetry::Destroy(m_graphics.device, pool);
	}
	for (const auto& [pool, tick]: m_pending_pools) {
		m_master_semaphore.Wait(tick);
		MemoryTelemetry::Destroy(m_graphics.device, pool.pool);
	}
	for (const auto& entry: m_one_shot_pools) MemoryTelemetry::Destroy(m_graphics.device, entry.first.pool);
}

vk::DescriptorSet DescriptorHeap::Commit(vk::DescriptorSetLayout layout) {
	KYTY_PROFILER_FUNCTION();
	auto& batch = m_sets[layout];
	if (batch.size != 0) {
		return batch.sets[--batch.size];
	}
	const auto& needs   = LayoutSizes(layout);
	const auto sampled = std::ranges::find(needs, vk::DescriptorType::eSampledImage, &vk::DescriptorPoolSize::type);
	if (sampled != needs.end() && sampled->descriptorCount >= ExactTransientSampledImages) {
		(void)ReclaimCompletedOneShotPools();
		auto exact = TryAllocateOneShot(layout, needs, nullptr);
		if (DescriptorMemoryPressure(exact.result)) {
			const auto reclaimed = ReclaimCompletedPools();
			if (reclaimed != 0) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "[kyty-descriptors] exact transient allocation returned {} for {} sampled images. "
				    "Retrying after reclaiming {} descriptor pools\n",
				    vk::to_string(exact.result), sampled->descriptorCount, reclaimed));
				exact = TryAllocateOneShot(layout, needs, nullptr);
			}
		}
		if (exact.result == vk::Result::eSuccess) return exact.set;
		if (!DescriptorMemoryPressure(exact.result) && !DescriptorPoolFull(exact.result)) {
			EXIT("exact transient descriptor %s failed: %s (%u sampled images)\n",
			     exact.operation, vk::to_string(exact.result).c_str(), sampled->descriptorCount);
		}
	}

	if (Allocate(layout, batch)) {
		return batch.sets[--batch.size];
	}

	RetireCurrentPool();
	if (!m_pending_pools.empty() && !m_master_semaphore.IsFree(m_pending_pools.front().second)) {
		m_master_semaphore.Refresh();
	}
	const DescriptorHeapPolicy::Ticks ticks {m_master_semaphore.KnownGpuTick(),
	                                        m_master_semaphore.SubmittedTick(),
	                                        m_master_semaphore.CurrentTick()};
	auto reusable = m_pending_pools.end();
	for (auto it = m_pending_pools.begin(); it != m_pending_pools.end(); ++it) {
		if (!DescriptorHeapPolicy::Reusable(true, it->second, ticks)) break;
		if (PoolHasPinnedSets(it->first.pool)) continue; // PIN-DESIGN: pinned pool is not reusable; keep scanning (tick order still breaks above). No reusable pool -> new-pool/one-shot path below grows instead of blocking.
		if (Holds(it->first.sizes, needs)) {
			reusable = it;
			break;
		}
	}

	if (reusable != m_pending_pools.end()) {
		auto pool = std::move(reusable->first);
		m_pending_pools.erase(reusable);
		ForgetPoolSets(pool.pool); // PIN-DESIGN: unpinned (checked above), handles die at reset
		EXIT_IF(m_graphics.device.resetDescriptorPool(pool.pool, {}) != vk::Result::eSuccess);
		UsePool(std::move(pool), DescriptorHeapCount);
	} else {
		// Forward progress under pressure, in order:
		//   1. the normal pool (or a large pool sized for the layout);
		//   2. one exact set in a pool sized only for this layout;
		//   3. an exact one-shot pool that does not disturb the current pool.
		// The pressure flag makes the next guest-operation boundary submit the
		// recording command buffer, after which the older transient pools can
		// retire. We never exit just because the GPU has nothing submitted yet.
		Pool         pool;
		vk::Result   result = vk::Result::eSuccess;
		uint32_t     max_sets = DescriptorHeapCount;
		const bool   base_pool = Holds(DescriptorPoolSizes, needs);
		const auto   large_sizes = base_pool ? std::vector<vk::DescriptorPoolSize> {} : LargePoolSizes(needs);
		const auto   sizes = base_pool ? std::span<const vk::DescriptorPoolSize>(DescriptorPoolSizes)
		                              : std::span<const vk::DescriptorPoolSize>(large_sizes);
		result = TryCreateDescriptorPool(sizes, max_sets, pool);
		if (result != vk::Result::eSuccess) {
			max_sets = DescriptorHeapPolicy::PressureFallbackMaxSets;
			result   = TryCreateDescriptorPool(needs, max_sets, pool);
			if (result == vk::Result::eSuccess) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "[kyty-descriptors] using an exact {} set pressure pool after the normal pool failed\n",
				    max_sets));
			}
		}
		if (result != vk::Result::eSuccess) {
			m_one_shot_pressure = true;
			Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty-descriptors] exact pressure pool failed: {}; using a one-shot pool so the next "
			    "boundary can submit and retire\n",
			    vk::to_string(result)));
			return AllocateOneShot(layout, needs, nullptr, result);
		}
		UsePool(std::move(pool), max_sets);
	}

	m_sets.clear();
	auto& fresh_batch = m_sets[layout];
	if (Allocate(layout, fresh_batch)) {
		return fresh_batch.sets[--fresh_batch.size];
	}

	const auto sizes = LargePoolSizes(needs);
	RetireCurrentPool();
	Pool         large_pool;
	const auto   result = TryCreateDescriptorPool(sizes, DescriptorHeapCount, large_pool);
	if (result == vk::Result::eSuccess) {
		UsePool(std::move(large_pool), DescriptorHeapCount);
	} else {
		m_one_shot_pressure = true;
		Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-descriptors] large pool creation failed: {}; using a one-shot pool so the next "
		    "boundary can submit and retire\n",
		    vk::to_string(result)));
		m_sets.clear();
		return AllocateOneShot(layout, needs, nullptr, result);
	}
	m_sets.clear();
	auto& large_batch = m_sets[layout];
	if (!Allocate(layout, large_batch)) {
		std::string counts;
		for (const auto& size: sizes) {
			counts += " " + vk::to_string(size.type) + "=" + std::to_string(size.descriptorCount);
		}
		EXIT("descriptor set does not fit a pool sized for it:%s\n", counts.c_str());
	}
	return large_batch.sets[--large_batch.size];
}

vk::DescriptorSet DescriptorHeap::CommitPersistent(vk::DescriptorSetLayout layout) {
	const auto&                  sizes = LayoutSizes(layout);
	vk::DescriptorPoolCreateInfo create {};
	create.maxSets       = 1;
	create.poolSizeCount = static_cast<uint32_t>(sizes.size());
	create.pPoolSizes    = sizes.data();
	vk::DescriptorPool pool;
	const auto pool_result = MemoryTelemetry::Create(m_graphics.device, create, pool);
	if (pool_result != vk::Result::eSuccess) {
		ReportPersistentDescriptorFailure("pool creation", pool_result, sizes, m_persistent_pools.size());
		return {};
	}
	vk::DescriptorSetAllocateInfo allocate {};
	allocate.descriptorPool     = pool;
	allocate.descriptorSetCount = 1;
	allocate.pSetLayouts        = &layout;
	vk::DescriptorSet set;
	const auto result = m_graphics.device.allocateDescriptorSets(&allocate, &set);
	if (result != vk::Result::eSuccess) {
		MemoryTelemetry::Destroy(m_graphics.device, pool);
		ReportPersistentDescriptorFailure("set allocation", result, sizes, m_persistent_pools.size());
		return {};
	}
	m_persistent_pools.emplace(set, pool);
	return set;
}

void DescriptorHeap::ReleasePersistent(vk::DescriptorSet set) { // PIN-DESIGN: deferred while pinned
	if (!set) return; // PIN-DESIGN
	FlushDeferredPersistentReleases(); // PIN-DESIGN: retry earlier deferrals (pins may have dropped)
	if (DescriptorSetPinned(set)) { // PIN-DESIGN: a tracked rebind may still emit this set
		if (std::ranges::find(m_deferred_persistent_releases, set) == m_deferred_persistent_releases.end()) {
			m_deferred_persistent_releases.push_back(set); // PIN-DESIGN: queue once; pool+set stay alive in m_persistent_pools
		} // PIN-DESIGN
		return; // PIN-DESIGN: caller may drop its ring/slot reference; the deferred queue now owns the release
	} // PIN-DESIGN
	const auto pool = m_persistent_pools.find(set);
	if (pool == m_persistent_pools.end()) return; // PIN-REVIEW MINOR-1: already flushed by a deferred release above (double-call safe)
	EXIT_IF(pool == m_persistent_pools.end());
	MemoryTelemetry::Destroy(m_graphics.device, pool->second);
	m_persistent_pools.erase(pool);
}

void DescriptorHeap::TrimCompletedPools() {
	FlushDeferredPersistentReleases(); // PIN-DESIGN: per-frame GC retry point for deferred releases
	++m_trims;
	if (m_pending_pools.size() <= SparePools && m_one_shot_pools.empty()) {
		return;
	}
	m_master_semaphore.Refresh();
	(void)ReclaimCompletedOneShotPools();
	while (m_pending_pools.size() > SparePools && m_master_semaphore.IsFree(m_pending_pools[SparePools].second) &&
	       m_trims - m_pending_pools.front().first.retired_trim > SpareIdleTrims &&
	       !PoolHasPinnedSets(m_pending_pools.front().first.pool)) { // PIN-DESIGN: pinned front pool is retained (spare target deferred, bounded by pin lifetime)
		const auto pool = m_pending_pools.front().first.pool; // PIN-DESIGN
		MemoryTelemetry::Destroy(m_graphics.device, pool);
		ForgetPoolSets(pool); // PIN-DESIGN
		m_pending_pools.pop_front();
	}
}

uint64_t DescriptorHeap::LayoutDescriptors(vk::DescriptorSetLayout layout) {
	uint64_t descriptors = 0;
	for (const auto& size: LayoutSizes(layout)) descriptors += size.descriptorCount;
	return descriptors;
}

const std::vector<vk::DescriptorPoolSize>&
DescriptorHeap::LayoutSizes(vk::DescriptorSetLayout layout) {
	auto found = m_layout_sizes.find(layout);
	if (found == m_layout_sizes.end()) {
		std::vector<vk::DescriptorPoolSize> sizes;
		{
			std::lock_guard lock(g_layout_mutex);
			if (const auto registered = g_layout_sizes.find(layout);
			    registered != g_layout_sizes.end()) {
				sizes = registered->second;
			}
		}
		found = m_layout_sizes.emplace(layout, std::move(sizes)).first;
	}
	return found->second;
}

void DescriptorHeap::RetireCurrentPool() {
	if (m_current_pool.pool == nullptr) return;
	m_current_pool.retired_trim = m_trims;
	m_pending_pools.emplace_back(std::move(m_current_pool), m_master_semaphore.CurrentTick());
	m_current_pool = {};
}

size_t DescriptorHeap::ReclaimCompletedOneShotPools() {
	size_t reclaimed = 0;
	while (!m_one_shot_pools.empty() && m_master_semaphore.IsFree(m_one_shot_pools.front().second) &&
	       !PoolHasPinnedSets(m_one_shot_pools.front().first.pool)) { // PIN-DESIGN: pinned one-shot pool retained until unpin
		const auto& pool = m_one_shot_pools.front().first;
		MemoryTelemetry::Destroy(m_graphics.device, pool.pool);
		ForgetPoolSets(pool.pool); // PIN-DESIGN
		m_one_shot_sampled_images -= pool.sampled_images;
		m_one_shot_pools.pop_front();
		++reclaimed;
	}
	return reclaimed;
}

uint64_t DescriptorHeap::PendingOneShotSampledImagesUnderPressure() {
	const bool pressure = std::exchange(m_one_shot_pressure, false);
	if (!DescriptorHeapPolicy::ShouldRetireAtBoundary(pressure, m_one_shot_sampled_images,
	                                                  OneShotSampledImageBudget)) {
		return 0;
	}
	m_master_semaphore.Refresh();
	(void)ReclaimCompletedOneShotPools();
	if (!pressure && m_one_shot_sampled_images < OneShotSampledImageBudget) return 0;
	// A pressure flag with no one-shot pool must still return non-zero: it says
	// a regular transient pool failed, and the boundary has to submit the
	// recording command buffer so that pool can retire.
	return DescriptorHeapPolicy::BoundaryRetirementCount(pressure, m_one_shot_sampled_images);
}

size_t DescriptorHeap::ReclaimCompletedPools() {
	FlushDeferredPersistentReleases(); // PIN-DESIGN: pressure-path retry point for deferred releases
	m_master_semaphore.Refresh();
	size_t reclaimed = ReclaimCompletedOneShotPools();
	while (!m_pending_pools.empty() && m_master_semaphore.IsFree(m_pending_pools.front().second) &&
	       !PoolHasPinnedSets(m_pending_pools.front().first.pool)) { // PIN-DESIGN: pinned pool retained; callers grow/one-shot instead (see Commit)
		const auto pool = m_pending_pools.front().first.pool; // PIN-DESIGN
		MemoryTelemetry::Destroy(m_graphics.device, pool);
		ForgetPoolSets(pool); // PIN-DESIGN
		m_pending_pools.pop_front();
		++reclaimed;
	}
	while (!m_table_pending.empty() && m_master_semaphore.IsFree(m_table_pending.front().second) &&
	       !PoolHasPinnedSets(m_table_pending.front().first.pool)) { // PIN-DESIGN: pinned table pool retained
		const auto pool = m_table_pending.front().first.pool; // PIN-DESIGN
		MemoryTelemetry::Destroy(m_graphics.device, pool);
		ForgetPoolSets(pool); // PIN-DESIGN
		m_table_pending.pop_front();
		++reclaimed;
	}
	for (auto it = m_table_spare.begin(); it != m_table_spare.end();) { // PIN-DESIGN: spare pools were reset unpinned, but re-check before destroy
		if (PoolHasPinnedSets(it->pool)) { // PIN-DESIGN
			++it; // PIN-DESIGN
			continue; // PIN-DESIGN
		} // PIN-DESIGN
		const auto pool = it->pool; // PIN-DESIGN
		MemoryTelemetry::Destroy(m_graphics.device, pool);
		ForgetPoolSets(pool); // PIN-DESIGN
		it = m_table_spare.erase(it);
		++reclaimed;
	}
	return reclaimed;
}

size_t DescriptorHeap::ReclaimOneShotUnderPressure() {
	const auto completed = ReclaimCompletedPools();
#if defined(ANYPS5_KYTY)
	if (completed != 0) return completed;
	const auto submitted = m_master_semaphore.SubmittedTick();
	const auto current   = m_master_semaphore.CurrentTick();
	const auto reached   = m_master_semaphore.KnownGpuTick();
	const DescriptorHeapPolicy::Ticks ticks {reached, submitted, current};
	uint64_t   target    = 0;
	const auto consider  = [&](const auto& pending) {
		if (pending.empty()) return;
		const auto tick = pending.front().second;
		if (DescriptorHeapPolicy::Waitable(tick, ticks) && (target == 0 || tick < target)) target = tick;
	};
	consider(m_one_shot_pools);
	consider(m_pending_pools);
	consider(m_table_pending);
	if (target == 0) {
		Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-descriptors] no submitted retirement to wait for (GPU {}, submitted {}, current {}; "
		    "{} exact, {} transient, {} table pools pending)\n",
		    reached, submitted, current, m_one_shot_pools.size(), m_pending_pools.size(), m_table_pending.size()));
		return 0;
	}
	m_master_semaphore.Wait(target);
	const size_t reclaimed = ReclaimCompletedPools();
	Log::WriteToConsoleAndLog(fmt::format(
	    "[kyty-descriptors] waited for submitted retirement {} (GPU {}, submitted {}, current {}); "
	    "reclaimed {} descriptor pools\n",
	    target, reached, submitted, current, reclaimed));
	return reclaimed;
#else
	return completed;
#endif
}

bool DescriptorHeap::Allocate(vk::DescriptorSetLayout layout, Batch& batch) {
	const auto& needs = LayoutSizes(layout);
	uint32_t    count = std::min(DescriptorSetBatch, m_free_sets);
	for (const auto& needed: needs) {
		const auto* free = FindSize(m_free, needed.type);
		count =
		    std::min(count, free == nullptr ? 0 : free->descriptorCount / needed.descriptorCount);
		if (needed.type == vk::DescriptorType::eSampledImage &&
		    needed.descriptorCount >= ShaderRecompiler::IR::MaxIndirectDescriptorProbes / 2u) {
			count = std::min(count, 1u);
		}
	}
	if (count == 0) {
		return false;
	}

	std::array<vk::DescriptorSetLayout, DescriptorSetBatch> layouts;
	layouts.fill(layout);

	vk::DescriptorSetAllocateInfo allocate {};
	allocate.descriptorPool     = m_current_pool.pool;
	allocate.descriptorSetCount = count;
	allocate.pSetLayouts        = layouts.data();

	auto result = m_graphics.device.allocateDescriptorSets(&allocate, batch.sets.data());
	if (DescriptorMemoryPressure(result)) {
		const auto reclaimed = ReclaimCompletedPools();
		Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-descriptors] transient allocation of {} sets failed: {}. Reclaimed {} descriptor pools\n",
		    count, vk::to_string(result), reclaimed));
		if (count > 1 || reclaimed != 0) {
			count = 1;
			allocate.descriptorSetCount = count;
			result = m_graphics.device.allocateDescriptorSets(&allocate, batch.sets.data());
		}
		if (DescriptorMemoryPressure(result)) {
			batch.sets[0] = AllocateOneShot(layout, result);
			batch.size = 1;
			return true;
		}
	}
	if (result != vk::Result::eSuccess) {
		if (!DescriptorPoolFull(result)) {
			EXIT("transient descriptor allocation of %u sets failed: %s\n", count, vk::to_string(result).c_str());
		}
		m_free_sets = 0;
		return false;
	}
	m_free_sets -= count;
	for (const auto& needed: needs) {
		FindSize(m_free, needed.type)->descriptorCount -= needed.descriptorCount * count;
	}
	for (uint32_t i = 0; i < count; ++i) TrackPoolSet(m_current_pool.pool, batch.sets[i]); // PIN-DESIGN: whole batch belongs to the current pool (pressure-fallback sets above returned early, tracked as one-shot)
	batch.size = count;
	return true;
}

vk::DescriptorSet DescriptorHeap::AllocateOneShot(vk::DescriptorSetLayout layout, vk::Result previous_result) {
	return AllocateOneShot(layout, LayoutSizes(layout), nullptr, previous_result);
}

vk::DescriptorSet DescriptorHeap::AllocateOneShot(vk::DescriptorSetLayout layout,
                                                 std::span<const vk::DescriptorPoolSize> sizes,
                                                 const void* next, vk::Result previous_result) {
	std::string counts;
	for (const auto& size: sizes) {
		counts += " " + vk::to_string(size.type) + "=" + std::to_string(size.descriptorCount);
	}
	Log::WriteToConsoleAndLog(fmt::format(
	    "[kyty-descriptors] trying a one-shot descriptor pool after {}. Layout:{}\n",
	    vk::to_string(previous_result), counts));

	auto one_shot = TryAllocateOneShot(layout, sizes, next);
	bool trimmed  = false;
	while (DescriptorMemoryPressure(one_shot.result)) {
		if (ReclaimOneShotUnderPressure() == 0) {
			if (trimmed) break;
			trimmed = true;
			m_graphics.TrimRecycledImages();
			Log::WriteToConsoleAndLog(fmt::format(
			    "[kyty-descriptors] one-shot {} still failed with {} after every submitted retirement; trimmed recycled images\n",
			    one_shot.operation, vk::to_string(one_shot.result)));
		}
		one_shot = TryAllocateOneShot(layout, sizes, next);
	}
	if (one_shot.result != vk::Result::eSuccess) {
		EXIT("one-shot descriptor %s failed: %s (layout:%s)\n", one_shot.operation,
		     vk::to_string(one_shot.result).c_str(), counts.c_str());
	}
	return one_shot.set;
}

DescriptorHeap::OneShotAllocation DescriptorHeap::TryAllocateOneShot(
    vk::DescriptorSetLayout layout, std::span<const vk::DescriptorPoolSize> sizes, const void* next) {
	vk::DescriptorPoolCreateInfo create {};
	create.maxSets       = 1;
	create.poolSizeCount = static_cast<uint32_t>(sizes.size());
	create.pPoolSizes    = sizes.data();
	vk::DescriptorPool pool;
	const auto pool_result = MemoryTelemetry::Create(m_graphics.device, create, pool);
	if (pool_result != vk::Result::eSuccess) {
		m_one_shot_pressure |= DescriptorMemoryPressure(pool_result);
		return {nullptr, pool_result, "pool creation"};
	}

	vk::DescriptorSetAllocateInfo allocate {};
	allocate.pNext              = next;
	allocate.descriptorPool     = pool;
	allocate.descriptorSetCount = 1;
	allocate.pSetLayouts        = &layout;
	vk::DescriptorSet set;
	const auto result = m_graphics.device.allocateDescriptorSets(&allocate, &set);
	if (result != vk::Result::eSuccess) {
		m_one_shot_pressure |= DescriptorMemoryPressure(result);
		MemoryTelemetry::Destroy(m_graphics.device, pool);
		return {nullptr, result, "set allocation"};
	}

	const auto sampled = std::ranges::find(sizes, vk::DescriptorType::eSampledImage, &vk::DescriptorPoolSize::type);
	const auto sampled_images = sampled != sizes.end() ? sampled->descriptorCount : 0;
	m_one_shot_pools.emplace_back(OneShotPool {pool, sampled_images}, m_master_semaphore.CurrentTick());
	m_one_shot_sampled_images += sampled_images;
	TrackPoolSet(pool, set); // PIN-DESIGN: one-shot reclaim guards consult this
	return {set, result, nullptr};
}

vk::Result DescriptorHeap::TryCreateDescriptorPool(std::span<const vk::DescriptorPoolSize> sizes,
                                                   uint32_t max_sets, Pool& pool) {
	vk::DescriptorPoolCreateInfo create {};
	create.maxSets       = max_sets;
	create.poolSizeCount = static_cast<uint32_t>(sizes.size());
	create.pPoolSizes    = sizes.data();
	pool.pool            = nullptr;
	pool.sizes.assign(sizes.begin(), sizes.end());
	auto result  = MemoryTelemetry::Create(m_graphics.device, create, pool.pool);
	bool trimmed = false;
	while (DescriptorMemoryPressure(result)) {
		const auto reclaimed = ReclaimOneShotUnderPressure();
		if (reclaimed == 0) {
			if (trimmed) break;
			trimmed = true;
			m_graphics.TrimRecycledImages();
		}
		Log::WriteToConsoleAndLog(fmt::format(
		    "[kyty-descriptors] descriptor pool creation returned {}; retrying after reclaiming {} pools\n",
		    vk::to_string(result), reclaimed));
		result = MemoryTelemetry::Create(m_graphics.device, create, pool.pool);
	}
	if (result != vk::Result::eSuccess) {
		// Arm the next guest-operation boundary even when no one-shot pool
		// exists. The failed demand may be a regular transient pool, and the
		// boundary must still submit the recording command buffer so its
		// pools can retire.
		if (DescriptorMemoryPressure(result)) m_one_shot_pressure = true;
		pool.pool = nullptr;
		return result;
	}
	return result;
}

void DescriptorHeap::CreateDescriptorPoolOrExit(std::span<const vk::DescriptorPoolSize> sizes) {
	Pool pool;
	const auto result = TryCreateDescriptorPool(sizes, DescriptorHeapCount, pool);
	if (result != vk::Result::eSuccess) {
		EXIT("initial descriptor pool creation failed: %s\n", vk::to_string(result).c_str());
	}
	UsePool(std::move(pool), DescriptorHeapCount);
}

void DescriptorHeap::UsePool(Pool pool, uint32_t max_sets) {
	m_current_pool = std::move(pool);
	m_free         = m_current_pool.sizes;
	m_free_sets    = max_sets;
}

}
