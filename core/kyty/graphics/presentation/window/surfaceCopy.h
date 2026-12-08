#ifndef KYTY_GRAPHICS_PRESENTATION_WINDOW_SURFACE_COPY_H_
#define KYTY_GRAPHICS_PRESENTATION_WINDOW_SURFACE_COPY_H_

#include <algorithm>
#include <cmath>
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
	const auto source_width  = static_cast<double>(std::max(source.width, 1u));
	const auto source_height = static_cast<double>(std::max(source.height, 1u));
	const auto scale         = std::min(static_cast<double>(target.width) / source_width,
	                                    static_cast<double>(target.height) / source_height);
	const auto width         = std::clamp<uint32_t>(
	    static_cast<uint32_t>(std::llround(source_width * scale)), 1, target.width);
	const auto height        = std::clamp<uint32_t>(
	    static_cast<uint32_t>(std::llround(source_height * scale)), 1, target.height);
	return {{static_cast<int32_t>((target.width - width) / 2),
	         static_cast<int32_t>((target.height - height) / 2)},
	        {width, height}};
}

}

#endif
