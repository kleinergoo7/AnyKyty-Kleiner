#ifndef KYTY_GRAPHICS_PRESENTATION_WINDOW_PRESENT_FILTER_H_
#define KYTY_GRAPHICS_PRESENTATION_WINDOW_PRESENT_FILTER_H_

#include <vulkan/vulkan.hpp>

namespace Libs::Graphics {

struct PresentFilterPlan {
	bool fsr         = false;
	bool native_rcas = false;
	bool native_cmaa2 = false;

	[[nodiscard]] bool UsesFilter() const { return fsr || native_rcas || native_cmaa2; }
};

// Chooses the host presentation filter for one source frame.
//
// A guest FSR window is a request from the title to upscale a sub-rectangle.
// It is honoured when the host mode is unset or explicitly FSR.  The native
// 1:1 post filters (RCAS/CMAA2) must not override that request and must not run
// over a frame whose real content is only the guest window: doing so would
// present the quarter-size source as if it were native full-resolution
// content.  In those modes the frame falls back to the plain blit path.
//
// A full-size frame without a guest window is never upscaled merely because
// ANYPS5_UPSCALE=fsr; FSR only applies when the aspect-fit rectangle is larger
// than the source.
[[nodiscard]] inline PresentFilterPlan PlanPresentFilters(
    bool host_fsr, bool host_rcas, bool host_cmaa2, bool guest_window, bool has_source,
    bool convert_source, vk::Extent2D source, vk::Rect2D target_rect) {
	PresentFilterPlan plan;
	if (!has_source || convert_source) {
		return plan;
	}
	const bool needs_upscale =
	    target_rect.extent.width > source.width || target_rect.extent.height > source.height;
	const bool native_1_1 =
	    target_rect.extent.width == source.width && target_rect.extent.height == source.height;
	const bool honour_guest = guest_window && !host_cmaa2 && !host_rcas;
	plan.fsr                = honour_guest || (host_fsr && needs_upscale);
	plan.native_rcas        = host_rcas && native_1_1 && !guest_window;
	plan.native_cmaa2       = host_cmaa2 && native_1_1 && !guest_window;
	return plan;
}

}

#endif
