// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 AnyKyty contributors

// Winelib loading-screen host.
//
// This is the .exe.so.  It imports anykyty_loading.dll through Wine's loader
// and calls the renderer through its C ABI.  The elapsed-time and module-path
// calls go through the Win32 API.

#include "renderer.h"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {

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
    char module[MAX_PATH]{};
    const DWORD module_length = GetModuleFileNameA(nullptr, module, sizeof(module));
    std::printf("winelib loading host: %s\n", module_length != 0 ? module : "(unknown module)");
#if defined(__WINE__)
    std::printf("winelib loading host: __WINE__ build\n");
#endif

    if (!anykyty_loading_open(1280, 720)) {
        std::fprintf(stderr, "winelib loading host: %s\n", anykyty_loading_last_error());
        return 2;
    }
    std::printf("winelib loading host: title=%s\n", anykyty_loading_title());
    std::fflush(stdout);

    const double seconds = run_seconds();
    const ULONGLONG start = GetTickCount64();
    int frame = 0;
    while (static_cast<double>(GetTickCount64() - start) < seconds * 1000.0) {
        if (!anykyty_loading_step(frame++)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    anykyty_loading_close();
    std::printf("winelib loading host: closed after %d frames\n", frame);
    std::fflush(stdout);
    return 0;
}
