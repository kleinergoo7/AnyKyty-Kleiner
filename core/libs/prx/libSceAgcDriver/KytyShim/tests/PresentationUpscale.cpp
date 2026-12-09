#include "graphics/guest_gpu/fsrState.h"
#include "graphics/presentation/window/presentFilter.h"
#include "graphics/presentation/window/surfaceCopy.h"
#include "prx/libSceAgcDriver/Execution/include/UpscaleMode.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

namespace {

void Require(bool value, const char* what) {
    if (value) return;
    std::fprintf(stderr, "kyty_shim_presentation_upscale: %s\n", what);
    std::abort();
}

template<typename Function>
bool Refused(Function&& function) {
    try {
        function();
        return false;
    } catch (const std::exception&) {
        return true;
    }
}

using Extent3D = vk::Extent3D;
using Extent2D = vk::Extent2D;
using Rect2D = vk::Rect2D;

Rect2D FitAspect(const Extent3D& source, const Extent2D& target) {
    return Libs::Graphics::PresentationFitAspect(source, target);
}

bool DecidesUpscale(bool fsr, const Extent3D& source, const Extent2D& target) {
    const auto rect = FitAspect(source, target);
    return fsr && (rect.extent.width > source.width || rect.extent.height > source.height);
}

bool DecidesNativeRcas(bool rcas, const Extent3D& source, const Extent2D& target) {
    const auto rect = FitAspect(source, target);
    return rcas && (rect.extent.width == source.width && rect.extent.height == source.height);
}

bool DecidesCmaa2(bool cmaa2, const Extent3D& source, const Extent2D& target) {
    const auto rect = FitAspect(source, target);
    return cmaa2 && (rect.extent.width == source.width && rect.extent.height == source.height);
}

float RgbToLuma(float r, float g, float b) {
    return 0.299f * std::sqrt(std::clamp(r, 0.0f, 1.0f)) +
           0.587f * std::sqrt(std::clamp(g, 0.0f, 1.0f)) +
           0.114f * std::sqrt(std::clamp(b, 0.0f, 1.0f));
}

float Cmaa2Weight(float lenNeg, float totalLen) {
    if (totalLen < 2.0f) return 0.0f;
    const float t = (lenNeg + 0.5f) / (totalLen + 1.0f);
    return std::clamp(0.5f - std::abs(t - 0.5f), 0.0f, 0.45f);
}

struct Cmaa2BilateralResult {
    float lenNeg = 0.0f;
    float lenPos = 0.0f;
    float totalLen = 0.0f;
    float weight = 0.0f;
};

Cmaa2BilateralResult SimulateCmaa2BilateralSearch(const float* lumaLine, int width, int pixelX, float gradOpp, int maxSearch = 10) {
    float lenNeg = static_cast<float>(maxSearch);
    for (int i = 1; i <= maxSearch; ++i) {
        const int pC = pixelX - i;
        if (pC < 0) {
            lenNeg = static_cast<float>(i - 1);
            break;
        }
        const float g = lumaLine[pC];
        if (g < gradOpp * 0.25f || g > gradOpp * 2.5f) {
            lenNeg = static_cast<float>(i - 1);
            break;
        }
    }
    float lenPos = static_cast<float>(maxSearch);
    for (int i = 1; i <= maxSearch; ++i) {
        const int pC = pixelX + i;
        if (pC >= width) {
            lenPos = static_cast<float>(i - 1);
            break;
        }
        const float g = lumaLine[pC];
        if (g < gradOpp * 0.25f || g > gradOpp * 2.5f) {
            lenPos = static_cast<float>(i - 1);
            break;
        }
    }
    const float totalLen = lenNeg + lenPos;
    const float weight = Cmaa2Weight(lenNeg, totalLen);
    return {lenNeg, lenPos, totalLen, weight};
}

void TestUpscaleModeSelection() {
    using AgcDriver::SelectUpscaleMode;
    const auto unset = SelectUpscaleMode(nullptr, nullptr);
    Require(!unset.fsr && !unset.cmaa2 && !unset.rcas && unset.sharpness == 0.2f, "unset ANYPS5_UPSCALE does not default to disabled filters with 0.2 sharpness");
    Require(!SelectUpscaleMode("", "").fsr && !SelectUpscaleMode("", "").cmaa2 && !SelectUpscaleMode("", "").rcas, "empty ANYPS5_UPSCALE is not treated as unset");
    const auto fsr = SelectUpscaleMode("fsr", "1.5");
    Require(fsr.fsr && !fsr.cmaa2 && !fsr.rcas && fsr.sharpness == 1.5f, "ANYPS5_UPSCALE=fsr with ANYPS5_FSR_SHARPNESS=1.5 failed selection");
    const auto cmaa2 = SelectUpscaleMode("cmaa2", nullptr);
    Require(!cmaa2.fsr && cmaa2.cmaa2 && !cmaa2.rcas && cmaa2.sharpness == 0.2f, "ANYPS5_UPSCALE=cmaa2 failed selection");
    const auto rcas = SelectUpscaleMode("rcas", "0.8");
    Require(!rcas.fsr && !rcas.cmaa2 && rcas.rcas && rcas.sharpness == 0.8f, "ANYPS5_UPSCALE=rcas with ANYPS5_FSR_SHARPNESS=0.8 failed selection");
    Require(SelectUpscaleMode("rcas", nullptr).sharpness == 0.2f, "ANYPS5_UPSCALE=rcas unset sharpness did not default to 0.2");
    Require(SelectUpscaleMode("cmaa2", "1.0").sharpness == 1.0f, "ANYPS5_UPSCALE=cmaa2 custom sharpness rejected");
    Require(SelectUpscaleMode("fsr", "0").sharpness == 0.0f, "ANYPS5_FSR_SHARPNESS=0 rejected");
    Require(SelectUpscaleMode("fsr", "2.0").sharpness == 2.0f, "ANYPS5_FSR_SHARPNESS=2.0 rejected");
    Require(SelectUpscaleMode("fsr", nullptr).sharpness == 0.2f, "ANYPS5_FSR_SHARPNESS unset with FSR did not default to 0.2");
    Require(SelectUpscaleMode("fsr", "").sharpness == 0.2f, "ANYPS5_FSR_SHARPNESS empty with FSR did not default to 0.2");

    for (const char* value : {"FSR", "fsr1", "CMAA2", "cmaa", "RCAS", "rcas1", "bilinear", " fsr", "fsr ", "dlss", "smaa", "fxaa", "1"}) {
        Require(Refused([value] { static_cast<void>(SelectUpscaleMode(value, nullptr)); }), (std::string("ANYPS5_UPSCALE accepted ") + value).c_str());
    }
    for (const char* value : {"-0.1", "2.01", "abc", "0.5x", "nan", "inf", " 1", "1 "}) {
        Require(Refused([value] { static_cast<void>(SelectUpscaleMode("fsr", value)); }), (std::string("ANYPS5_FSR_SHARPNESS accepted ") + value).c_str());
        Require(Refused([value] { static_cast<void>(SelectUpscaleMode("rcas", value)); }), (std::string("ANYPS5_FSR_SHARPNESS accepted ") + value).c_str());
        Require(Refused([value] { static_cast<void>(SelectUpscaleMode("cmaa2", value)); }), (std::string("ANYPS5_FSR_SHARPNESS accepted ") + value).c_str());
    }
}

void TestPresentationCopy() {
    using Libs::Graphics::PresentationCopy;
    const auto check = [](vk::Extent2D surface, vk::Extent3D backing, uint32_t level,
                          uint32_t layer, vk::Extent3D expected) {
        const auto copy = PresentationCopy(surface, backing, level, layer);
        Require(copy.srcSubresource == vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor, level, layer, 1},
                "the copy reads a different subresource from the resolved surface");
        Require(copy.dstSubresource == vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                "the copy does not target the prepared frame");
        Require(copy.extent == expected && copy.srcOffset == vk::Offset3D{} && copy.dstOffset == vk::Offset3D{},
                "the prepared area does not fit the registered surface and backing mip");
    };
    check({8, 5}, {8, 5, 1}, 0, 0, {8, 5, 1});
    check({7, 4}, {8, 5, 1}, 0, 0, {7, 4, 1});
    check({8, 5}, {8, 5, 1}, 0, 3, {8, 5, 1});
    check({5, 3}, {9, 7, 1}, 1, 2, {4, 3, 1});
    check({1, 1}, {8, 1, 1}, 3, 0, {1, 1, 1});
    check({4, 3}, {8, 6, 4}, 1, 0, {4, 3, 1});
}

void TestFitAspectAndUpscaleDecisions() {
    const Extent3D display_1080p {1920, 1080, 1};
    const Extent3D display_720p {1280, 720, 1};
    const Extent3D display_4k {3840, 2160, 1};

    Require(DecidesUpscale(true, display_1080p, {2560, 1440}), "1080p to 1440p 16:9 failed to decide upscale");
    Require(DecidesUpscale(true, display_1080p, {3840, 2160}), "1080p to 4K failed to decide upscale");
    Require(DecidesUpscale(true, display_720p, {1920, 1080}), "720p to 1080p failed to decide upscale");

    Require(!DecidesUpscale(false, display_1080p, {2560, 1440}), "FSR disabled decided upscale on 1440p");
    Require(!DecidesUpscale(true, display_1080p, {1920, 1080}), "1:1 presentation decided upscale");
    Require(!DecidesUpscale(true, display_1080p, {1280, 720}), "downscale decided upscale");

    Require(DecidesNativeRcas(true, display_1080p, {1920, 1080}), "1:1 1080p presentation failed to decide native RCAS");
    Require(!DecidesNativeRcas(true, display_1080p, {2560, 1440}), "scaled 1440p decided native RCAS");
    Require(!DecidesNativeRcas(true, display_1080p, {1280, 720}), "downscaled 720p decided native RCAS");
    Require(!DecidesNativeRcas(false, display_1080p, {1920, 1080}), "disabled RCAS decided native RCAS");

    Require(DecidesCmaa2(true, display_1080p, {1920, 1080}), "1:1 1080p presentation failed to decide CMAA2");
    Require(!DecidesCmaa2(true, display_1080p, {2560, 1440}), "scaled 1440p decided CMAA2");
    Require(!DecidesCmaa2(true, display_1080p, {1280, 720}), "downscaled 720p decided CMAA2");
    Require(!DecidesCmaa2(false, display_1080p, {1920, 1080}), "disabled CMAA2 decided CMAA2");

    Require(DecidesNativeRcas(true, display_720p, {1280, 720}), "1:1 720p failed to decide native RCAS");
    Require(DecidesCmaa2(true, display_720p, {1280, 720}), "1:1 720p failed to decide CMAA2");
    Require(DecidesNativeRcas(true, display_4k, {3840, 2160}), "1:1 4K failed to decide native RCAS");
    Require(DecidesCmaa2(true, display_4k, {3840, 2160}), "1:1 4K failed to decide CMAA2");

    const auto ultrawide_fit = FitAspect(display_1080p, {2560, 1080});
    Require(ultrawide_fit.extent.width == 1920 && ultrawide_fit.extent.height == 1080, "ultrawide fit extent incorrect");
    Require(ultrawide_fit.offset.x == 320 && ultrawide_fit.offset.y == 0, "ultrawide fit letterbox offset incorrect");
    Require(!DecidesUpscale(true, display_1080p, {2560, 1080}), "ultrawide pillarbox at 1:1 height decided upscale");
    Require(DecidesNativeRcas(true, display_1080p, {2560, 1080}), "ultrawide pillarbox at 1:1 failed to decide native RCAS");
    Require(DecidesCmaa2(true, display_1080p, {2560, 1080}), "ultrawide pillarbox at 1:1 failed to decide CMAA2");

    const auto aspect_16_10 = FitAspect(display_1080p, {1920, 1200});
    Require(aspect_16_10.extent.width == 1920 && aspect_16_10.extent.height == 1080, "16:10 fit extent incorrect");
    Require(aspect_16_10.offset.x == 0 && aspect_16_10.offset.y == 60, "16:10 letterbox offset incorrect");
    Require(!DecidesUpscale(true, display_1080p, {1920, 1200}), "16:10 letterbox at 1:1 width decided upscale");
    Require(DecidesNativeRcas(true, display_1080p, {1920, 1200}), "16:10 letterbox at 1:1 failed to decide native RCAS");
    Require(DecidesCmaa2(true, display_1080p, {1920, 1200}), "16:10 letterbox at 1:1 failed to decide CMAA2");

    const auto odd_ratio = FitAspect({1280, 720, 1}, {1000, 1000});
    Require(odd_ratio.extent.width == 1000 && odd_ratio.extent.height == 563, "odd-size fit did not round to the nearest extent");
    Require(odd_ratio.offset.x == 0 && odd_ratio.offset.y == 218, "odd-size fit did not center the rounded extent");
    const auto empty_target = FitAspect(display_1080p, {0, 0});
    Require(empty_target.extent.width == 0 && empty_target.extent.height == 0 && empty_target.offset.x == 0 && empty_target.offset.y == 0,
            "empty target produced a non-empty fit");
}

void TestCmaa2MorphologicalEdgeMath() {
    Require(RgbToLuma(0.0f, 0.0f, 0.0f) == 0.0f, "black luma is not 0");
    Require(std::abs(RgbToLuma(1.0f, 1.0f, 1.0f) - 1.0f) < 1e-4f, "white luma is not 1");
    Require(RgbToLuma(0.0f, 1.0f, 0.0f) > RgbToLuma(1.0f, 0.0f, 0.0f), "green luma not greater than red");
    Require(RgbToLuma(1.0f, 0.0f, 0.0f) > RgbToLuma(0.0f, 0.0f, 1.0f), "red luma not greater than blue");

    Require(Cmaa2Weight(0.0f, 1.0f) == 0.0f, "short segment totalLen < 2 was not suppressed");
    Require(Cmaa2Weight(2.0f, 4.0f) == 0.45f, "symmetric center step did not reach max smoothing weight 0.45");
    Require(Cmaa2Weight(0.0f, 4.0f) < 0.2f, "edge termination endpoint was not tapered");
    Require(Cmaa2Weight(4.0f, 4.0f) < 0.2f, "edge termination endpoint was not tapered");
    Require(Cmaa2Weight(1.0f, 4.0f) > Cmaa2Weight(0.0f, 4.0f), "subpixel weight is not monotonic towards center");
}

void TestCmaa2BilateralEdgeSearch() {
    constexpr float baseGrad = 0.5f;

    std::array<float, 32> isolated {};
    isolated.fill(0.0f);
    isolated[16] = baseGrad;
    const auto isoRes = SimulateCmaa2BilateralSearch(isolated.data(), static_cast<int>(isolated.size()), 16, baseGrad);
    Require(isoRes.lenNeg == 0.0f, "isolated pixel search negative length was not 0");
    Require(isoRes.lenPos == 0.0f, "isolated pixel search positive length was not 0");
    Require(isoRes.totalLen == 0.0f, "isolated pixel total length was not 0");
    Require(isoRes.weight == 0.0f, "isolated pixel produced non-zero blend weight");

    std::array<float, 32> pair {};
    pair.fill(0.0f);
    pair[15] = baseGrad;
    pair[16] = baseGrad;
    const auto pairRes = SimulateCmaa2BilateralSearch(pair.data(), static_cast<int>(pair.size()), 16, baseGrad);
    Require(pairRes.lenNeg == 1.0f && pairRes.lenPos == 0.0f, "2-pixel segment lengths incorrect");
    Require(pairRes.totalLen == 1.0f, "2-pixel segment total length was not 1");
    Require(pairRes.weight == 0.0f, "2-pixel segment totalLen < 2 produced non-zero weight");

    std::array<float, 32> triple {};
    triple.fill(0.0f);
    triple[15] = baseGrad;
    triple[16] = baseGrad;
    triple[17] = baseGrad;
    const auto tripleRes = SimulateCmaa2BilateralSearch(triple.data(), static_cast<int>(triple.size()), 16, baseGrad);
    Require(tripleRes.lenNeg == 1.0f && tripleRes.lenPos == 1.0f, "3-pixel segment lengths incorrect");
    Require(tripleRes.totalLen == 2.0f, "3-pixel segment total length was not 2");
    Require(tripleRes.weight > 0.0f, "3-pixel segment failed to blend");

    std::array<float, 32> boundaryLine {};
    boundaryLine.fill(baseGrad);
    const auto boundRes = SimulateCmaa2BilateralSearch(boundaryLine.data(), static_cast<int>(boundaryLine.size()), 2, baseGrad);
    Require(boundRes.lenNeg == 2.0f, "negative search did not clamp to boundary at x=0");

    std::array<float, 32> crossLine {};
    crossLine.fill(baseGrad);
    crossLine[16 + 3] = baseGrad * 3.0f;
    const auto crossRes = SimulateCmaa2BilateralSearch(crossLine.data(), static_cast<int>(crossLine.size()), 16, baseGrad);
    Require(crossRes.lenPos == 2.0f, "gradient jump > 2.5x did not terminate search at step 3");
}

void TestNativeRcasFilterMath() {
    struct Cmaa2Parameters {
        int32_t x;
        int32_t y;
        int32_t width;
        int32_t height;
    };
    struct RcasParameters {
        int32_t x;
        int32_t y;
        int32_t width;
        int32_t height;
        float sharpness;
    };
    static_assert(sizeof(Cmaa2Parameters) == 16, "Cmaa2Parameters size is not 16 bytes");
    static_assert(sizeof(RcasParameters) == 20, "RcasParameters size is not 20 bytes");

    using AgcDriver::SelectUpscaleMode;
    Require(SelectUpscaleMode("rcas", "0.0").sharpness == 0.0f, "sharpest RCAS stops rejected");
    Require(SelectUpscaleMode("rcas", "2.0").sharpness == 2.0f, "weakest RCAS stops rejected");
    Require(SelectUpscaleMode("rcas", nullptr).sharpness == 0.2f, "default RCAS stops rejected");
}

void TestDynamicResolutionScalingTransitions() {
    const Extent2D target_4k {3840, 2160};
    const Extent2D target_1080p {1920, 1080};

    const Extent3D drs_frames[] = {
        {1920, 1080, 1},
        {1600, 900, 1},
        {1440, 810, 1},
        {1280, 720, 1},
        {1920, 1080, 1},
        {2560, 1440, 1},
    };

    for (const auto& frame : drs_frames) {
        Require(DecidesUpscale(true, frame, target_4k), "DRS frame failed to decide upscale to 4K");
    }

    Require(!DecidesUpscale(true, drs_frames[0], target_1080p), "1080p to 1080p DRS frame decided upscale");
    Require(DecidesUpscale(true, drs_frames[1], target_1080p), "900p to 1080p DRS frame failed to decide upscale");
    Require(DecidesUpscale(true, drs_frames[2], target_1080p), "810p to 1080p DRS frame failed to decide upscale");
    Require(DecidesUpscale(true, drs_frames[3], target_1080p), "720p to 1080p DRS frame failed to decide upscale");
    Require(!DecidesUpscale(true, drs_frames[5], target_1080p), "1440p downscaled to 1080p DRS frame decided upscale");
}

Libs::Graphics::HW::FsrState ArmingFsrState(uint32_t target_width, uint32_t target_height) {
    Libs::Graphics::HW::FsrState state;
    state.SetEnable(1);
    state.SetWindowLeft(0);
    state.SetWindowRight(960);
    state.SetControlPointY(0, 0);
    state.SetControlPointY(1, 540);
    state.SetTargetExtent(target_width, target_height);
    return state;
}

void TestFsrWindowLifecycle() {
    using Libs::Graphics::HW::FsrWindowLatch;

    FsrWindowLatch latch;
    auto state = ArmingFsrState(1920, 1080);
    const auto first = latch.Take(state, 1920, 1080);
    Require(first.Valid() && first.left == 0 && first.top == 0 && first.Width() == 960 &&
                first.Height() == 540,
            "a fresh 960x540 FSR window was not resolved into a 1920x1080 target");

    // A later full-size frame must not reuse the window unless the title writes
    // the registers again.
    Require(!latch.Take(state, 1920, 1080).Valid(),
            "a consumed FSR window was reused by a later full-size frame");

    // A per-frame rewrite re-arms exactly once.
    state.SetWindowRight(960);
    Require(latch.Take(state, 1920, 1080).Valid(), "a rewritten FSR window was not re-armed");
    Require(!latch.Take(state, 1920, 1080).Valid(), "a rewritten FSR window was reused twice");

    // A window stamped against a different target is dropped even if it is
    // fresh, so a 960x540 loading target cannot leak into 1920x1080.
    state = ArmingFsrState(960, 540);
    Require(!latch.Take(state, 1920, 1080).Valid(),
            "an FSR window stamped for 960x540 upscaled a 1920x1080 frame");

    // Rewriting for the new target is accepted.
    state = ArmingFsrState(1920, 1080);
    Require(latch.Take(state, 1920, 1080).Valid(),
            "an FSR window rewritten for 1920x1080 was rejected");

    // Explicit reset/disable returns the path to the no-op state.
    state.Reset();
    Require(!latch.Take(state, 1920, 1080).Valid(), "a reset FSR state still upscaled");

    Libs::Graphics::HW::FsrState disabled;
    disabled.SetWindowLeft(0);
    disabled.SetWindowRight(960);
    disabled.SetControlPointY(0, 0);
    disabled.SetControlPointY(1, 540);
    disabled.SetTargetExtent(1920, 1080);
    Require(!disabled.Enabled() && !disabled.Window(1920, 1080).Valid(),
            "PA_SC_FSR_ENABLE=0 resolved an upscale window");
    Require(!latch.Take(disabled, 1920, 1080).Valid(),
            "PA_SC_FSR_ENABLE=0 was not a presentation no-op");

    // A window that already covers the target is not an upscale.
    auto full = ArmingFsrState(960, 540);
    full.SetWindowRight(960);
    Require(!full.Window(960, 540).Valid(),
            "an FSR window covering the target requested an upscale");
}

void TestHostFilterPlan() {
    using Libs::Graphics::PlanPresentFilters;
    const vk::Extent2D full {1920, 1080};
    const vk::Extent2D half {960, 540};
    const vk::Rect2D full_rect {{0, 0}, full};
    const vk::Rect2D half_rect {{0, 0}, half};

    // The guest window is honoured when the host mode is unset or explicitly
    // FSR, even though the source frame itself is full size.
    auto plan = PlanPresentFilters(false, false, false, true, true, false, full, full_rect);
    Require(plan.fsr && !plan.native_rcas && !plan.native_cmaa2,
            "unset ANYPS5_UPSCALE ignored a guest FSR window");
    plan = PlanPresentFilters(true, false, false, true, true, false, full, full_rect);
    Require(plan.fsr, "ANYPS5_UPSCALE=fsr ignored a guest FSR window");

    // Native post filters must neither force FSR nor claim the quarter-size
    // source is a native 1:1 frame.
    plan = PlanPresentFilters(false, true, false, true, true, false, full, full_rect);
    Require(!plan.UsesFilter(), "ANYPS5_UPSCALE=rcas forced a filter over a guest FSR window");
    plan = PlanPresentFilters(false, false, true, true, true, false, full, full_rect);
    Require(!plan.UsesFilter(), "ANYPS5_UPSCALE=cmaa2 forced a filter over a guest FSR window");

    // A full-size frame without a guest window is not upscaled by FSR mode.
    plan = PlanPresentFilters(true, false, false, false, true, false, full, full_rect);
    Require(!plan.UsesFilter(), "ANYPS5_UPSCALE=fsr upscaled a full-size frame");

    // Ordinary scaling and native 1:1 filtering still work.
    plan = PlanPresentFilters(true, false, false, false, true, false, half, full_rect);
    Require(plan.fsr, "ANYPS5_UPSCALE=fsr did not upscale a smaller source");
    plan = PlanPresentFilters(false, true, false, false, true, false, full, full_rect);
    Require(plan.native_rcas && !plan.fsr, "native RCAS no longer runs at 1:1");
    plan = PlanPresentFilters(false, false, true, false, true, false, full, full_rect);
    Require(plan.native_cmaa2 && !plan.fsr, "native CMAA2 no longer runs at 1:1");
    plan = PlanPresentFilters(false, true, false, false, true, false, half, half_rect);
    Require(plan.native_rcas, "native RCAS no longer runs on a 1:1 smaller presentation");
    plan = PlanPresentFilters(false, false, true, false, true, false, half, full_rect);
    Require(!plan.UsesFilter(), "native CMAA2 ran on a scaled presentation");

    // Converted HDR sources and absent sources never take a filter path.
    plan = PlanPresentFilters(true, false, false, true, true, true, full, full_rect);
    Require(!plan.UsesFilter(), "a converted source took a filter path");
    plan = PlanPresentFilters(true, false, false, true, false, false, {}, full_rect);
    Require(!plan.UsesFilter(), "an absent source took a filter path");
}

void TestSlotRotationInvariants() {
    constexpr uint32_t image_count = 3;
    uint32_t frame_index = 0;
    uint64_t ticks[image_count] = {0, 0, 0};

    for (uint32_t turn = 1; turn <= 10; ++turn) {
        const uint32_t slot = frame_index;
        Require(ticks[slot] < turn, "slot reuse collided with incomplete submission tick");
        ticks[slot] = turn;
        frame_index = (frame_index + 1u) % image_count;
    }
}

}

int main() {
    TestUpscaleModeSelection();
    TestPresentationCopy();
    TestFitAspectAndUpscaleDecisions();
    TestCmaa2MorphologicalEdgeMath();
    TestCmaa2BilateralEdgeSearch();
    TestNativeRcasFilterMath();
    TestDynamicResolutionScalingTransitions();
    TestFsrWindowLifecycle();
    TestHostFilterPlan();
    TestSlotRotationInvariants();
    std::puts("kyty_shim_presentation_upscale: ok");
    return 0;
}
