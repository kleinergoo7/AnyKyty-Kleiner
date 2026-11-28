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
		return PipelineCache::SampledDescriptorBudgetFits(limits, stages);
	}
};

}

namespace {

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
	    limits.maxPerStageDescriptorSampledImages < OversizeCount ||
	    limits.maxPerStageResources <= OversizeCount) {
		std::fprintf(stderr,
		             "kyty_shim_descriptor_pool_oversize: device sampled image or resource limit (%u / %u / %u) cannot fit %u images and one buffer\n",
		             limits.maxDescriptorSetSampledImages, limits.maxPerStageDescriptorSampledImages,
		             limits.maxPerStageResources, OversizeCount);
		return 77;
	}
	if (!BudgetFits(limits, OversizeCount)) {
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
		if (!regular_set) {
			std::fprintf(stderr,
			             "kyty_shim_descriptor_pool_oversize: FAILED Commit returned null set\n");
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
	}

	vulkan.graphics.device.destroyDescriptorSetLayout(layout, nullptr);
	if (status == 0) {
		std::printf("kyty_shim_descriptor_pool_oversize: ok\n");
	}
	return status;
}
