#ifndef EMULATOR_SRC_GRAPHICS_GUEST_GPU_LABELORDER_H_
#define EMULATOR_SRC_GRAPHICS_GUEST_GPU_LABELORDER_H_

#include <cstddef>
#include <cstdint>

namespace Libs::Graphics::LabelOrder {

struct Facts {
	bool deferable      = false;
	bool gpu_page       = false;
	bool around_enabled = false;
	bool clock          = false;
};

enum class Route : uint8_t { Defer, TryGpu, Drain };

enum class Reason : uint8_t {
	NotDeferable,
	Clock,
	AroundOff,
	GpuLabelUnavailable,
	Count
};

inline constexpr size_t ReasonCount = static_cast<size_t>(Reason::Count);

[[nodiscard]] constexpr Route Current(const Facts& facts) noexcept {
	if (!facts.deferable) {
		return Route::Drain;
	}
	if (!facts.gpu_page) {
		return Route::Defer;
	}
	return facts.around_enabled && !facts.clock ? Route::TryGpu : Route::Drain;
}

[[nodiscard]] constexpr Reason DrainReason(const Facts& facts) noexcept {
	if (!facts.deferable) {
		return Reason::NotDeferable;
	}
	if (facts.clock) {
		return Reason::Clock;
	}
	if (!facts.around_enabled) {
		return Reason::AroundOff;
	}
	return Reason::GpuLabelUnavailable;
}

}

#endif
