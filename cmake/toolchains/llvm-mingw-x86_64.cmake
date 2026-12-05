# Linux-hosted llvm-mingw UCRT cross toolchain (production Windows path).
# Pinned release: llvm-mingw 20250402 (LLVM 20.1.2, UCRT, x86_64), matching
# the native Ubuntu LLVM 20.1.2 series. Override with LLVM_MINGW_ROOT in the
# environment or -DLLVM_MINGW_ROOT= for a different install.
# Usage: cmake -S <src> -B <build> -G Ninja \
#   --toolchain cmake/toolchains/llvm-mingw-x86_64.cmake
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

if(DEFINED ENV{LLVM_MINGW_ROOT} AND NOT "$ENV{LLVM_MINGW_ROOT}" STREQUAL "")
    set(LLVM_MINGW_ROOT "$ENV{LLVM_MINGW_ROOT}"
        CACHE PATH "llvm-mingw UCRT installation")
else()
    set(LLVM_MINGW_ROOT "/opt/llvm-mingw"
        CACHE PATH "llvm-mingw UCRT installation")
endif()
if(NOT EXISTS "${LLVM_MINGW_ROOT}/bin/x86_64-w64-mingw32-clang")
    message(FATAL_ERROR "LLVM_MINGW_ROOT '${LLVM_MINGW_ROOT}' has no bin/x86_64-w64-mingw32-clang: mount the pinned llvm-mingw release there")
endif()
set(CMAKE_C_COMPILER ${LLVM_MINGW_ROOT}/bin/x86_64-w64-mingw32-clang)
set(CMAKE_CXX_COMPILER ${LLVM_MINGW_ROOT}/bin/x86_64-w64-mingw32-clang++)
set(CMAKE_RC_COMPILER ${LLVM_MINGW_ROOT}/bin/x86_64-w64-mingw32-windres)

set(CMAKE_FIND_ROOT_PATH ${LLVM_MINGW_ROOT}/x86_64-w64-mingw32)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
