#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"

#include "common/hackNotice.h"

#include <bit>

namespace Libs::Graphics {

bool PipelineCache::SampledDescriptorBudgetFits(const vk::PhysicalDeviceLimits& limits,
                                                std::span<const ShaderModule* const> stages) {
	using namespace ShaderRecompiler::IR;
	uint64_t total = 0;
	uint64_t total_images = 0;
	for (const auto* stage: stages) {
		if (stage == nullptr) continue;
		const auto& bindings = stage->info.bindings;
		const auto count = bindings.descriptor_counts[static_cast<size_t>(DescriptorBindingKind::Samplers)];
		total += count;
		if (count > limits.maxPerStageDescriptorSamplers || total > limits.maxDescriptorSetSamplers) {
			Common::HackNotice::Report("pipeline exceeds sampler descriptor budget", "PipelineCache",
			                           stage->info.shader_hash, total);
			return false;
		}
		uint64_t images = 0, resources = 0;
		for (auto mask = bindings.descriptor_mask; mask != 0; mask &= mask - 1u) {
			const auto index = std::countr_zero(mask);
			const auto kind = static_cast<DescriptorBindingKind>(index);
			if (kind != DescriptorBindingKind::Samplers) resources += bindings.descriptor_counts[index];
			if (ImageBindingResourceClass(kind) == ImageResourceClass::Sampled) images += bindings.descriptor_counts[index];
		}
		total_images += images;
		if (images > limits.maxPerStageDescriptorSampledImages || total_images > limits.maxDescriptorSetSampledImages ||
		    resources > limits.maxPerStageResources) {
			Common::HackNotice::Report("pipeline exceeds image or stage resource budget", "PipelineCache",
			                           stage->info.shader_hash, total_images);
			return false;
		}
	}
	return true;
}

}
