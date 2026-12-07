// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 AnyKyty contributors

// Winelib loading-screen harness.
//
// This is compiled by wineg++ into an ELF .exe.so and started through the
// generated winelib launcher.  It draws the real Kyty compile-notice layout
// ("Compiling shaders") through a native X11 window.  It is deliberately a
// small, self-contained target: it proves the winelib presentation path and
// gives the full runtime a visible target before the guest is linked in.

#include "graphics/presentation/precompileNotice.h"
#include "prx/libSceAgcDriver/Execution/include/PerformanceOverlay.hpp"
#include "prx/libSceAgcDriver/KytyShim/src/CompileNotice.hpp"

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {

struct Rgba {
    float r;
    float g;
    float b;
    float a;
};

// Mirrors KytyShim::Present::OverlayBasePalette.
constexpr std::array<Rgba, AgcDriver::OverlayColorCount> Palette{{
    {0.0f, 0.0f, 0.0f, 0.6f},    // Background
    {1.0f, 1.0f, 1.0f, 1.0f},    // Text
    {0.35f, 0.8f, 0.35f, 1.0f},  // Graph
    {0.06f, 0.07f, 0.09f, 0.94f},// Panel
    {0.22f, 0.24f, 0.29f, 1.0f}, // Key
    {1.0f, 0.78f, 0.2f, 1.0f},   // Accent
    {0.0f, 0.0f, 0.0f, 1.0f},    // Field
}};

unsigned long allocate_color(Display* display, Colormap colormap, std::size_t index) {
    const auto& color = Palette[std::min(index, Palette.size() - 1)];
    XColor allocated{};
    allocated.red = static_cast<unsigned short>(std::clamp(color.r, 0.0f, 1.0f) * 65535.0f);
    allocated.green = static_cast<unsigned short>(std::clamp(color.g, 0.0f, 1.0f) * 65535.0f);
    allocated.blue = static_cast<unsigned short>(std::clamp(color.b, 0.0f, 1.0f) * 65535.0f);
    allocated.flags = DoRed | DoGreen | DoBlue;
    if (!XAllocColor(display, colormap, &allocated)) {
        return WhitePixel(display, DefaultScreen(display));
    }
    return allocated.pixel;
}

void update_notice(unsigned frame) {
    Libs::Graphics::ManifestProgress progress;
    progress.done = std::min<std::uint32_t>(17 + frame * 2, 96);
    progress.total = 96;
    progress.pipelines = 412;
    progress.shaders = 2812;
    progress.cached = 2190;
    progress.translated = 602;
    progress.compiled = 20;
    Libs::Graphics::ShowManifestProgress(progress);

    Libs::Graphics::PrecompileNotice notice;
    notice.visible = true;
    notice.waiting_threads = 1;
    notice.seconds = 12;
    notice.waiting_hash = 0x35062359573ec117ull;
    notice.hash_seconds = 7;
    notice.cause = "Graphics pipeline";
    notice.why = "pipeline library";
    Libs::Graphics::ShowPrecompileNotice(notice);
}

void draw(Display* display, Window window, GC gc, const std::array<unsigned long, Palette.size()>& colors,
          int width, int height, unsigned frame) {
    update_notice(frame);

    AgcDriver::OverlayLayout layout;
    KytyShim::CompileNotice::LayOut(
        layout,
        VkExtent2D{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)},
        true);

    XSetForeground(display, gc, BlackPixel(display, DefaultScreen(display)));
    XFillRectangle(display, window, gc, 0, 0, static_cast<unsigned int>(width),
                   static_cast<unsigned int>(height));
    for (const auto& rect : layout.rects) {
        if (rect.width <= 0 || rect.height <= 0) continue;
        const auto color = std::min<std::size_t>(rect.color, colors.size() - 1);
        XSetForeground(display, gc, colors[color]);
        XFillRectangle(display, window, gc, rect.x, rect.y,
                       static_cast<unsigned int>(rect.width),
                       static_cast<unsigned int>(rect.height));
    }
    XFlush(display);
}

double run_seconds() {
    if (const char* value = std::getenv("ANYKYTY_LOADING_SECONDS")) {
        char* end = nullptr;
        const double parsed = std::strtod(value, &end);
        if (end != value && parsed > 0.0 && parsed <= 3600.0) return parsed;
    }
    return 8.0;
}

} // namespace

int main() {
    Display* display = XOpenDisplay(nullptr);
    if (display == nullptr) {
        std::fprintf(stderr, "winelib loading screen: cannot open the X display\n");
        return 2;
    }

    const int screen = DefaultScreen(display);
    const int width = 1280;
    const int height = 720;
    Window window = XCreateSimpleWindow(
        display, RootWindow(display, screen), 0, 0,
        static_cast<unsigned int>(width), static_cast<unsigned int>(height), 0,
        BlackPixel(display, screen), BlackPixel(display, screen));
    XStoreName(display, window, "AnyKyty - Compiling shaders (winelib)");
    XSelectInput(display, window, ExposureMask | KeyPressMask | StructureNotifyMask);
    XMapWindow(display, window);

    GC gc = XCreateGC(display, window, 0, nullptr);
    const Colormap colormap = DefaultColormap(display, screen);
    std::array<unsigned long, Palette.size()> colors{};
    for (std::size_t index = 0; index < colors.size(); ++index) {
        colors[index] = allocate_color(display, colormap, index);
    }

    std::printf("winelib loading screen: window created %dx%d\n", width, height);
#if defined(__WINE__)
    std::printf("winelib loading screen: __WINE__ build\n");
#endif
    std::fflush(stdout);

    const auto start = std::chrono::steady_clock::now();
    const auto duration = std::chrono::duration<double>(run_seconds());
    unsigned frame = 0;
    while (std::chrono::steady_clock::now() - start < duration) {
        while (XPending(display) > 0) {
            XEvent event{};
            XNextEvent(display, &event);
            if (event.type == KeyPress) {
                frame = static_cast<unsigned>(duration.count() * 10.0);
            }
        }
        draw(display, window, gc, colors, width, height, frame++);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    XFreeGC(display, gc);
    XDestroyWindow(display, window);
    XCloseDisplay(display);
    return 0;
}
