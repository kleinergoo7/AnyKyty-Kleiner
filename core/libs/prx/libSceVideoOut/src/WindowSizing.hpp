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
    const auto boundsWidth = static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(usableWidth) * percent / 100);
    const auto boundsHeight = static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(usableHeight) * percent / 100);
    const auto fitted = AgcDriver::ComputeContainSize_nid_postfix(
        sourceWidth, sourceHeight, boundsWidth, boundsHeight, true);
    WindowExtent size {std::max(fitted.width, DisplayWindowMinimumWidth),
                       std::max(fitted.height, DisplayWindowMinimumHeight)};
    if (requested.has_value()) {
        size.width = std::max(static_cast<std::uint32_t>(requested->width),
                              DisplayWindowMinimumWidth);
        size.height = std::max(static_cast<std::uint32_t>(requested->height),
                               DisplayWindowMinimumHeight);
    }
    return size;
}

}

#endif
