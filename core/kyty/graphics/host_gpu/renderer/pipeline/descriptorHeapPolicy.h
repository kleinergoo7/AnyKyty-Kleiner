#ifndef ANYPS5_RENDERER_DESCRIPTOR_HEAP_POLICY_H_
#define ANYPS5_RENDERER_DESCRIPTOR_HEAP_POLICY_H_

// Pure retirement policy for DescriptorHeap, kept free of Vulkan so the
// pressure cases can be unit tested on a CPU-only host.
//
// Timeline semantics: `submitted` is the highest tick handed to vkQueueSubmit,
// `current` is the next tick that will be submitted, and `gpu` is the highest
// tick the GPU has signalled. A pool retired at a tick greater than `submitted`
// belongs to a command buffer that has not been submitted yet; waiting for it
// can never make progress.

#include <algorithm>
#include <cstdint>

namespace Libs::Graphics::DescriptorHeapPolicy {

struct Ticks {
	uint64_t gpu       = 0;
	uint64_t submitted = 0;
	uint64_t current   = 0;
};

// A pool can be retired by waiting only when its tick was already submitted
// and the GPU has not reached it yet.
[[nodiscard]] constexpr bool Waitable(uint64_t tick, const Ticks& ticks) noexcept {
	return ticks.gpu < tick && tick <= ticks.submitted && tick < ticks.current;
}

// A pool whose tick is above the last submitted tick has not reached the GPU
// queue. It must not be reset while the recording command buffer can still
// reference its descriptor sets.
[[nodiscard]] constexpr bool Unsubmitted(uint64_t tick, const Ticks& ticks) noexcept {
	return tick > ticks.submitted;
}

// A retired transient pool can be reset and reused only after the GPU reached
// its tick and when its descriptor sizes cover the demanded layout.
[[nodiscard]] constexpr bool Reusable(bool holds, uint64_t tick, const Ticks& ticks) noexcept {
	return holds && ticks.gpu >= tick;
}

// The boundary flush exists to turn pressure into a submitted tick. A pressure
// flag must request it even when no one-shot pool was created: the failing
// allocation may have been a regular transient pool.
[[nodiscard]] constexpr bool ShouldRetireAtBoundary(bool pressure, uint64_t sampled_images,
                                                    uint64_t budget) noexcept {
	return pressure || (budget != 0 && sampled_images >= budget);
}

// Return a non-zero reason for the boundary path even when the only evidence is
// the pressure flag, so callers do not treat "zero sampled images" as "no
// pressure".
[[nodiscard]] constexpr uint64_t BoundaryRetirementCount(bool pressure, uint64_t sampled_images) noexcept {
	return sampled_images != 0 ? sampled_images : (pressure ? 1u : 0u);
}

// A failed large-pool creation under pressure gets exactly one set from a pool
// sized for the demanded layout. Keeping the fallback to one set bounds the
// speculative descriptor memory while the next guest-operation boundary
// submits and retires the older pools.
inline constexpr uint32_t PressureFallbackMaxSets = 1;

} // namespace Libs::Graphics::DescriptorHeapPolicy

#endif // ANYPS5_RENDERER_DESCRIPTOR_HEAP_POLICY_H_
