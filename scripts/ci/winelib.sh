#!/usr/bin/env bash
# Build and run the Windows-specific pkgstream reader as native winelib ELF
# objects on Linux.  This is a developer/test build: it still requires a
# working Wine runtime, but no Windows installation or VM.
#
# Produces:
#   pkgstream.dll.so           ELF shared object with Wine DLL metadata
#   pkgstream_cpu_test.exe.so  ELF executable that imports pkgstream.dll
#   pkgstream_cpu_test.exe     the generated winelib shell launcher
set -euo pipefail
ROOT_DIR=$(cd "$(dirname "$0")/../.." && pwd -P)
BUILD_DIR=${BUILD_DIR:-"$ROOT_DIR/build-winelib"}
WINE=${WINE:-wine}
WINEPREFIX=${WINEPREFIX:-"$HOME/.wine"}
JOBS=${JOBS:-$(nproc)}
BUILD_TYPE=${BUILD_TYPE:-RelWithDebInfo}
STATIC_TEST=${STATIC_TEST:-0}

for tool in winegcc wineg++ wine file readelf; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "$tool was not found. Install Wine's development package (wine-devel on Fedora, wine64-dev on Debian/Ubuntu)." >&2
    exit 2
  fi
done

verify_elf() {
  local path=$1
  echo "== $path"
  file "$path"
  if file "$path" | grep -q 'PE32'; then
    echo "error: $path is a Windows PE file, not an ELF winelib object" >&2
    exit 1
  fi
  readelf -h "$path" | sed -n -e 's/^  Class:.*/&/p' -e 's/^  Type:.*/&/p' \
    -e 's/^  Machine:.*/&/p'
  readelf -d "$path" | grep -E 'NEEDED|Operating System specific'
}

verify_launcher() {
  local path=$1
  echo "== $path"
  file "$path"
  if ! file "$path" | grep -q 'shell script'; then
    echo "error: $path is not the generated winelib shell launcher" >&2
    exit 1
  fi
}

build_and_run() {
  local build_dir=$1
  local static_test=$2

  cmake -S "$ROOT_DIR/pkgstream" -B "$build_dir" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT_DIR/cmake/toolchains/winelib.cmake" \
    -DANYPS5_WINELIB=ON \
    -DPKGSTREAM_STATIC_TEST="$static_test" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE"
  cmake --build "$build_dir" --parallel "$JOBS"

  if [ "$static_test" = "ON" ]; then
    verify_elf "$build_dir/pkgstream_cpu_test.exe.so"
  else
    verify_elf "$build_dir/pkgstream.dll.so"
    verify_elf "$build_dir/pkgstream_cpu_test.exe.so"
  fi
  verify_launcher "$build_dir/pkgstream_cpu_test.exe"

  WINE_DIR=$(dirname "$WINE")
  PATH="$WINE_DIR:$PATH" WINEPREFIX="$WINEPREFIX" WINEARCH=win64 \
    WINEDEBUG="${WINEDEBUG:--all}" \
    WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-mscoree,mshtml=}" DISPLAY="${DISPLAY:-:0}" \
    "$build_dir/pkgstream_cpu_test.exe"
}

build_and_run "$BUILD_DIR" OFF
if [ "$STATIC_TEST" = "1" ]; then
  build_and_run "${STATIC_BUILD_DIR:-$ROOT_DIR/build-winelib-static}" ON
fi
