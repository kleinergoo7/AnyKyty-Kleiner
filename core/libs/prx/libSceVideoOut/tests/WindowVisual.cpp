#include "graphics/presentation/window/surfaceCopy.h"
#include "prx/libSceVideoOut/src/WindowSizing.hpp"

#include <SDL.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void Require(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "video_out_window_visual: %s\n", message);
    std::abort();
}

std::uint32_t Pixel(const SDL_Surface* surface, int x, int y) {
    const auto* row = reinterpret_cast<const std::uint32_t*>(
        static_cast<const std::uint8_t*>(surface->pixels) + static_cast<std::ptrdiff_t>(y) * surface->pitch);
    return row[x];
}

enum class Bars { None, Letterbox, Pillarbox };

struct Scenario {
    const char* name;
    std::uint32_t sourceWidth;
    std::uint32_t sourceHeight;
    std::uint32_t usableWidth;
    std::uint32_t usableHeight;
    std::uint32_t percent;
    std::uint32_t initialWidth;
    std::uint32_t initialHeight;
    std::uint32_t presentWidth;  // 0 means the initial window extent
    std::uint32_t presentHeight;
    Bars bars;
};

void RunScenario(const Scenario& scenario, const std::filesystem::path& directory) {
    const auto initial = VideoOutWindowSizing::Initial(
        scenario.sourceWidth, scenario.sourceHeight, scenario.usableWidth, scenario.usableHeight,
        scenario.percent, std::nullopt);
    Require(initial.width == scenario.initialWidth && initial.height == scenario.initialHeight,
            "the initial window extent does not match the expected size");
    Require(initial.width >= DisplayWindowMinimumWidth && initial.height >= DisplayWindowMinimumHeight,
            "the initial window is below the minimum extent");
    // The initial window keeps the source aspect (or grows uniformly to the
    // minimum); the presentation target may be a different host aspect.
    const std::uint64_t sourceCross = static_cast<std::uint64_t>(scenario.sourceWidth) * initial.height;
    const std::uint64_t initialCross = static_cast<std::uint64_t>(scenario.sourceHeight) * initial.width;
    const std::uint64_t difference = sourceCross > initialCross ? sourceCross - initialCross : initialCross - sourceCross;
    Require(difference <= static_cast<std::uint64_t>(scenario.sourceWidth) * 2u,
            "the initial window does not preserve the source aspect");

    const std::uint32_t targetWidth = scenario.presentWidth != 0 ? scenario.presentWidth : initial.width;
    const std::uint32_t targetHeight = scenario.presentHeight != 0 ? scenario.presentHeight : initial.height;
    SDL_Window* window = SDL_CreateWindow(
        scenario.name, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
        static_cast<int>(targetWidth), static_cast<int>(targetHeight), SDL_WINDOW_HIDDEN);
    Require(window != nullptr, "cannot create the SDL window");
    int windowWidth = 0;
    int windowHeight = 0;
    SDL_GetWindowSize(window, &windowWidth, &windowHeight);
    Require(windowWidth == static_cast<int>(targetWidth) && windowHeight == static_cast<int>(targetHeight),
            "SDL did not create the requested presentation window extent");

    SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(
        0, windowWidth, windowHeight, 32, SDL_PIXELFORMAT_ARGB8888);
    if (surface == nullptr) {
        SDL_DestroyWindow(window);
        throw std::runtime_error("cannot create the visual surface");
    }
    SDL_FillRect(surface, nullptr, 0xff000000u);
    const auto rect = Libs::Graphics::PresentationFitAspect(
        vk::Extent3D {scenario.sourceWidth, scenario.sourceHeight, 1},
        vk::Extent2D {static_cast<std::uint32_t>(windowWidth), static_cast<std::uint32_t>(windowHeight)});
    const SDL_Rect game {rect.offset.x, rect.offset.y,
                         static_cast<int>(rect.extent.width), static_cast<int>(rect.extent.height)};
    SDL_FillRect(surface, &game, 0xff3366ccu);
    const SDL_Rect border {game.x, game.y, game.w, 2};
    SDL_FillRect(surface, &border, 0xff55dd55u);

    const auto centerX = windowWidth / 2;
    const auto centerY = windowHeight / 2;
    Require(Pixel(surface, centerX, centerY) == 0xff3366ccu, "the game area is not filled");
    if (scenario.bars == Bars::Letterbox) {
        Require(rect.offset.y > 0 && rect.offset.x == 0, "the letterbox bars are missing or misplaced");
        Require(Pixel(surface, centerX, 0) == 0xff000000u, "the top letterbox bar is not black");
        Require(Pixel(surface, centerX, windowHeight - 1) == 0xff000000u, "the bottom letterbox bar is not black");
        Require(Pixel(surface, 0, centerY) == 0xff3366ccu, "the letterboxed image does not reach the left edge");
    } else if (scenario.bars == Bars::Pillarbox) {
        Require(rect.offset.x > 0 && rect.offset.y == 0, "the pillarbox bars are missing or misplaced");
        Require(Pixel(surface, 0, centerY) == 0xff000000u, "the left pillarbox bar is not black");
        Require(Pixel(surface, windowWidth - 1, centerY) == 0xff000000u, "the right pillarbox bar is not black");
        Require(Pixel(surface, centerX, 2) == 0xff3366ccu, "the pillarboxed image does not reach the top edge");
    } else {
        Require(rect.offset.x == 0 && rect.offset.y == 0 &&
                    rect.extent.width == static_cast<std::uint32_t>(windowWidth) &&
                    rect.extent.height == static_cast<std::uint32_t>(windowHeight),
                "the exact-aspect image does not fill the window");
    }

    const auto path = directory / (std::string(scenario.name) + ".bmp");
    Require(SDL_SaveBMP(surface, path.string().c_str()) == 0, "cannot save the visual evidence BMP");
    std::printf("%s: initial=%ux%u present=%ux%u image=%ux%u offset=%d,%d bars=%s file=%s\n",
                scenario.name, initial.width, initial.height, windowWidth, windowHeight,
                rect.extent.width, rect.extent.height, rect.offset.x, rect.offset.y,
                scenario.bars == Bars::Letterbox ? "letterbox" : scenario.bars == Bars::Pillarbox ? "pillarbox" : "none",
                path.string().c_str());
    SDL_FreeSurface(surface);
    SDL_DestroyWindow(window);
}

} // namespace

int main() {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::fprintf(stderr, "video_out_window_visual: SDL_Init failed: %s\n", SDL_GetError());
        return 77;
    }
    const char* configured = std::getenv("ANYPS5_WINDOW_VISUAL_DIR");
    const auto directory = configured != nullptr && *configured != '\0'
                               ? std::filesystem::path(configured)
                               : std::filesystem::temp_directory_path() / "aps5-window-visual";
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) {
        std::fprintf(stderr, "video_out_window_visual: cannot create %s: %s\n", directory.string().c_str(), error.message().c_str());
        SDL_Quit();
        return 1;
    }

    const std::vector<Scenario> scenarios {
        {"1080p_on_1080p_60", 1920, 1080, 1920, 1080, 60, 1152, 648, 0, 0, Bars::None},
        {"720p_on_1440p_60", 1280, 720, 2560, 1440, 60, 1536, 864, 0, 0, Bars::None},
        {"1080p_on_16x10_100", 1920, 1080, 1920, 1200, 100, 1920, 1080, 1920, 1200, Bars::Letterbox},
        {"1080p_on_ultrawide_100", 1920, 1080, 2560, 1080, 100, 1920, 1080, 2560, 1080, Bars::Pillarbox},
        {"ultrawide_on_16x9_100", 2560, 1080, 1920, 1080, 100, 1920, 810, 1920, 1080, Bars::Letterbox},
        {"4x3_minimum_clamp_100", 1024, 768, 500, 200, 100, 320, 240, 0, 0, Bars::None},
    };
    try {
        for (const auto& scenario : scenarios) RunScenario(scenario, directory);
    } catch (const std::exception& failure) {
        std::fprintf(stderr, "video_out_window_visual: %s\n", failure.what());
        SDL_Quit();
        return 1;
    }
    SDL_Quit();
    std::printf("video_out_window_visual: ok (%zu scenarios, evidence in %s)\n",
                scenarios.size(), directory.string().c_str());
    return 0;
}
