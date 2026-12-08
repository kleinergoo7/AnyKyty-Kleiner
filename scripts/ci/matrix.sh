#!/usr/bin/env bash
# Four-toolchain configure/build/static-validation matrix.
#
# Exactly four supported configurations:
#   linux-clang   Linux x86-64, Clang/LLD/libc++   (production, native)
#   linux-gcc     Linux x86-64, GCC/GNU ld/libstdc++ (portability, native)
#   win-llvm      Windows x86-64, LLVM-MinGW/LLD/libc++ (compile/static only)
#   win-gcc       Windows x86-64, GCC MinGW-w64/GNU ld/libstdc++ (compile/static only)
#
# Windows binaries are never executed. No Wine/Proton/Winelib/VM validation.
#
# Usage:
#   scripts/ci/matrix.sh configure [config...]
#   scripts/ci/matrix.sh build [config...] [--target TARGET] [--jobs N]
#   scripts/ci/matrix.sh static [config...]
#   scripts/ci/matrix.sh test [linux config...]
#   scripts/ci/matrix.sh abi-static
#   scripts/ci/matrix.sh all [config...]
#   scripts/ci/matrix.sh list
#
# Environment:
#   BUILD_ROOT   build root (default <data-disk>/anykyty-builds)
#   LLVM_MINGW_ROOT  llvm-mingw installation (default /opt/llvm-mingw)
#   MINGW_GCC_ROOT   DWARF MinGW-w64 GCC for the full win-gcc guest build
#   CCACHE       enabled when ccache is on PATH
set -euo pipefail

ROOT_DIR=$(cd "$(dirname "$0")/../.." && pwd -P)
BUILD_ROOT=${BUILD_ROOT:-<data-disk>/anykyty-builds}
export LLVM_MINGW_ROOT=${LLVM_MINGW_ROOT:-/opt/llvm-mingw}
CONFIGS=(linux-clang linux-gcc win-llvm win-gcc)

usage() {
  sed -n '2,32p' "$0" | sed 's/^# \{0,1\}//' >&2
  exit 2
}

config_build_dir() {
  printf '%s/%s\n' "$BUILD_ROOT" "$1"
}

configure_one() {
  local config=$1
  local dir
  dir=$(config_build_dir "$config")
  mkdir -p "$dir"
  local extra=(
    -DCMAKE_BUILD_TYPE=Release
    -DANYPS5_MARCH=x86-64-v3
    -DANYPS5_MTUNE=generic
    -DANYPS5_LTO=ON
    -DANYPS5_PGO=
    -DANYPS5_LTO_LINK_JOBS=1
  )
  if command -v ccache >/dev/null 2>&1; then
    extra+=(
      -DCMAKE_C_COMPILER_LAUNCHER=ccache
      -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
    )
  fi
  case "$config" in
    linux-clang)
      if ! command -v clang++ >/dev/null 2>&1 ||
         ! printf '#include <vector>\nint main(){}\n' | clang++ -std=c++20 -stdlib=libc++ -x c++ -fsyntax-only - >/dev/null 2>&1; then
        echo "[matrix] linux-clang needs a Clang with libc++ headers (for example the Ubuntu noble rootfs)." >&2
        echo "[matrix] Run this command inside that rootfs with the source and build trees bound." >&2
        exit 2
      fi
      extra+=(
        -DCMAKE_C_COMPILER=clang
        -DCMAKE_CXX_COMPILER=clang++
        -DANYPS5_USE_LIBCXX=ON
        -DANYPS5_USE_LLD=ON
        -DBUILD_TESTING=ON
      )
      ;;
    linux-gcc)
      extra+=(
        -DCMAKE_C_COMPILER=gcc
        -DCMAKE_CXX_COMPILER=g++
        -DANYPS5_USE_LIBCXX=OFF
        -DANYPS5_USE_LLD=OFF
        -DBUILD_TESTING=ON
      )
      ;;
    win-llvm)
      extra+=(
        --toolchain "$ROOT_DIR/cmake/toolchains/llvm-mingw-x86_64.cmake"
        -DANYPS5_USE_LIBCXX=ON
        -DANYPS5_USE_LLD=ON
        -DBUILD_TESTING=OFF
      )
      ;;
    win-gcc)
      if [ -n "${MINGW_GCC_ROOT:-}" ]; then
        # A DWARF-configured Linux-hosted GCC builds the full guest runtime
        # without LTO: GNU ld's PE export-symbol type check rejects the local
        # C++ lambda/template exports that ThinLTO emits. Both LLVM toolchains
        # keep ThinLTO/PGO. MINGW_GCC_ROOT must be exported for sub-builds
        # (libjpeg-turbo included).
        local mingw_sysroot="$MINGW_GCC_ROOT/x86_64-w64-mingw32/sysroot"
        local ffmpeg_prebuilt=${FFMPEG_PREBUILT_DIR:-"$BUILD_ROOT/win-llvm/externals/ffmpeg-9ac4cfd195f1"}
        extra+=(
          --toolchain "$ROOT_DIR/cmake/toolchains/mingw-w64-x86_64-dwarf.cmake"
          -DANYPS5_USE_LIBCXX=OFF
          -DANYPS5_USE_LLD=OFF
          -DBUILD_TESTING=ON
          -DANYPS5_LTO=OFF
          -DANYPS5_KYTY_THIN_LTO=OFF
          -DANYPS5_KYTY_SYSROOT="$mingw_sysroot"
          -DANYPS5_KYTY_C_COMPILER="$MINGW_GCC_ROOT/clang-wrapper/clang"
          -DANYPS5_KYTY_CXX_COMPILER="$MINGW_GCC_ROOT/clang-wrapper/clang++"
          -DFFMPEG_PREBUILT_DIR="$ffmpeg_prebuilt"
        )
        if [ ! -d "$ffmpeg_prebuilt" ]; then
          echo "[matrix] win-gcc needs FFMPEG_PREBUILT_DIR (default $ffmpeg_prebuilt is missing)." >&2
          exit 2
        fi
      else
        # The distribution GCC MinGW-w64 cannot configure the guest libraries
        # on this host (its sysv_abi/SEH check fails). Validate the relinker and
        # ABI components, not a guest-runtime claim.
        extra+=(
          --toolchain "$ROOT_DIR/cmake/toolchains/mingw-w64-x86_64.cmake"
          -DANYPS5_USE_LIBCXX=OFF
          -DANYPS5_USE_LLD=OFF
          -DANYPS5_RELINKER_ONLY=ON
          -DBUILD_TESTING=OFF
        )
      fi
      ;;
    *) echo "unknown config: $config" >&2; exit 2 ;;
  esac
  echo "[matrix] configure $config -> $dir"
  cmake -S "$ROOT_DIR" -B "$dir" -G Ninja "${extra[@]}"
}

build_one() {
  local config=$1 target=${2:-} jobs=${3:-8}
  local dir
  dir=$(config_build_dir "$config")
  [ -f "$dir/build.ninja" ] || { echo "[matrix] $config is not configured" >&2; exit 2; }
  echo "[matrix] build $config${target:+ target=$target} jobs=$jobs"
  if [ -n "$target" ]; then
    cmake --build "$dir" --target "$target" --parallel "$jobs"
  else
    cmake --build "$dir" --parallel "$jobs"
  fi
}

static_one() {
  local config=$1
  [ "$config" = "win-llvm" ] || [ "$config" = "win-gcc" ] || return 0
  local dir
  dir=$(config_build_dir "$config")
  [ -d "$dir" ] || { echo "[matrix] $config is not configured" >&2; exit 2; }
  echo "[matrix] static validation $config"
  # PE inspection is compile-time/static only. Never execute the binaries.
  local files=()
  while IFS= read -r -d '' file; do files+=("$file"); done \
    < <(find -L "$dir" -maxdepth 6 -type f \( -name '*.exe' -o -name '*.dll' -o -name '*.prx' \) \
        -not -path '*/CMakeFiles/*' -print0)
  if ((${#files[@]} == 0)); then
    echo "[matrix] $config: no PE artifacts; build the configuration before static validation" >&2
    return 1
  fi
  for file in "${files[@]}"; do
    echo "[matrix] PE $file"
    llvm-readobj --file-headers --coff-exports --coff-imports --unwind "$file" >/dev/null
    llvm-objdump -p "$file" | sed -n 's/^[[:space:]]*DLL Name: /[matrix] dependency /p' | sort -u
  done
  echo "[matrix] $config: PE headers/imports/exports/unwind checked for ${#files[@]} artifact(s)"
}

if (($# == 0)); then usage; fi
ACTION=$1; shift
if [ "$ACTION" = "list" ]; then printf '%s\n' "${CONFIGS[@]}"; exit 0; fi
SELECTED=()
TARGET=""
JOBS=8
while (($#)); do
  case "$1" in
    --target) TARGET="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    -h|--help) usage ;;
    *) SELECTED+=("$1"); shift ;;
  esac
done
if ((${#SELECTED[@]} == 0)); then
  if [ "$ACTION" = "test" ]; then SELECTED=(linux-clang linux-gcc); else SELECTED=("${CONFIGS[@]}"); fi
fi
for config in "${SELECTED[@]}"; do
  case " ${CONFIGS[*]} " in
    *" $config "*) ;;
    *) echo "unknown config: $config" >&2; exit 2 ;;
  esac
done
case "$ACTION" in
  configure) for config in "${SELECTED[@]}"; do configure_one "$config"; done ;;
  build) for config in "${SELECTED[@]}"; do build_one "$config" "$TARGET" "$JOBS"; done ;;
  static) for config in "${SELECTED[@]}"; do static_one "$config"; done ;;
  test)
    for config in "${SELECTED[@]}"; do
      case "$config" in
        linux-clang|linux-gcc) ;;
        *) echo "[matrix] test only applies to Linux configurations: $config" >&2; exit 2 ;;
      esac
      dir=$(config_build_dir "$config")
      [ -f "$dir/build.ninja" ] || { echo "[matrix] $config is not configured" >&2; exit 2; }
      ctest --test-dir "$dir" --output-on-failure
    done
    ;;
  abi-static) "$ROOT_DIR/scripts/ci/windows-abi-static.sh" ;;
  all)
    for config in "${SELECTED[@]}"; do configure_one "$config"; done
    for config in "${SELECTED[@]}"; do build_one "$config" "$TARGET" "$JOBS"; done
    for config in "${SELECTED[@]}"; do static_one "$config"; done
    ;;
  *) usage ;;
esac
