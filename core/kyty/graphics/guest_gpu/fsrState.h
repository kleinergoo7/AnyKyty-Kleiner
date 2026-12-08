#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_FSRSTATE_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_FSRSTATE_H_

#include <array>
#include <atomic>
#include <cstdint>

namespace Libs::Graphics::HW {

struct FsrRect {
	uint32_t left   = 0;
	uint32_t top    = 0;
	uint32_t right  = 0;
	uint32_t bottom = 0;

	[[nodiscard]] bool Valid() const { return right > left && bottom > top; }
	[[nodiscard]] uint32_t Width() const { return Valid() ? right - left : 0; }
	[[nodiscard]] uint32_t Height() const { return Valid() ? bottom - top : 0; }
};

struct FsrState {
	uint32_t                enable      = 0;
	std::array<uint32_t, 2> recursions {};
	uint32_t                window_left  = 0;
	uint32_t                window_right = 0;
	std::array<uint32_t, 4> control_points_x {};
	std::array<uint32_t, 4> control_points_y {};
	std::array<uint32_t, 2> alpha_x {};
	std::array<uint32_t, 2> alpha_y {};

	// The window is a per-frame request.  Every write that can arm or change it
	// advances this revision, so a consumer can tell a freshly written window
	// from one it already used without mutating the live command-processor
	// context.
	uint64_t window_revision = 0;
	// Guest target extent observed when the window was published.  Zero means
	// the producer did not know it; a later frame with a different extent then
	// must not reuse the window.
	uint32_t target_width  = 0;
	uint32_t target_height = 0;

	[[nodiscard]] bool Enabled() const { return enable != 0; }
	[[nodiscard]] uint64_t WindowRevision() const { return window_revision; }

	void Reset() { *this = {}; }

	void SetEnable(uint32_t value) {
		enable = value;
		TouchWindow();
	}
	void SetRecursion(uint32_t index, uint32_t value) {
		if (index < recursions.size()) recursions[index] = value;
	}
	void SetWindowLeft(uint32_t value) {
		window_left = value;
		TouchWindow();
	}
	void SetWindowRight(uint32_t value) {
		window_right = value;
		TouchWindow();
	}
	void SetControlPointX(uint32_t index, uint32_t value) {
		if (index < control_points_x.size()) control_points_x[index] = value;
		TouchWindow();
	}
	void SetControlPointY(uint32_t index, uint32_t value) {
		if (index < control_points_y.size()) control_points_y[index] = value;
		TouchWindow();
	}
	void SetAlphaX(uint32_t index, uint32_t value) {
		if (index < alpha_x.size()) alpha_x[index] = value;
		TouchWindow();
	}
	void SetAlphaY(uint32_t index, uint32_t value) {
		if (index < alpha_y.size()) alpha_y[index] = value;
		TouchWindow();
	}
	void SetTargetExtent(uint32_t width, uint32_t height) {
		target_width  = width;
		target_height = height;
	}

	// The FSR window is the source rectangle the scan converter upscales into
	// the current target.  WINDOW_LEFT/RIGHT are pixel columns; the four left
	// control points carry the pixel rows.  A state with no valid bounds (or
	// one that already covers the target) leaves the current path untouched.
	[[nodiscard]] FsrRect Window(uint32_t target_width, uint32_t target_height) const {
		FsrRect rect {};
		if (!Enabled() || target_width == 0 || target_height == 0 ||
		    window_right <= window_left || window_right > target_width) {
			return rect;
		}
		uint32_t top    = target_height;
		uint32_t bottom = 0;
		bool     any    = false;
		for (const auto y: control_points_y) {
			if (y <= target_height) {
				top    = y < top ? y : top;
				bottom = y > bottom ? y : bottom;
				any    = true;
			}
		}
		if (!any || bottom <= top) {
			top    = 0;
			bottom = static_cast<uint32_t>(
			    (static_cast<uint64_t>(window_right - window_left) * target_height) /
			    target_width);
		}
		if (bottom > target_height) {
			bottom = target_height;
		}
		rect.left   = window_left;
		rect.top    = top;
		rect.right  = window_right;
		rect.bottom = bottom;
		if (!rect.Valid() || (rect.Width() >= target_width && rect.Height() >= target_height)) {
			return {};
		}
		return rect;
	}

private:
	void TouchWindow() {
		// Process-wide so a context reset or a restored context cannot hand out
		// a revision that a latch already consumed.  Zero means "never written".
		static std::atomic<uint64_t> next_revision {1};
		window_revision = next_revision.fetch_add(1, std::memory_order_relaxed);
		if (window_revision == 0) {
			window_revision = next_revision.fetch_add(1, std::memory_order_relaxed);
		}
	}
};

// Consumes a published FSR window at most once per revision.  The presenter
// uses this instead of reading the latched snapshot directly: a window written
// for the loading frame cannot silently upscale later frames that do not write
// the registers again.  A frame whose extent differs from the extent observed
// when the window was written also drops the request instead of rescaling the
// old geometry into the new target.
class FsrWindowLatch {
public:
	[[nodiscard]] FsrRect Take(const FsrState& state, uint32_t target_width,
	                           uint32_t target_height) {
		if (!state.Enabled()) {
			return {};
		}
		const auto revision = state.WindowRevision();
		if (revision == 0 || revision <= m_consumed_revision) {
			return {};
		}
		m_consumed_revision = revision;
		if (state.target_width > 1 && state.target_height > 1 &&
		    (state.target_width != target_width || state.target_height != target_height)) {
			return {};
		}
		return state.Window(target_width, target_height);
	}

	void Reset() { m_consumed_revision = 0; }
	[[nodiscard]] uint64_t ConsumedRevision() const { return m_consumed_revision; }

private:
	uint64_t m_consumed_revision = 0;
};

}

#endif
