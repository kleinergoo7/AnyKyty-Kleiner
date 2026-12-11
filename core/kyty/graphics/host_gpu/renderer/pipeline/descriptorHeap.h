#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DESCRIPTORHEAP_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_DESCRIPTORHEAP_H_

#include "common/common.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <array>
#include <deque>
#include <span>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics {

struct GraphicContext;
class MasterSemaphore;

class DescriptorHeap {
public:
	DescriptorHeap(GraphicContext& graphics, MasterSemaphore& master_semaphore);
	~DescriptorHeap();
	KYTY_CLASS_NO_COPY(DescriptorHeap);

	[[nodiscard]] vk::DescriptorSet Commit(vk::DescriptorSetLayout layout);
	[[nodiscard]] vk::DescriptorSet CommitPersistent(vk::DescriptorSetLayout layout);
	[[nodiscard]] vk::DescriptorSet CommitRuntimeTable(uint32_t descriptors, bool under_pressure = false);
	[[nodiscard]] vk::DescriptorSet CommitPersistentRuntimeTable(uint32_t descriptors);
	[[nodiscard]] uint64_t          RuntimeTablePoolGeneration() const { return m_table_generation; }
	[[nodiscard]] uint64_t          LayoutDescriptors(vk::DescriptorSetLayout layout);
	void ReleasePersistent(vk::DescriptorSet set);
	// PIN-DESIGN: heap-side pin API onto the commandRecorder registry
	// (PinStreamDescriptorSet etc. -- one shared refcount per set; the
	// recorder cannot reach this instance, see commandRecorder.h).
	// Thread-safe: taken on the record thread, released on the replay
	// thread. While a set is pinned, no pool holding it is reset/
	// destroyed and ReleasePersistent defers the destroy (see .cpp).
	void PinDescriptorSet(vk::DescriptorSet set); // PIN-DESIGN
	void UnpinDescriptorSet(vk::DescriptorSet set); // PIN-DESIGN
	[[nodiscard]] bool DescriptorSetPinned(vk::DescriptorSet set) const; // PIN-DESIGN
	void TrimCompletedPools();
	[[nodiscard]] uint64_t PendingOneShotSampledImagesUnderPressure();

	static void RegisterLayout(vk::DescriptorSetLayout                         layout,
	                           std::span<const vk::DescriptorSetLayoutBinding> bindings);
	[[nodiscard]] static uint64_t LayoutSignature(vk::DescriptorSetLayout layout);

	static constexpr uint32_t MaxSampledImages      = 262144;
	static constexpr uint32_t MaxRuntimeTableImages = 262144;
	static constexpr size_t   SparePools            = 4;
	static constexpr uint64_t SpareIdleTrims        = 120;

private:
	friend struct DescriptorPoolOversizeTestAccess;
	friend struct VramBudgetTestAccess;
	friend struct RuntimeTablePoolsTestAccess;

	static constexpr uint32_t DescriptorSetBatch = 32;

	struct Batch {
		std::array<vk::DescriptorSet, DescriptorSetBatch> sets {};
		uint32_t                                          size = 0;
	};

	struct Pool {
		vk::DescriptorPool                  pool = nullptr;
		std::vector<vk::DescriptorPoolSize> sizes;
		uint64_t                            retired_trim = 0;
	};

	struct OneShotAllocation {
		vk::DescriptorSet set;
		vk::Result        result;
		const char*       operation;
	};
	struct OneShotPool {
		vk::DescriptorPool pool;
		uint32_t           sampled_images = 0;
	};

	[[nodiscard]] bool Allocate(vk::DescriptorSetLayout layout, Batch& batch);
	[[nodiscard]] vk::DescriptorSet AllocateOneShot(vk::DescriptorSetLayout layout, vk::Result previous_result);
	[[nodiscard]] vk::DescriptorSet AllocateOneShot(vk::DescriptorSetLayout layout,
	                                               std::span<const vk::DescriptorPoolSize> sizes,
	                                               const void* next, vk::Result previous_result);
	[[nodiscard]] OneShotAllocation TryAllocateOneShot(vk::DescriptorSetLayout layout,
	                                                   std::span<const vk::DescriptorPoolSize> sizes, const void* next);
	[[nodiscard]] size_t ReclaimCompletedOneShotPools();
	[[nodiscard]] const std::vector<vk::DescriptorPoolSize>&
	     LayoutSizes(vk::DescriptorSetLayout layout);
	[[nodiscard]] vk::Result TryCreateDescriptorPool(std::span<const vk::DescriptorPoolSize> sizes,
	                                                 uint32_t max_sets, Pool& pool);
	void CreateDescriptorPoolOrExit(std::span<const vk::DescriptorPoolSize> sizes);
	void UsePool(Pool pool, uint32_t max_sets);
	void RetireCurrentPool();
	[[nodiscard]] size_t ReclaimCompletedPools();
	[[nodiscard]] size_t ReclaimOneShotUnderPressure();
	void CreateRuntimeTableLayout();
	[[nodiscard]] vk::Result NextRuntimeTablePool(uint32_t descriptors);
	// PIN-DESIGN: pool->sets ownership for non-persistent pools (transient
	// batch, one-shot, runtime-table), recorded at allocation so reclaim
	// paths can defer reset/destroy of a pool with any pinned set.
	// Persistent sets need no entry here (m_persistent_pools is the map).
	void TrackPoolSet(vk::DescriptorPool pool, vk::DescriptorSet set); // PIN-DESIGN
	void ForgetPoolSets(vk::DescriptorPool pool); // PIN-DESIGN: at reset/destroy only
	[[nodiscard]] bool PoolHasPinnedSets(vk::DescriptorPool pool); // PIN-DESIGN
	void FlushDeferredPersistentReleases(); // PIN-DESIGN: destroy deferred releases whose pins dropped

	struct TablePool {
		vk::DescriptorPool pool        = nullptr;
		uint32_t           descriptors = 0;
	};

	GraphicContext&  m_graphics;
	MasterSemaphore& m_master_semaphore;
	Pool             m_current_pool;
	std::vector<vk::DescriptorPoolSize>                m_free;
	uint32_t                                           m_free_sets = 0;
	std::deque<std::pair<Pool, uint64_t>>              m_pending_pools;
	std::deque<std::pair<OneShotPool, uint64_t>>        m_one_shot_pools;
	uint64_t                                           m_one_shot_sampled_images = 0;
	bool                                               m_one_shot_pressure = false;
	uint64_t                                           m_trims = 0;
	std::unordered_map<vk::DescriptorSet, vk::DescriptorPool> m_persistent_pools;
	// PIN-DESIGN: sets allocated from each non-persistent pool above;
	// entries removed only when the pool is reset/destroyed (guarded to
	// have no pinned sets then, so no stale handle can alias a later pin).
	std::unordered_map<vk::DescriptorPool, std::vector<vk::DescriptorSet>> m_pool_sets; // PIN-DESIGN
	// PIN-DESIGN: persistent sets whose ReleasePersistent arrived while
	// pinned; the pool stays in m_persistent_pools (alive, contents
	// intact for a later rebind) until FlushDeferredPersistentReleases.
	std::vector<vk::DescriptorSet> m_deferred_persistent_releases; // PIN-DESIGN
	std::unordered_map<vk::DescriptorSetLayout, Batch> m_sets;
	std::unordered_map<vk::DescriptorSetLayout, std::vector<vk::DescriptorPoolSize>> m_layout_sizes;
	TablePool                                          m_table_pool;
	uint32_t                                           m_table_free      = 0;
	uint32_t                                           m_table_free_sets = 0;
	uint64_t                                           m_table_generation = 0;
	std::deque<std::pair<TablePool, uint64_t>>         m_table_pending;
	std::vector<TablePool>                             m_table_spare;
};

}

#endif
