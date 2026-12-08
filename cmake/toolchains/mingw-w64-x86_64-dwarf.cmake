# Linux-hosted MinGW-w64 GCC with a DWARF exception model.
#
# The Fedora distribution compiler uses SEH and cannot compile the project's
# System V variadic wrappers. A DWARF-configured Linux-hosted GCC (for example
# a WinLibs/MSYS2 GCC 15.2.0 build with --with-dwarf2) can. Point
# MINGW_GCC_ROOT at that installation:
#
#   export MINGW_GCC_ROOT=/path/to/mingw64
#   cmake -S . -B build -G Ninja \
#     --toolchain cmake/toolchains/mingw-w64-x86_64-dwarf.cmake
#
# The compiler must provide the __builtin_sysv_va_* extension.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

if(NOT DEFINED MINGW_GCC_ROOT OR MINGW_GCC_ROOT STREQUAL "")
    if(DEFINED ENV{MINGW_GCC_ROOT})
        set(MINGW_GCC_ROOT "$ENV{MINGW_GCC_ROOT}")
    else()
        message(FATAL_ERROR "MINGW_GCC_ROOT is not set; point it at a DWARF MinGW-w64 GCC installation")
    endif()
endif()

set(CMAKE_C_COMPILER "${MINGW_GCC_ROOT}/bin/x86_64-w64-mingw32-gcc")
set(CMAKE_CXX_COMPILER "${MINGW_GCC_ROOT}/bin/x86_64-w64-mingw32-g++")
set(CMAKE_RC_COMPILER "${MINGW_GCC_ROOT}/bin/x86_64-w64-mingw32-windres")
set(CMAKE_AR "${MINGW_GCC_ROOT}/bin/x86_64-w64-mingw32-ar")
set(CMAKE_RANLIB "${MINGW_GCC_ROOT}/bin/x86_64-w64-mingw32-ranlib")
set(CMAKE_NM "${MINGW_GCC_ROOT}/bin/x86_64-w64-mingw32-nm")
set(CMAKE_STRIP "${MINGW_GCC_ROOT}/bin/x86_64-w64-mingw32-strip")
set(CMAKE_OBJCOPY "${MINGW_GCC_ROOT}/bin/x86_64-w64-mingw32-objcopy")
set(CMAKE_OBJDUMP "${MINGW_GCC_ROOT}/bin/x86_64-w64-mingw32-objdump")
if(EXISTS "${MINGW_GCC_ROOT}/bin/x86_64-w64-mingw32-dlltool")
    set(CMAKE_DLLTOOL "${MINGW_GCC_ROOT}/bin/x86_64-w64-mingw32-dlltool")
endif()

set(CMAKE_FIND_ROOT_PATH
    "${MINGW_GCC_ROOT}/x86_64-w64-mingw32/sysroot"
    "${MINGW_GCC_ROOT}/x86_64-w64-mingw32")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
