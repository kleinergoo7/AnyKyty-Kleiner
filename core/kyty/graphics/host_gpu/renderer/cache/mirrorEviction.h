#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_MIRROREVICTION_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_CACHE_MIRROREVICTION_H_

#include <algorithm>
#include <cstdint>

namespace Libs::Graphics {

struct MirrorEviction {
	static constexpr uint64_t MiB      = uint64_t {1} << 20u;
	static constexpr uint64_t Margin   = 256 * MiB;
	static constexpr uint64_t MaxBytes = 512 * MiB;
	static constexpr uint32_t YoungMs  = 3'000;
	static constexpr int64_t  CheckNs  = 1'000'000'000;

	[[nodiscard]] static constexpr uint32_t Stamp(int64_t since_ns) noexcept {
		const auto ms = std::max<int64_t>(since_ns, 0) / 1'000'000;
		return static_cast<uint32_t>(std::min<int64_t>(ms, int64_t {UINT32_MAX} - 1)) + 1u;
	}

	[[nodiscard]] static constexpr uint32_t OlderThan(uint32_t stamp) noexcept { return stamp > YoungMs ? stamp - YoungMs : 0u; }

	[[nodiscard]] static constexpr uint64_t Wanted(uint64_t usage, uint64_t target) noexcept {
		if (target == 0 || usage + Margin <= target) return 0;
		return std::min(usage + Margin - target, MaxBytes);
	}
};

}

#endif
