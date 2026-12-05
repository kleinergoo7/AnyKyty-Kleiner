#!/usr/bin/env bash
# Linux-hosted Windows cross-compilation configure (experimental, Phase 1).
# Path B (preferred): pinned llvm-mingw UCRT toolchain.
# Path A (fallback):   distribution MinGW-w64 GCC (ABI baseline only).
#
# Known limitation (documented, not worked around): build-time executables
# such as nid_patcher are built with the target compiler, so a full cross
# build cannot run its own patching/custom commands on Linux. Isolated
# components (pkgstream, relinker with ANYPS5_RELINKER_ONLY) configure and
# compile; the complete guest runtime still needs a native Windows runner
# until host/target tool separation exists (Phase 2).
#
# Usage: configure-windows.sh [--toolchain llvm-mingw|mingw] [--build-dir DIR]
#   [--march X] [--optimize true|false]
set -euo pipefail
TOOLCHAIN=llvm-mingw
BUILD_DIR=build-windows-cross
MARCH=x86-64-v3
OPTIMIZE=true
while (($#)); do
  case "$1" in
    --toolchain) TOOLCHAIN="$2"; shift 2 ;;
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    --march) MARCH="$2"; shift 2 ;;
    --optimize) OPTIMIZE="$2"; shift 2 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
done
ROOT_DIR=$(cd "$(dirname "$0")/../.." && pwd -P)
if [ "$TOOLCHAIN" = "llvm-mingw" ]; then
  TOOLCHAIN_FILE="$ROOT_DIR/cmake/toolchains/llvm-mingw-x86_64.cmake"
else
  TOOLCHAIN_FILE="$ROOT_DIR/cmake/toolchains/mingw-w64-x86_64.cmake"
fi
EXTRA=()
if [ "$OPTIMIZE" = "true" ]; then EXTRA+=(-DANYPS5_LTO=ON); fi
cmake -S . -B "$BUILD_DIR" -G Ninja \
  --toolchain "$TOOLCHAIN_FILE" \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DANYPS5_MARCH="$MARCH" \
  -DANYPS5_MTUNE=generic \
  "${EXTRA[@]}"
