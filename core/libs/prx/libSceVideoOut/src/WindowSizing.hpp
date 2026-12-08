#ifndef CORE_LIBS_PRX_LIBSCEVIDEOOUT_SRC_WINDOWSIZING_HPP
#define CORE_LIBS_PRX_LIBSCEVIDEOOUT_SRC_WINDOWSIZING_HPP

#include "prx/libSceAgcDriver/Execution/include/AspectFit.hpp"
#include "prx/libSceVideoOut/include/DisplayWindow.hpp"
#include "prx/libSceVideoOut/include/HostFullscreen.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>

namespace VideoOutWindowSizing {

struct WindowExtent {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

inline WindowExtent Initial(std::uint32_t sourceWidth, std::uint32_t sourceHeight,
                            std::uint32_t usableWidth, std::uint32_t usableHeight,
                            std::uint32_t percent,
                            const std::optional<HostWindowSize>& requested) {
    if (requested.has_value()) {
        // Apply the user override before touching the display bounds, so a
        // zero/tiny bounds value cannot throw before the override is used.
        WindowExtent requestedSize;
        requestedSize.width = std::max(static_cast<std::uint32_t>(requested->width),
                                       DisplayWindowMinimumWidth);
        requestedSize.height = std::max(static_cast<std::uint32_t>(requested->height),
                                        DisplayWindowMinimumHeight);
        return requestedSize;
    }
    const auto boundsWidth = static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(usableWidth) * percent / 100);
    const auto boundsHeight = static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(usableHeight) * percent / 100);
    const auto fitted = AgcDriver::ComputeContainSize_nid_postfix(
        sourceWidth, sourceHeight, boundsWidth, boundsHeight, true);
    WindowExtent size {fitted.width, fitted.height};
    // Grow the fitted extent uniformly to meet the minimum window size. Clamping
    // each axis independently would distort the initial window on a display
    // smaller than the minimum.
    if (size.width < DisplayWindowMinimumWidth || size.height < DisplayWindowMinimumHeight) {
        const auto w = static_cast<std::uint64_t>(size.width);
        const auto h = static_cast<std::uint64_t>(size.height);
        const auto minW = static_cast<std::uint64_t>(DisplayWindowMinimumWidth);
        const auto minH = static_cast<std::uint64_t>(DisplayWindowMinimumHeight);
        if (minW * h >= minH * w) {
            size.width = DisplayWindowMinimumWidth;
            size.height = std::max<std::uint32_t>(
                DisplayWindowMinimumHeight,
                static_cast<std::uint32_t>((h * minW + w - 1) / w));
        } else {
            size.height = DisplayWindowMinimumHeight;
            size.width = std::max<std::uint32_t>(
                DisplayWindowMinimumWidth,
                static_cast<std::uint32_t>((w * minH + h - 1) / h));
        }
    }
    return size;
}

}

#endif
