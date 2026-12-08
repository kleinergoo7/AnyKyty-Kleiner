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
#   scripts/ci/matrix.sh all [config...]
#   scripts/ci/matrix.sh list
#
# Environment:
#   BUILD_ROOT   build root (default <data-disk>/anykyty-builds)
#   LLVM_MINGW_ROOT  llvm-mingw installation (default /opt/llvm-mingw)
#   CCACHE       enabled when ccache is on PATH
set -euo pipefail

ROOT_DIR=$(cd "$(dirname "$0")/../.." && pwd -P)
BUILD_ROOT=${BUILD_ROOT:-<data-disk>/anykyty-builds}
export LLVM_MINGW_ROOT=${LLVM_MINGW_ROOT:-/opt/llvm-mingw}
CONFIGS=(linux-clang linux-gcc win-llvm win-gcc)

usage() {
  sed -n '2,24p' "$0" | sed 's/^# \{0,1\}//' >&2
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
      if [ ! -d /usr/include/c++/v1 ]; then
        echo "[matrix] linux-clang requires the Ubuntu noble rootfs (Clang 20 + libc++ headers)." >&2
        echo "[matrix] Run this command through $HOME/arch-work/noble-run.sh with /work/src and /work/linux-pristine bound." >&2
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
      # Distribution GCC MinGW-w64 cannot configure the guest libraries on this
      # host (its sysv_abi/SEH check fails). Validate the relinker and ABI
      # components, not a guest-runtime claim.
      extra+=(
        --toolchain "$ROOT_DIR/cmake/toolchains/mingw-w64-x86_64.cmake"
        -DANYPS5_USE_LIBCXX=OFF
        -DANYPS5_USE_LLD=OFF
        -DANYPS5_RELINKER_ONLY=ON
        -DBUILD_TESTING=OFF
      )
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
    < <(find "$dir" -maxdepth 4 -type f \( -name '*.exe' -o -name '*.dll' \) -print0)
  if ((${#files[@]} == 0)); then
    echo "[matrix] $config: no PE artifacts yet; configure/build first"
    return 0
  fi
  for file in "${files[@]}"; do
    echo "[matrix] PE $file"
    llvm-readobj --file-headers --coff-exports --coff-imports "$file" >/dev/null
    llvm-objdump -p "$file" >/dev/null
  done
  echo "[matrix] $config: PE static checks passed for ${#files[@]} artifact(s)"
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
if ((${#SELECTED[@]} == 0)); then SELECTED=("${CONFIGS[@]}"); fi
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
  all)
    for config in "${SELECTED[@]}"; do configure_one "$config"; done
    for config in "${SELECTED[@]}"; do build_one "$config" "$TARGET" "$JOBS"; done
    for config in "${SELECTED[@]}"; do static_one "$config"; done
    ;;
  *) usage ;;
esac
