#!/usr/bin/env bash
# Build and run the Windows-specific pkgstream reader as a native winelib
# executable on Linux.  This is a developer/test build: it still requires a
# working Wine runtime, but no Windows installation or VM.
set -euo pipefail
ROOT_DIR=$(cd "$(dirname "$0")/../.." && pwd -P)
BUILD_DIR=${BUILD_DIR:-"$ROOT_DIR/build-winelib"}
WINE=${WINE:-wine}
WINEPREFIX=${WINEPREFIX:-"$HOME/.wine"}
JOBS=${JOBS:-$(nproc)}
BUILD_TYPE=${BUILD_TYPE:-Release}

for tool in winegcc wineg++ wine; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "$tool was not found. Install Wine's development package (wine-devel on Fedora, wine64-dev on Debian/Ubuntu)." >&2
    exit 2
  fi
done

cmake -S "$ROOT_DIR/pkgstream" -B "$BUILD_DIR" -G Ninja \
  -DCMAKE_C_COMPILER="$(command -v winegcc)" \
  -DCMAKE_CXX_COMPILER="$(command -v wineg++)" \
  -DCMAKE_SYSTEM_NAME=Linux \
  -DANYPS5_WINELIB=ON \
  -DPKGSTREAM_STATIC_TEST=ON \
  -DCMAKE_BUILD_TYPE="$BUILD_TYPE"
cmake --build "$BUILD_DIR" --parallel "$JOBS"
WINE_DIR=$(dirname "$WINE")
PATH="$WINE_DIR:$PATH" WINEPREFIX="$WINEPREFIX" WINEARCH=win64 \
  WINEDEBUG="${WINEDEBUG:--all}" \
  WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-mscoree,mshtml=}" DISPLAY="${DISPLAY:-:0}" \
  "$BUILD_DIR/pkgstream_cpu_test.exe"
