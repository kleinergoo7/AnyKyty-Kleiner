#pragma once

#include "graphics/host_gpu/renderer/pipeline/pipelineStoreTypes.h"
#include "graphics/host_gpu/renderer/render.h"

namespace Libs::Graphics {

struct RenderExecutorTestAccess {
	static void Reset(RenderExecutor& executor) { executor.ResetBindings(); }
	static bool ReuseTexture(RenderExecutor& executor, TextureDescDerivation& lookup,
	                         TextureBinding& binding) {
		return executor.ReuseTextureLookup(lookup, binding);
	}
	static size_t RingSets(const RenderExecutor& executor, const ShaderModule& module) {
		return executor.m_table_states.at(&module.info).ring.size();
	}
	static size_t TableStates(const RenderExecutor& executor) { return executor.m_table_states.size(); }
	static bool   RuntimeTablesFit(RenderExecutor& executor, const ShaderStageRuntime& stage) {
		return executor.RuntimeTablesFit(stage);
	}
	static vk::DescriptorSet RuntimeTableSet(const RenderExecutor& executor) { return executor.m_runtime_table_set; }
	static void              RecreateRuntimeTableImage(RenderExecutor& executor) {
		if (!executor.m_runtime_table_serials.empty()) executor.m_runtime_table_serials.back() ^= 1u;
	}
	static size_t TableStateBytesTotal(const RenderExecutor& executor) {
		size_t bytes = 0;
		for (const auto& [program, state]: executor.m_table_states) bytes += RenderExecutor::TableStateBytes(state);
		return bytes;
	}
	static size_t TableStateBytes(size_t values, size_t slots, uint64_t set_descriptors, size_t ring,
	                              uint64_t ring_descriptors, uint32_t watched) {
		RenderExecutor::TableBindingState state;
		state.values.resize(values);
		state.slot_infos.resize(slots);
		if (set_descriptors != 0) {
			state.slot_set = vk::DescriptorSet(reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(1)));
			state.slot_set_descriptors = set_descriptors;
		}
		state.ring.resize(ring);
		for (auto& entry: state.ring) entry.descriptors = ring_descriptors;
		state.watch.Begin(watched);
		return RenderExecutor::TableStateBytes(state);
	}
};

}
