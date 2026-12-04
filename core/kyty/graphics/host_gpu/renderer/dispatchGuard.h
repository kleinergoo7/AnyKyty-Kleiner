#ifndef ANYPS5_RENDERER_DISPATCH_GUARD_H_
#define ANYPS5_RENDERER_DISPATCH_GUARD_H_

// Bounds for compute dispatches whose group counts come from guest memory.
//
// Vulkan only guarantees a minimum for maxComputeWorkGroupCount; some AMD
// drivers report INT32_MAX for the X axis. Clamping an indirect command only to
// the device limit therefore does not bound the work: a garbage word in an
// indirect argument buffer can still ask for billions of groups and time out
// the graphics ring. These policy limits are deliberately far above any
// legitimate PS5 compute dispatch we have observed (a 4K image pass needs about
// 130k groups) but low enough that a corrupt count cannot run for minutes.

#include <algorithm>
#include <cstdint>

namespace Libs::Graphics::DispatchGuard {

inline constexpr uint32_t MaxGroupsPerAxis = 1u << 19u;     // 524,288
inline constexpr uint64_t MaxGroupsPerDispatch = 1u << 19u; // 524,288

struct Limits {
	uint32_t axis[3];
	uint64_t total;
};

[[nodiscard]] inline Limits MakeLimits(const uint32_t (&device)[3]) noexcept {
	Limits limits {};
	for (uint32_t i = 0; i < 3; ++i) {
		limits.axis[i] = std::max(1u, std::min(device[i], MaxGroupsPerAxis));
	}
	limits.total = MaxGroupsPerDispatch;
	return limits;
}

// True when the requested group counts are within every axis limit and their
// product is within the per-dispatch budget.
[[nodiscard]] inline bool Fits(uint32_t x, uint32_t y, uint32_t z, const Limits& limits) noexcept {
	if (x > limits.axis[0] || y > limits.axis[1] || z > limits.axis[2]) {
		return false;
	}
	if (x == 0 || y == 0 || z == 0) {
		return true;
	}
	const uint64_t budget = limits.total;
	if (x > budget) {
		return false;
	}
	const uint64_t after_x = budget / x;
	if (y > after_x) {
		return false;
	}
	const uint64_t after_y = after_x / y;
	return z <= after_y;
}

[[nodiscard]] inline bool Fits(uint32_t x, uint32_t y, uint32_t z) noexcept {
	const uint32_t device[3] {MaxGroupsPerAxis, MaxGroupsPerAxis, MaxGroupsPerAxis};
	return Fits(x, y, z, MakeLimits(device));
}

} // namespace Libs::Graphics::DispatchGuard

#endif // ANYPS5_RENDERER_DISPATCH_GUARD_H_
