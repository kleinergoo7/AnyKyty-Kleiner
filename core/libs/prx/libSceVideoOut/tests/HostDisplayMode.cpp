#include "prx/libSceVideoOut/include/HostDisplayMode.hpp"
#include "prx/libSceVideoOut/src/DisplayResolution.hpp"
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <string>

static void Require(bool value, const char* reason) {
    if (!value) {
        std::fprintf(stderr, "%s\n", reason);
        std::abort();
    }
}

// Volatile reads keep the optimizer from constant-folding the whole decision,
// so this exercises the runtime helper rather than only a compile-time proof.
static std::uint32_t RuntimeValue(std::uint32_t value) {
    volatile std::uint32_t stored = value;
    return stored;
}

static void ResolutionSelectionTest() {
    using namespace VideoOutDisplayResolution;
    const std::uint32_t host1080pWidth = RuntimeValue(1920);
    const std::uint32_t host1080pHeight = RuntimeValue(1080);
    const std::uint32_t host1440pWidth = RuntimeValue(2560);
    const std::uint32_t host1440pHeight = RuntimeValue(1440);
    const std::uint32_t host2160pWidth = RuntimeValue(3840);
    const std::uint32_t host2160pHeight = RuntimeValue(2160);
    const std::optional<std::uint32_t> absent;
    const std::optional<std::uint32_t> noInfo = RuntimeValue(0x0A400050u);
    const std::optional<std::uint32_t> withInfo = RuntimeValue(Attribute3ReceivesVideoOutInfo);
    const std::optional<std::uint32_t> withInfoAndOther = RuntimeValue(0x0A400054u);
    Require(Select(std::nullopt, absent, host1080pWidth, host1080pHeight) == Resolution2160p, "absent attribute3 did not select the native 2160p class");
    Require(Select(std::nullopt, noInfo, host1080pWidth, host1080pHeight) == Resolution2160p, "a title without the video-out info flag did not get 2160p");
    Require(Select(std::nullopt, withInfo, host1080pWidth, host1080pHeight) == Resolution1080p, "a 1080p host with the video-out info flag did not get 1080p");
    Require(Select(std::nullopt, withInfo, host1440pWidth, host1440pHeight) == Resolution1080p, "a 1440p host with the video-out info flag did not get 1080p");
    Require(Select(std::nullopt, withInfo, host2160pWidth, host2160pHeight) == Resolution2160p, "a 2160p host with the video-out info flag was lowered to 1080p");
    Require(Select(std::nullopt, withInfoAndOther, host1080pWidth, host1080pHeight) == Resolution1080p, "a title whose attribute3 has the info flag did not get 1080p");
    Require(Select(static_cast<std::uint32_t>(Resolution1080p), withInfoAndOther, host2160pWidth, host2160pHeight) == Resolution1080p, "the configured 1080p resolution lost to the metadata rule");
    Require(Select(static_cast<std::uint32_t>(Resolution2160p), withInfo, host1080pWidth, host1080pHeight) == Resolution2160p, "the configured 2160p resolution lost to the metadata rule");
}
int main() {
    const std::string failure = "SDL_GetWindowDisplayIndex failed: Couldn't find any displays";
    bool threw = false;
    try {
        static_cast<void>(KeepHostDisplayMode(std::nullopt, std::nullopt, failure));
    } catch (const std::runtime_error& error) {
        threw = failure == error.what();
    }
    Require(threw, "a missing display before any mode was measured did not stop with the lookup failure");

    const HostDisplayMode measured{60, 3};
    const auto first = KeepHostDisplayMode(std::nullopt, measured, {});
    Require(first.refreshRate == 60 && first.resolution == 3, "the first measured mode was not taken");

    const auto kept = KeepHostDisplayMode(first, std::nullopt, failure);
    Require(kept.refreshRate == 60 && kept.resolution == 3, "the known mode was not kept while no display was found");

    const HostDisplayMode changed{120, 2};
    const auto updated = KeepHostDisplayMode(kept, changed, {});
    Require(updated.refreshRate == 120 && updated.resolution == 2, "a new measurement did not replace the known mode");

    ResolutionSelectionTest();

    std::puts("video_out_host_display_mode: ok");
    return 0;
}
