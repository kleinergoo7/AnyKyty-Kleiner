#pragma once

#include "graphics/host_gpu/renderer/pipeline/pipelineStoreTypes.h"
#include "graphics/host_gpu/renderer/render.h"

namespace Libs::Graphics {

struct RenderExecutorTestAccess {
	static void Reset(RenderExecutor& executor) { executor.ResetBindings(); }
	static void BindRenderTarget(RenderExecutor& executor, ImageId id) {
		(void)executor.BindRenderTarget(id);
	}
	static void PrepareColorTargets(RenderExecutor& executor, std::span<RenderColorInfo> colors) {
		executor.PrepareGraphicsBindings({}, colors);
	}
	static size_t RingSets(const RenderExecutor& executor, const ShaderModule& module) {
		return executor.m_table_states.at(&module.info).ring.size();
	}
	static void TrimTableBindings(RenderExecutor& executor) {
		(void)executor.TrimTableBindings();
	}
	static void ReserveTableBindingSlots(RenderExecutor& executor, const ShaderModule& module, size_t capacity) {
		const auto reserve_slots = [capacity](auto& state) {
			if constexpr (requires { state.values; }) {
				state.values.reserve(capacity);
			} else {
				state.slots.reserve(capacity);
			}
		};
		reserve_slots(executor.m_table_states.at(&module.info));
	}
	static void AgeTableBindings(RenderExecutor& executor, const ShaderModule& recent, uint64_t preparations) {
		executor.m_table_prepare_stamp += preparations;
		executor.m_table_states.at(&recent.info).last_prepared = executor.m_table_prepare_stamp;
	}
	static bool HasTableBinding(const RenderExecutor& executor, const ShaderModule& module) {
		return executor.m_table_states.contains(&module.info);
	}
};

}
