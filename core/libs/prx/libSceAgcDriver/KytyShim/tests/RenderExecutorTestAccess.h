#pragma once

#include "graphics/host_gpu/renderer/pipeline/pipelineStoreTypes.h"
#include "graphics/host_gpu/renderer/render.h"

namespace Libs::Graphics {

struct RenderExecutorTestAccess {
	static void Reset(RenderExecutor& executor) { executor.ResetBindings(); }
	static size_t RingSets(const RenderExecutor& executor, const ShaderModule& module) {
		return executor.m_table_states.at(&module.info).ring.size();
	}
	static size_t TableStateBytes(size_t values, size_t slots, bool slot_set, size_t ring, uint32_t watched) {
		RenderExecutor::TableBindingState state;
		state.values.resize(values);
		state.slot_infos.resize(slots);
		if (slot_set) {
			state.slot_set = vk::DescriptorSet(reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(1)));
		}
		state.ring.resize(ring);
		state.watch.Begin(watched);
		return RenderExecutor::TableStateBytes(state);
	}
};

}
