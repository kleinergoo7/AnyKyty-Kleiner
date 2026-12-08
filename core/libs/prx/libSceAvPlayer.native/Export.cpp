#include "prx/libSceAvPlayer.native/include/Api.hpp"
#include <cstdarg>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libSceAvPlayer/include/LogCallback.hpp"

extern "C" {

#if APS5_SYSV_VA_EXPLICIT
int APS5_VABI sceAvPlayerPrintf(const char* format, ...) __attribute__((naked)) {
    APS5_SYSV_VA_WRAPPER(sceAvPlayerPrintf, 1, 0);
}
#endif
APS5_VA_BODY_INTRO int APS5_VABI APS5_VA_BODY(sceAvPlayerPrintf)(const char* format APS5_VA_TAIL) {
    if (!format) return -1;
#ifdef _WIN32
    APS5_SYSV_VA_LIST arguments;
    APS5_SYSV_VA_START(arguments, format);
    const int result = SceAvPlayerWriteLog(format, reinterpret_cast<VaList*>(arguments));
    APS5_SYSV_VA_END(arguments);
#else
    std::va_list arguments;
    va_start(arguments, format);
    const int result = SceAvPlayerWriteLog(format, reinterpret_cast<VaList*>(arguments));
    va_end(arguments);
#endif
    return result;
}

int APS5_VABI sceAvPlayerVprintf(const char* format, VaList* arguments) {
    if (!format) return -1;
    return SceAvPlayerWriteLog(format, arguments);
}

}
