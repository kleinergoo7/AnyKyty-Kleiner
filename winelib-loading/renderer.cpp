// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 AnyKyty contributors

// Winelib loading-screen renderer.
//
// Built as an ELF .dll.so with Wine DLL metadata.  The C ABI is exported
// through anykyty_loading.spec; the importing .exe.so calls it through Wine's
// loader.  The window itself is a native X11 window, while the module path and
// elapsed-time calls go through the Win32 API.

#include "renderer.h"

#include "graphics/presentation/precompileNotice.h"
#include "prx/libSceAgcDriver/Execution/include/PerformanceOverlay.hpp"
#include "prx/libSceAgcDriver/KytyShim/src/CompileNotice.hpp"

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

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

constexpr const char* WindowTitle = "AnyKyty - Compiling shaders (winelib)";

struct State {
    Display* display = nullptr;
    Window window = 0;
    GC gc = nullptr;
    Colormap colormap = 0;
    int width = 0;
    int height = 0;
    std::array<unsigned long, Palette.size()> colors{};
    std::string error;
    bool open = false;
};

State& state() {
    static State value;
    return value;
}

void set_error(const char* message) {
    state().error = message == nullptr ? "unknown error" : message;
}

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

void draw(unsigned frame) {
    auto& s = state();
    update_notice(frame);

    AgcDriver::OverlayLayout layout;
    KytyShim::CompileNotice::LayOut(
        layout,
        VkExtent2D{static_cast<std::uint32_t>(s.width), static_cast<std::uint32_t>(s.height)},
        true);

    XSetForeground(s.display, s.gc, BlackPixel(s.display, DefaultScreen(s.display)));
    XFillRectangle(s.display, s.window, s.gc, 0, 0, static_cast<unsigned int>(s.width),
                   static_cast<unsigned int>(s.height));
    for (const auto& rect : layout.rects) {
        if (rect.width <= 0 || rect.height <= 0) continue;
        const auto color = std::min<std::size_t>(rect.color, s.colors.size() - 1);
        XSetForeground(s.display, s.gc, s.colors[color]);
        XFillRectangle(s.display, s.window, s.gc, rect.x, rect.y,
                       static_cast<unsigned int>(rect.width),
                       static_cast<unsigned int>(rect.height));
    }
    XFlush(s.display);
}

} // namespace

extern "C" {

int anykyty_loading_open(int width, int height) {
    auto& s = state();
    if (s.open) return 1;
    if (width <= 0 || height <= 0) {
        set_error("invalid window size");
        return 0;
    }
    s.display = XOpenDisplay(nullptr);
    if (s.display == nullptr) {
        set_error("cannot open the X display");
        return 0;
    }
    const int screen = DefaultScreen(s.display);
    s.width = width;
    s.height = height;
    s.window = XCreateSimpleWindow(
        s.display, RootWindow(s.display, screen), 0, 0,
        static_cast<unsigned int>(width), static_cast<unsigned int>(height), 0,
        BlackPixel(s.display, screen), BlackPixel(s.display, screen));
    XStoreName(s.display, s.window, WindowTitle);
    XSelectInput(s.display, s.window, ExposureMask | KeyPressMask | StructureNotifyMask);
    XMapWindow(s.display, s.window);
    s.gc = XCreateGC(s.display, s.window, 0, nullptr);
    s.colormap = DefaultColormap(s.display, screen);
    for (std::size_t index = 0; index < s.colors.size(); ++index) {
        s.colors[index] = allocate_color(s.display, s.colormap, index);
    }

    std::printf("winelib loading renderer: anykyty_loading.dll\n");
    std::printf("winelib loading screen: window created %dx%d\n", width, height);
    std::fflush(stdout);

    s.open = true;
    return 1;
}

int anykyty_loading_step(int frame) {
    auto& s = state();
    if (!s.open) {
        set_error("the loading window is not open");
        return 0;
    }
    while (XPending(s.display) > 0) {
        XEvent event{};
        XNextEvent(s.display, &event);
        if (event.type == KeyPress) return 0;
    }
    draw(static_cast<unsigned>(std::max(frame, 0)));
    return 1;
}

void anykyty_loading_close(void) {
    auto& s = state();
    if (!s.open) return;
    if (s.gc != nullptr) XFreeGC(s.display, s.gc);
    if (s.window != 0) XDestroyWindow(s.display, s.window);
    if (s.display != nullptr) XCloseDisplay(s.display);
    s = State{};
}

const char* anykyty_loading_title(void) {
    return WindowTitle;
}

const char* anykyty_loading_last_error(void) {
    return state().error.c_str();
}

} // extern "C"
