#ifndef KYTY_GRAPHICS_PRESENTATION_WINDOW_SURFACE_COPY_H_
#define KYTY_GRAPHICS_PRESENTATION_WINDOW_SURFACE_COPY_H_

#include <algorithm>
#include <cstdint>
#include <vulkan/vulkan.hpp>

namespace Libs::Graphics {

[[nodiscard]] inline vk::ImageCopy PresentationCopy(vk::Extent2D surface, vk::Extent3D backing,
                                                    uint32_t level, uint32_t layer) {
	vk::ImageCopy copy {};
	copy.srcSubresource = vk::ImageSubresourceLayers {vk::ImageAspectFlagBits::eColor, level, layer, 1};
	copy.dstSubresource = vk::ImageSubresourceLayers {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	copy.extent = vk::Extent3D {std::min(surface.width, std::max(backing.width >> level, 1u)),
	                            std::min(surface.height, std::max(backing.height >> level, 1u)), 1};
	return copy;
}

[[nodiscard]] inline vk::Rect2D PresentationFitAspect(vk::Extent3D source, vk::Extent2D target) {
	if (target.width == 0 || target.height == 0) {
		return {{0, 0}, {0, 0}};
	}
	// Integer cross-multiplication with half-up rounding. This matches the
	// AspectFit contain helpers and avoids floating-point drift, whereas the
	// old swapchain-local FitAspect truncated (it could differ by one pixel on
	// odd extents).
	const uint64_t src_w = std::max(source.width, 1u);
	const uint64_t src_h = std::max(source.height, 1u);
	uint32_t       w     = target.width;
	uint32_t       h     = target.height;
	if (src_w * h > src_h * w) {
		h = std::max<uint32_t>(1, static_cast<uint32_t>((2 * src_h * w + src_w) / (2 * src_w)));
	} else {
		w = std::max<uint32_t>(1, static_cast<uint32_t>((2 * src_w * h + src_h) / (2 * src_h)));
	}
	return {{static_cast<int32_t>((target.width - w) / 2),
	         static_cast<int32_t>((target.height - h) / 2)},
	        {w, h}};
}

}

#endif
