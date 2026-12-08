#ifndef CORE_LIBS_PRX_LIBSCEVIDEOOUT_SRC_DISPLAYRESOLUTION_HPP
#define CORE_LIBS_PRX_LIBSCEVIDEOOUT_SRC_DISPLAYRESOLUTION_HPP

#include <cstdint>
#include <optional>

namespace VideoOutDisplayResolution {

inline constexpr std::uint32_t Resolution1080p = 1;
inline constexpr std::uint32_t Resolution2160p = 2;
inline constexpr std::uint32_t Attribute3ReceivesVideoOutInfo = 0x4u;
inline constexpr std::uint32_t FourKWidth = 3840u;
inline constexpr std::uint32_t FourKHeight = 2160u;

// Mirrors the Kyty-native videoOut rule:
//   (ATTRIBUTE3 & 0x4) != 0 && host < 3840x2160 ? 1080p : 2160p.
// ATTRIBUTE3 comes from param.sfo when present, otherwise param.json; absence
// is 0, which selects 2160p exactly as the native backend does.
inline std::uint32_t Select(std::optional<std::uint32_t> configured,
                            std::optional<std::uint32_t> attribute3,
                            std::uint32_t hostWidth, std::uint32_t hostHeight) {
    if (configured.has_value()) return *configured;
    const auto value = attribute3.value_or(0u);
    if ((value & Attribute3ReceivesVideoOutInfo) != 0 && hostWidth < FourKWidth &&
        hostHeight < FourKHeight) {
        return Resolution1080p;
    }
    return Resolution2160p;
}

}

#endif
