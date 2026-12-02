#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace Libs::Graphics {

SampledDescriptorDemand SampledDescriptorDemandOf(std::span<const ShaderModule* const> stages) {
	using namespace ShaderRecompiler::IR;
	SampledDescriptorDemand demand;
	for (const auto* stage: stages) {
		if (stage == nullptr) continue;
		const auto&    bindings = stage->info.bindings;
		const uint64_t samplers = bindings.descriptor_counts[static_cast<size_t>(DescriptorBindingKind::Samplers)];
		uint64_t       images = 0, resources = 0;
		for (auto mask = bindings.descriptor_mask; mask != 0; mask &= mask - 1u) {
			const auto index = std::countr_zero(mask);
			const auto kind  = static_cast<DescriptorBindingKind>(index);
			if (kind != DescriptorBindingKind::Samplers) resources += bindings.descriptor_counts[index];
			if (ImageBindingResourceClass(kind) == ImageResourceClass::Sampled) images += bindings.descriptor_counts[index];
		}
		if (demand.shader_hash == 0 || images > demand.stage_sampled_images) demand.shader_hash = stage->info.shader_hash;
		demand.samplers += samplers;
		demand.sampled_images += images;
		demand.stage_samplers       = std::max(demand.stage_samplers, samplers);
		demand.stage_sampled_images = std::max(demand.stage_sampled_images, images);
		demand.stage_resources      = std::max(demand.stage_resources, resources);
		demand.heap                 = demand.heap || stage->info.info.uses_image_heap;
		demand.runtime_tables       = demand.runtime_tables || bindings.UsesRuntimeTables();
	}
	return demand;
}

std::optional<SampledDescriptorOverrun> SampledDescriptorsOverrun(const SampledDescriptorDemand& demand,
                                                                  const SampledDescriptorLimits& limits) {
	const auto& plain  = limits.plain;
	const auto  heap   = demand.heap ? limits.heap_images : 0u;
	const auto  tables = demand.runtime_tables ? limits.runtime_table_images : 0u;
	const struct {
		bool        samplers;
		const char* limit;
		uint64_t    needed;
		uint64_t    allowed;
		bool        applies;
	} checks[] = {
	    {true, "samplers per stage", demand.stage_samplers, plain.maxPerStageDescriptorSamplers, true},
	    {true, "samplers per set", demand.samplers, plain.maxDescriptorSetSamplers, true},
	    {false, "run-time image tables, which the device does not provide", 1u, limits.runtime_table_images != 0u ? 1u : 0u,
	     demand.runtime_tables},
	    {false, "sampled images per stage", demand.stage_sampled_images + tables, plain.maxPerStageDescriptorSampledImages, true},
	    {false, "sampled images per set", demand.sampled_images + tables, plain.maxDescriptorSetSampledImages, true},
	    {false, "resources per stage", demand.stage_resources + tables, plain.maxPerStageResources, true},
	    {false, "sampled images per pipeline layout with update after bind next to the image heap",
	     demand.sampled_images + tables + heap, limits.heap_set_images, demand.heap},
	    {false, "sampled images per stage with update after bind next to the image heap",
	     demand.stage_sampled_images + tables + heap, limits.heap_stage_images, demand.heap},
	    {false, "resources per stage with update after bind next to the image heap",
	     demand.stage_resources + tables + heap + (demand.heap ? 1u : 0u), limits.heap_stage_resources, demand.heap},
	};
	for (const auto& check: checks) {
		if (check.applies && check.needed > check.allowed) {
			return SampledDescriptorOverrun {.samplers    = check.samplers,
			                                 .limit       = check.limit,
			                                 .shader_hash = demand.shader_hash,
			                                 .total       = check.needed,
			                                 .allowed     = check.allowed};
		}
	}
	return std::nullopt;
}

std::optional<SampledDescriptorOverrun> SampledDescriptorsOverrun(std::span<const ShaderModule* const> stages,
                                                                  const SampledDescriptorLimits&       limits) {
	return SampledDescriptorsOverrun(SampledDescriptorDemandOf(stages), limits);
}

}
