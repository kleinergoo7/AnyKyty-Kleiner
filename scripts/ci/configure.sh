#!/usr/bin/env bash
# Configure the Linux build. Same flags as manual-linux.yml "Configure".
# Usage: configure.sh [--build-dir DIR] [--mode full|relinker]
#   [--march X] [--optimize true|false] [--testing ON|OFF]
set -euo pipefail
BUILD_DIR=build
MODE=full
MARCH=x86-64-v3
OPTIMIZE=true
TESTING=OFF
PGO=""
CMAKE_OPTS=()
TOOLCHAIN=""
# Portable compiler selection: pinned gcc-14 on Ubuntu CI, native gcc on
# Fedora and other hosts. Override with CC/CXX in the environment.
# With --toolchain the toolchain file selects the compilers instead.
CC=${CC:-$(command -v gcc-14 || command -v gcc)}
CXX=${CXX:-$(command -v g++-14 || command -v g++)}
# ccache launchers only when ccache exists (same effect as CI otherwise).
LAUNCHER_ARGS=()
if command -v ccache >/dev/null 2>&1; then
  LAUNCHER_ARGS=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
fi
while (($#)); do
  case "$1" in
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    --mode) MODE="$2"; shift 2 ;;
    --march) MARCH="$2"; shift 2 ;;
    --optimize) OPTIMIZE="$2"; shift 2 ;;
    --testing) TESTING="$2"; shift 2 ;;
    --pgo) PGO="$2"; shift 2 ;;
    --toolchain) TOOLCHAIN="$2"; shift 2 ;;
    --cmake-opt) CMAKE_OPTS+=("-D$2"); shift 2 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
done
JOBS=$(nproc)
if [ "$JOBS" -gt 8 ]; then JOBS=8; fi
echo "BUILD_JOBS=$JOBS"
BUILD_JOBS=$JOBS
export BUILD_JOBS
EXTRA=()
if [ "$OPTIMIZE" = "true" ]; then EXTRA+=(-DANYPS5_LTO=ON); fi
if [ "$OPTIMIZE" = "false" ]; then EXTRA+=(-DANYPS5_KYTY_THIN_LTO=OFF); fi
if [ -n "$PGO" ]; then EXTRA+=(-DANYPS5_PGO="$PGO"); fi
if [ "$MODE" = "relinker" ]; then EXTRA+=(-DANYPS5_RELINKER_ONLY=ON -DANYPS5_LTO_EXCLUDE=); fi
LTO_JOBS=$(( BUILD_JOBS > 4 ? 4 : BUILD_JOBS ))
EXTRA+=(-DANYPS5_LTO_JOBS="$LTO_JOBS" -DANYPS5_LTO_LINK_JOBS=1)
COMPILER_ARGS=()
if [ -n "$TOOLCHAIN" ]; then
  COMPILER_ARGS=(--toolchain "$TOOLCHAIN")
else
  COMPILER_ARGS=(-DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX")
fi
cmake -S . -B "$BUILD_DIR" -G Ninja \
  "${COMPILER_ARGS[@]}" \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING="$TESTING" \
  -DANYPS5_MARCH="$MARCH" \
  -DANYPS5_MTUNE=generic \
  "${LAUNCHER_ARGS[@]}" \
  -DANYPS5_KYTY_JOBS="$(( (BUILD_JOBS + 1) / 2 ))" "${EXTRA[@]}" "${CMAKE_OPTS[@]}"
