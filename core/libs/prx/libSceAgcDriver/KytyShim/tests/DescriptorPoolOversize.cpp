#include "TestVulkanDevice.h"
#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include "graphics/host_gpu/renderer/pipeline/descriptorHeap.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>

namespace Libs::Graphics {

struct PipelineCacheTestAccess {
	static bool Fits(const vk::PhysicalDeviceLimits& limits,
	                 std::span<const ShaderModule* const> stages) {
		return !SampledDescriptorsOverrun(stages, SampledDescriptorLimits {.plain = limits}).has_value();
	}
};

}

namespace Libs::Graphics {

struct DescriptorPoolOversizeTestAccess {
	static size_t OneShots(const DescriptorHeap& heap) { return heap.m_one_shot_pools.size(); }
	static uint64_t LastOneShotTick(const DescriptorHeap& heap) { return heap.m_one_shot_pools.back().second; }
#if defined(ANYPS5_KYTY)
	static size_t Reclaim(DescriptorHeap& heap) { return heap.ReclaimOneShotUnderPressure(); }
	static vk::DescriptorSet FinalOneShot(DescriptorHeap& heap, vk::DescriptorSetLayout layout) {
		return heap.AllocateOneShot(layout, vk::Result::eErrorOutOfDeviceMemory);
	}
#endif
};

}

namespace {

using namespace Libs::Graphics;

struct FailExactAllocation {
	inline static PFN_vkAllocateDescriptorSets original = nullptr;
	inline static uint32_t calls = 0;
	inline static VkSemaphoreSignalInfo signal {};
	inline static VkResult signal_result = VK_SUCCESS;

	explicit FailExactAllocation(vk::Semaphore semaphore = {}, uint64_t tick = 0) {
		original = VULKAN_HPP_DEFAULT_DISPATCHER.vkAllocateDescriptorSets;
		calls = 0;
		signal = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, static_cast<VkSemaphore>(semaphore), tick};
		signal_result = VK_SUCCESS;
		VULKAN_HPP_DEFAULT_DISPATCHER.vkAllocateDescriptorSets = Allocate;
	}
	~FailExactAllocation() { VULKAN_HPP_DEFAULT_DISPATCHER.vkAllocateDescriptorSets = original; }

	static VKAPI_ATTR VkResult VKAPI_CALL Allocate(VkDevice device, const VkDescriptorSetAllocateInfo* info,
	                                               VkDescriptorSet* sets) {
		if (++calls == 1) {
			if (signal.semaphore) signal_result = VULKAN_HPP_DEFAULT_DISPATCHER.vkSignalSemaphore(device, &signal);
			return VK_ERROR_OUT_OF_DEVICE_MEMORY;
		}
		return original(device, info, sets);
	}
};

#if defined(ANYPS5_KYTY)
struct RetirementWaitProbe {
	PFN_vkWaitSemaphores original = VULKAN_HPP_DEFAULT_DISPATCHER.vkWaitSemaphores;
	inline static RetirementWaitProbe* active = nullptr;
	uint32_t calls = 0;
	uint64_t tick = 0;
	uint64_t timeout = 0;
	bool complete = false;

	RetirementWaitProbe() {
		active = this;
		VULKAN_HPP_DEFAULT_DISPATCHER.vkWaitSemaphores = Wait;
	}
	~RetirementWaitProbe() {
		VULKAN_HPP_DEFAULT_DISPATCHER.vkWaitSemaphores = original;
		active = nullptr;
	}

	static VKAPI_ATTR VkResult VKAPI_CALL Wait(VkDevice device, const VkSemaphoreWaitInfo* info, uint64_t timeout) {
		auto& probe = *active;
		++probe.calls;
		probe.tick = info->pValues[0];
		probe.timeout = timeout;
		if (!probe.complete) return VK_TIMEOUT;
		const VkSemaphoreSignalInfo signal {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, info->pSemaphores[0],
		                                    probe.tick};
		const auto result = VULKAN_HPP_DEFAULT_DISPATCHER.vkSignalSemaphore(device, &signal);
		return result == VK_SUCCESS ? probe.original(device, info, timeout) : result;
	}
};

bool CheckSubmittedRetirement(DescriptorHeap& heap, MasterSemaphore& timeline, vk::DescriptorSetLayout layout) {
	using Access = DescriptorPoolOversizeTestAccess;
	RetirementWaitProbe probe;
	if (Access::Reclaim(heap) != 0 || probe.calls != 0) return false;
	const auto tick = timeline.NextTick();
	if (Access::Reclaim(heap) != 0 || probe.calls != 0) return false;
	timeline.NoteSubmitted(tick, {}, {});
	if (Access::Reclaim(heap) != 0 || probe.calls != 1 || probe.tick != tick || probe.timeout == 0 ||
	    probe.timeout > 25'000'000 || Access::OneShots(heap) != 1) return false;
	probe.complete = true;
	const FailExactAllocation inject_failure;
	return Access::FinalOneShot(heap, layout) && FailExactAllocation::calls == 2 && probe.calls == 2 &&
	       probe.tick == tick && Access::OneShots(heap) == 1 && Access::LastOneShotTick(heap) == timeline.CurrentTick();
}
#endif
constexpr uint32_t OversizeCount = Libs::Graphics::DescriptorHeap::MaxSampledImages + 16u;

bool BudgetFits(const vk::PhysicalDeviceLimits& limits, uint32_t count) {
	Libs::Graphics::ShaderModule module;
	module.info.bindings.descriptor_mask =
	    (uint64_t {1} << Libs::Graphics::ShaderRecompiler::IR::FirstImageBinding) |
	    (uint64_t {1} << static_cast<uint32_t>(Libs::Graphics::ShaderRecompiler::IR::DescriptorBindingKind::Buffers));
	module.info.bindings.descriptor_counts[Libs::Graphics::ShaderRecompiler::IR::FirstImageBinding] = count;
	module.info.bindings.descriptor_counts[static_cast<size_t>(Libs::Graphics::ShaderRecompiler::IR::DescriptorBindingKind::Buffers)] = 1;
	const std::array<const Libs::Graphics::ShaderModule*, 1> stages {&module};
	return Libs::Graphics::PipelineCacheTestAccess::Fits(limits, stages);
}

int TestBudget() {
	vk::PhysicalDeviceLimits limits {};
	limits.maxDescriptorSetSampledImages      = OversizeCount;
	limits.maxPerStageDescriptorSampledImages = OversizeCount;
	limits.maxPerStageResources               = OversizeCount + 1u;
	if (!BudgetFits(limits, Libs::Graphics::DescriptorHeap::MaxSampledImages)) {
		std::fputs("kyty_shim_descriptor_pool_budget: FAILED default-size layout was refused\n", stderr);
		return 1;
	}
	if (!BudgetFits(limits, OversizeCount)) {
		std::fputs("kyty_shim_descriptor_pool_budget: FAILED device-supported oversize layout was refused\n", stderr);
		return 1;
	}
	if (BudgetFits(limits, OversizeCount + 1u)) {
		std::fputs("kyty_shim_descriptor_pool_budget: FAILED layout above device limit was accepted\n", stderr);
		return 1;
	}
	limits.maxDescriptorSetSampledImages = OversizeCount - 1u;
	if (BudgetFits(limits, OversizeCount)) {
		std::fputs("kyty_shim_descriptor_pool_budget: FAILED per-set limit was ignored\n", stderr);
		return 1;
	}
	limits.maxDescriptorSetSampledImages = OversizeCount;
	limits.maxPerStageDescriptorSampledImages = OversizeCount - 1u;
	if (BudgetFits(limits, OversizeCount)) {
		std::fputs("kyty_shim_descriptor_pool_budget: FAILED per-stage limit was ignored\n", stderr);
		return 1;
	}
	limits.maxPerStageDescriptorSampledImages = OversizeCount;
	limits.maxPerStageResources = OversizeCount;
	if (BudgetFits(limits, OversizeCount)) {
		std::fputs("kyty_shim_descriptor_pool_budget: FAILED resource limit was ignored\n", stderr);
		return 1;
	}
	std::puts("kyty_shim_descriptor_pool_budget: ok");
	return 0;
}

bool RequireVulkan() {
	const char* value = std::getenv("ANYPS5_REQUIRE_VULKAN");
	return value != nullptr && value[0] != '\0' && value[0] != '0';
}

int SkipOrFail(const char* reason) {
	std::fprintf(stderr, "kyty_shim_descriptor_pool_oversize: %s\n", reason);
	return RequireVulkan() ? 1 : 77;
}

}

int main(int argc, char** argv) {
	if (argc == 2 && std::strcmp(argv[1], "budget") == 0) return TestBudget();
	if (argc != 1) return 1;
	KytyShimTests::TestVulkanDevice vulkan;
	if (const char* reason = vulkan.Initialize(); reason != nullptr) {
		return SkipOrFail(reason);
	}

	const auto& limits = vulkan.graphics.GetPhysicalDeviceProperties().limits;
	if (limits.maxDescriptorSetSampledImages < OversizeCount ||
	    limits.maxPerStageDescriptorSampledImages < OversizeCount) {
		std::fprintf(stderr,
		             "kyty_shim_descriptor_pool_oversize: device sampled image limit (%u / %u) below %u\n",
		             limits.maxDescriptorSetSampledImages, limits.maxPerStageDescriptorSampledImages,
		             OversizeCount);
		return 77;
	}
	if (limits.maxPerStageResources > OversizeCount && !BudgetFits(limits, OversizeCount)) {
		std::fputs("kyty_shim_descriptor_pool_oversize: FAILED graphics pipeline budget refused a device-supported layout\n", stderr);
		return 1;
	}

	const std::array bindings {
	    vk::DescriptorSetLayoutBinding {
	        .binding         = 0,
	        .descriptorType  = vk::DescriptorType::eSampledImage,
	        .descriptorCount = OversizeCount,
	        .stageFlags      = vk::ShaderStageFlagBits::eCompute,
	    },
	    vk::DescriptorSetLayoutBinding {
	        .binding         = 1,
	        .descriptorType  = vk::DescriptorType::eStorageBuffer,
	        .descriptorCount = 1,
	        .stageFlags      = vk::ShaderStageFlagBits::eCompute,
	    },
	};

	const vk::DescriptorSetLayoutCreateInfo layout_info {
	    .bindingCount = static_cast<uint32_t>(bindings.size()),
	    .pBindings    = bindings.data(),
	};
	vk::DescriptorSetLayout layout;
	if (vulkan.graphics.device.createDescriptorSetLayout(&layout_info, nullptr, &layout) !=
	    vk::Result::eSuccess) {
		std::fprintf(stderr,
		             "kyty_shim_descriptor_pool_oversize: FAILED createDescriptorSetLayout\n");
		return 1;
	}

	Libs::Graphics::DescriptorHeap::RegisterLayout(layout, bindings);

	int status = 0;
	{
		Libs::Graphics::MasterSemaphore master_semaphore(vulkan.graphics);
		Libs::Graphics::DescriptorHeap  heap(vulkan.graphics, master_semaphore);

		const auto regular_set = heap.Commit(layout);
		if (!regular_set || DescriptorPoolOversizeTestAccess::OneShots(heap) != 1 ||
		    heap.PendingOneShotSampledImagesUnderPressure() != 0) {
			std::fprintf(stderr,
			             "kyty_shim_descriptor_pool_oversize: FAILED oversized transient did not use an exact pool\n");
			status = 1;
		}
		const auto pool_count = MemoryTelemetry::live_objects<vk::DescriptorPool>.load();
		{
			const FailExactAllocation inject_failure;
			if (!heap.Commit(layout) || FailExactAllocation::calls != 2 ||
			    DescriptorPoolOversizeTestAccess::OneShots(heap) != 1 ||
			    MemoryTelemetry::live_objects<vk::DescriptorPool>.load() != pool_count + 1) {
				std::fprintf(stderr,
				             "kyty_shim_descriptor_pool_oversize: FAILED pooled fallback or failed exact pool cleanup\n");
				status = 1;
			}
		}
		if (heap.PendingOneShotSampledImagesUnderPressure() != OversizeCount ||
		    heap.PendingOneShotSampledImagesUnderPressure() != 0 ||
		    DescriptorPoolOversizeTestAccess::OneShots(heap) != 1) {
			std::fprintf(stderr,
			             "kyty_shim_descriptor_pool_oversize: FAILED allocation pressure did not request one boundary retirement below the budget\n");
			status = 1;
		}
		heap.TrimCompletedPools();
		if (DescriptorPoolOversizeTestAccess::OneShots(heap) != 1) {
			std::fprintf(stderr, "kyty_shim_descriptor_pool_oversize: FAILED exact pool reclaimed before completion\n");
			status = 1;
		}
		const auto retired_tick = master_semaphore.NextTick();
		{
			const FailExactAllocation inject_failure(master_semaphore.Handle(), retired_tick);
			if (!heap.Commit(layout) || FailExactAllocation::calls != 2 ||
			    FailExactAllocation::signal_result != VK_SUCCESS ||
			    DescriptorPoolOversizeTestAccess::OneShots(heap) != 1 ||
			    DescriptorPoolOversizeTestAccess::LastOneShotTick(heap) != master_semaphore.CurrentTick()) {
				std::fprintf(stderr,
				             "kyty_shim_descriptor_pool_oversize: FAILED exact retry after reclaiming a completed pool\n");
				status = 1;
			}
		}

#if defined(ANYPS5_KYTY)
		if (!CheckSubmittedRetirement(heap, master_semaphore, layout)) {
			std::fprintf(stderr, "kyty_shim_descriptor_pool_oversize: FAILED bounded submitted retirement retry\n");
			status = 1;
		}
#endif
		constexpr uint64_t PressureSets = 4;
		for (uint64_t i = 1; i < PressureSets; ++i) {
			if (!heap.Commit(layout)) {
				std::fprintf(stderr, "kyty_shim_descriptor_pool_oversize: FAILED exact pool for pressure probe\n");
				status = 1;
				break;
			}
		}
		if (heap.PendingOneShotSampledImagesUnderPressure() != PressureSets * OversizeCount) {
			std::fprintf(stderr, "kyty_shim_descriptor_pool_oversize: FAILED unsubmitted exact pools did not signal pressure\n");
			status = 1;
		}
		const auto persistent_set = heap.CommitPersistent(layout);
		if (!persistent_set) {
			std::fprintf(stderr,
			             "kyty_shim_descriptor_pool_oversize: FAILED CommitPersistent returned null set\n");
			status = 1;
		}

		const vk::SemaphoreSignalInfo signal_info {
		    .semaphore = master_semaphore.Handle(),
		    .value     = master_semaphore.CurrentTick(),
		};
		if (vulkan.graphics.device.signalSemaphore(&signal_info) != vk::Result::eSuccess) {
			std::fprintf(stderr,
			             "kyty_shim_descriptor_pool_oversize: FAILED signalSemaphore\n");
			status = 1;
		}
		if (heap.PendingOneShotSampledImagesUnderPressure() != 0 ||
		    DescriptorPoolOversizeTestAccess::OneShots(heap) != 0) {
			std::fprintf(stderr, "kyty_shim_descriptor_pool_oversize: FAILED completed exact pool was retained\n");
			status = 1;
		}
	}

	vulkan.graphics.device.destroyDescriptorSetLayout(layout, nullptr);
	if (status == 0) {
		std::printf("kyty_shim_descriptor_pool_oversize: ok\n");
	}
	return status;
}
