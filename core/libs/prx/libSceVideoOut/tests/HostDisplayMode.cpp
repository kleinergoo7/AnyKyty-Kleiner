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

static void ResolutionSelectionTest() {
    using namespace VideoOutDisplayResolution;
    Require(Select(std::nullopt, false, std::nullopt, Resolution1080p) == Resolution1080p, "the host 1080p resolution was not kept without metadata");
    Require(Select(std::nullopt, false, std::nullopt, Resolution2160p) == Resolution2160p, "the host 2160p resolution was not kept without metadata");
    Require(Select(Resolution1080p, true, 0u, Resolution2160p) == Resolution1080p, "the configured 1080p resolution lost to the metadata rule");
    Require(Select(Resolution2160p, true, 0u, Resolution1080p) == Resolution2160p, "the configured 2160p resolution lost to the metadata rule");
    Require(Select(std::nullopt, true, 0u, Resolution1080p) == Resolution2160p, "a title without the video-out info flag did not get 2160p");
    Require(Select(std::nullopt, true, Attribute3ReceivesVideoOutInfo, Resolution1080p) == Resolution1080p, "a title with the video-out info flag did not get the host resolution");
    Require(Select(std::nullopt, true, 0x0A400050u, Resolution1080p) == Resolution2160p, "a title whose attribute3 lacks the video-out info flag did not get 2160p");
    Require(Select(std::nullopt, true, 0x0A400054u, Resolution1080p) == Resolution1080p, "a title whose attribute3 has the video-out info flag did not get the host resolution");
    Require(Select(std::nullopt, true, std::nullopt, Resolution1080p) == Resolution1080p, "unreadable metadata did not fall back to the host resolution");
    Require(Select(std::nullopt, false, 0u, Resolution1080p) == Resolution1080p, "an attribute3 value without param.json changed the host resolution");
    Require(Select(std::nullopt, true, 0u, Resolution2160p) == Resolution2160p, "a 2160p host was lowered by a title without the video-out info flag");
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
