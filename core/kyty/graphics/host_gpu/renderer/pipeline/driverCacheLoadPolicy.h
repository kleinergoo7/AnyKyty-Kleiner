#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_DRIVERCACHELOADPOLICY_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINE_DRIVERCACHELOADPOLICY_H_

#include <cstdint>

namespace Libs::Graphics {

// Decision made by InitializeDriverCache before it allocates a payload buffer
// for vkCreatePipelineCache. Pure so it can be tested without a Vulkan device.
enum class DriverCacheLoadAction : std::uint8_t {
	Load,
	SkipDisabled,
	SkipOversize,
};

struct DriverCacheLoadPolicy {
	std::uint64_t limit = 0; // largest serialized payload we are willing to read and load
};

[[nodiscard]] inline constexpr DriverCacheLoadAction ClassifyDriverCacheLoad(
    std::uint64_t payload_bytes, const DriverCacheLoadPolicy& policy) {
	// A zero limit is the explicit "start empty and keep the file intact" mode.
	if (policy.limit == 0) return DriverCacheLoadAction::SkipDisabled;
	if (payload_bytes > policy.limit) return DriverCacheLoadAction::SkipOversize;
	return DriverCacheLoadAction::Load;
}

// vkCreatePipelineCache needs one contiguous initialData blob: the Vulkan API
// has no entry iterator, and a truncated blob is not valid input. Bounding the
// payload before allocation is therefore the only safe way to cap its host
// memory cost; the driver still keeps its own copy of the accepted blob.
static_assert(ClassifyDriverCacheLoad(0, {.limit = 0}) == DriverCacheLoadAction::SkipDisabled);
static_assert(ClassifyDriverCacheLoad(0, {.limit = 1}) == DriverCacheLoadAction::Load);
static_assert(ClassifyDriverCacheLoad(1, {.limit = 1}) == DriverCacheLoadAction::Load);
static_assert(ClassifyDriverCacheLoad(2, {.limit = 1}) == DriverCacheLoadAction::SkipOversize);

} // namespace Libs::Graphics

#endif
