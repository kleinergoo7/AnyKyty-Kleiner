// Per-group extent regression: a title may register a small frontend set (for
// example 960x540) and a full-size set (1920x1080) on the same video-out port.
// The flip/present path resolves the group from the flipped buffer and calls
// DescribeVideoOutBuffer(buffer, group), so that function must always report the
// group's own extent and never a port-wide or "last registered" extent.
//
// This is a pure CPU test: it exercises the exact function the present path
// uses, without opening a video-out port or a Vulkan device.

#include "prx/libSceVideoOut/include/VideoOutDriver.hpp"
#include "SceTypes.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {

constexpr std::uint64_t PixelFormat = 0x8000000022000000ull;
constexpr std::uint64_t BufferAddress = 0x1'0000'0000ull; // 64 KiB aligned

void Require(bool value, const char* what) {
    if (value) return;
    std::fprintf(stderr, "guest_video_out_buffer_groups: %s\n", what);
    std::abort();
}

BufferAttributeGroup MakeGroup(std::uint32_t width, std::uint32_t height) {
    BufferAttributeGroup group {};
    group.attribute.pixel_format = PixelFormat;
    group.attribute.tiling_mode = 0;
    group.attribute.aspect_ratio = 0;
    group.attribute.width = width;
    group.attribute.height = height;
    group.attribute.pitch_in_pixel = 0;
    group.attribute.option = VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_NONE;
    group.category = VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_UNCOMPRESSED;
    group.occupied = true;
    return group;
}

VideoOutBuffer MakeBuffer(int group_index) {
    VideoOutBuffer buffer {};
    buffer.groupIndex = group_index;
    buffer.dataAddress = BufferAddress;
    return buffer;
}

} // namespace

int main() {
    // Register the small set first, then the full-size set, mirroring the
    // frontend-then-game order the investigation is about.
    const auto frontend = MakeGroup(960, 540);
    const auto full = MakeGroup(1920, 1080);

    const auto frontend_display = DescribeVideoOutBuffer(MakeBuffer(0), frontend);
    Require(frontend_display.width == 960 && frontend_display.height == 540,
            "the 960x540 group lost its extent");

    const auto full_display = DescribeVideoOutBuffer(MakeBuffer(1), full);
    Require(full_display.width == 1920 && full_display.height == 1080,
            "the 1920x1080 group lost its extent");

    // Resolve the small group again after the larger one, to prove there is no
    // shared/last-registered extent shadowing the per-group one.
    const auto frontend_again = DescribeVideoOutBuffer(MakeBuffer(0), frontend);
    Require(frontend_again.width == 960 && frontend_again.height == 540,
            "a later group overwrote the earlier group's extent");

    // The display-buffer footprint must follow the group extent too.
    const auto frontend_size = AgcDriverDisplayBufferSize_nid_postfix(frontend_display);
    const auto full_size = AgcDriverDisplayBufferSize_nid_postfix(full_display);
    Require(frontend_size != 0 && full_size > frontend_size,
            "the per-group display footprint does not follow the group extent");

    std::printf("guest_video_out_buffer_groups: ok (%u MiB vs %u MiB)\n",
                static_cast<unsigned>(frontend_size / (1024u * 1024u)),
                static_cast<unsigned>(full_size / (1024u * 1024u)));
    return 0;
}
