#ifndef CORE_LIBS_PRX_LIBSCEVIDEOOUT_SRC_DISPLAYRESOLUTION_HPP
#define CORE_LIBS_PRX_LIBSCEVIDEOOUT_SRC_DISPLAYRESOLUTION_HPP

#include <cstdint>
#include <optional>

namespace VideoOutDisplayResolution {

inline constexpr std::uint32_t Resolution1080p = 1;
inline constexpr std::uint32_t Resolution2160p = 2;
inline constexpr std::uint32_t Attribute3ReceivesVideoOutInfo = 0x4u;

inline std::uint32_t Select(std::optional<std::uint32_t> configured, bool hasParamJson,
                            std::optional<std::uint32_t> attribute3, std::uint32_t hostResolution) {
    if (configured.has_value()) return *configured;
    if (hasParamJson && attribute3.has_value() &&
        (*attribute3 & Attribute3ReceivesVideoOutInfo) == 0) {
        return Resolution2160p;
    }
    return hostResolution;
}

}

#endif
