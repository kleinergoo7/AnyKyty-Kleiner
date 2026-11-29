#include "TestVulkanDevice.h"
#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include "graphics/host_gpu/renderer/pipeline/descriptorHeap.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace Libs::Graphics {

struct RuntimeTablePoolsTestAccess {
	static size_t Spare(const DescriptorHeap& heap) { return heap.m_table_spare.size(); }
	static size_t Pending(const DescriptorHeap& heap) { return heap.m_table_pending.size(); }
	static vk::DescriptorPool Current(const DescriptorHeap& heap) { return heap.m_table_pool.pool; }
	static void               Overstate(DescriptorHeap& heap, uint32_t descriptors) {
		heap.m_table_free      = descriptors;
		heap.m_table_free_sets = 1u;
	}
};

}

namespace {

using namespace Libs::Graphics;
using Access = RuntimeTablePoolsTestAccess;

int g_failures = 0;

void Check(bool condition, const char* what) {
	if (condition) return;
	std::printf("kyty_shim_runtime_table_pools: FAILED: %s\n", what);
	g_failures++;
}

int SkipOrFail(const char* reason) {
	const char* value = std::getenv("ANYPS5_REQUIRE_VULKAN");
	std::fprintf(stderr, "kyty_shim_runtime_table_pools: skipped, %s\n", reason);
	return value != nullptr && value[0] != '\0' && value[0] != '0' ? 1 : 77;
}

void Signal(GraphicContext& graphics, const MasterSemaphore& timeline, uint64_t value) {
	vk::SemaphoreSignalInfo signal {};
	signal.semaphore = timeline.Handle();
	signal.value     = value;
	Check(graphics.device.signalSemaphore(&signal) == vk::Result::eSuccess, "the timeline was signaled");
}

}

int main() {
	KytyShimTests::TestVulkanDevice vulkan;
	if (const char* reason = vulkan.Initialize(); reason != nullptr) return SkipOrFail(reason);
	auto& graphics = vulkan.graphics;
	if (!graphics.runtime_descriptor_arrays) return SkipOrFail("the device has no variable count descriptor arrays");
	{
		MasterSemaphore timeline(graphics);
		DescriptorHeap  heap(graphics, timeline);
		const auto      limit = graphics.runtime_table_limit;
		Check(graphics.runtime_table_layout && graphics.empty_set_layout, "the run-time table and empty set layouts exist");
		Check(limit >= 4096u && limit <= DescriptorHeap::MaxRuntimeTableImages,
		      "the run-time table limit sits between 4096 and the set ceiling");
		Check(ShaderRecompiler::IR::RuntimeImageTableLimit() == limit, "the recompiler was told the run-time table limit");
		const auto& device_limits = graphics.physical_device_properties.limits;
		Check(device_limits.maxPerStageDescriptorSampledImages < 1048576u || limit > 131072u,
		      "a device with a million sampled images per stage gets more than 131072 run-time slots");

		const auto generation = heap.RuntimeTablePoolGeneration();
		for (uint32_t i = 0; i < 200u; i++) Check(heap.CommitRuntimeTable(1000u), "a 1000-slot run-time set was allocated");
		Check(heap.RuntimeTablePoolGeneration() == generation + 1u,
		      "200 sets of 1000 slots share one pool, so the set is allocated at its live count");

		const auto pools = 8u;
		const auto first = heap.RuntimeTablePoolGeneration();
		std::vector<vk::DescriptorPool> created {Access::Current(heap)};
		for (uint32_t i = 0; i < pools; i++) {
			Check(heap.CommitRuntimeTable(limit), "a run-time set at the limit was allocated");
			created.push_back(Access::Current(heap));
			(void)timeline.NextTick();
		}
		Check(heap.RuntimeTablePoolGeneration() == first + pools, "a set at the limit takes a pool of its own");
		Check(Access::Pending(heap) >= pools - 1u && Access::Spare(heap) == 0u,
		      "pools the GPU may still read are neither reset nor reused");
		Signal(graphics, timeline, timeline.CurrentTick());
		Check(heap.CommitRuntimeTable(limit), "a run-time set at the limit was allocated after the GPU finished");
		Check(Access::Spare(heap) == 3u && Access::Pending(heap) == 0u,
		      "of the finished pools four are kept, one is taken and the others are released");
		Check(std::ranges::find(created, Access::Current(heap)) != created.end(), "the pool taken from the spare list is an earlier pool");
		const auto reused = heap.RuntimeTablePoolGeneration();
		Check(heap.CommitRuntimeTable(limit) && heap.RuntimeTablePoolGeneration() == reused + 1u &&
		          std::ranges::find(created, Access::Current(heap)) != created.end() && Access::Spare(heap) == 3u,
		      "the next pool comes from the spare list again");
		Access::Overstate(heap, limit);
		const auto refused = heap.RuntimeTablePoolGeneration();
		Check(heap.CommitRuntimeTable(limit) && heap.RuntimeTablePoolGeneration() <= refused + 1u,
		      "an allocation beyond the room of the full pool still yields a set, in it or in the next pool");
		(void)timeline.NextTick();
		Signal(graphics, timeline, timeline.CurrentTick());
	}
	Check(graphics.runtime_table_layout == nullptr && graphics.runtime_table_limit == 0u &&
	          ShaderRecompiler::IR::RuntimeImageTableLimit() == 0u,
	      "destroying the heap removes the run-time table layout and limit");
	if (g_failures != 0) return 1;
	std::printf("kyty_shim_runtime_table_pools: ok\n");
	return 0;
}
