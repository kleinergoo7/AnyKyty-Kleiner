# Linux-hosted llvm-mingw UCRT cross toolchain (Phase 2 path B).
# Pinned release; override LLVM_MINGW_ROOT for a different install.
# Usage: cmake -S <src> -B <build> -G Ninja \
#   --toolchain cmake/toolchains/llvm-mingw-x86_64.cmake
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(LLVM_MINGW_ROOT
    "$ENV{HOME}/arch-work/toolchain/llvm-mingw-20261202-ucrt-ubuntu-22.04-x86_64"
    CACHE PATH "llvm-mingw UCRT installation")
set(CMAKE_C_COMPILER ${LLVM_MINGW_ROOT}/bin/x86_64-w64-mingw32-clang)
set(CMAKE_CXX_COMPILER ${LLVM_MINGW_ROOT}/bin/x86_64-w64-mingw32-clang++)
set(CMAKE_RC_COMPILER ${LLVM_MINGW_ROOT}/bin/x86_64-w64-mingw32-windres)

set(CMAKE_FIND_ROOT_PATH ${LLVM_MINGW_ROOT}/x86_64-w64-mingw32)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
