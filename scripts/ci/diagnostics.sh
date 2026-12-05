#!/usr/bin/env bash
# Compiler and linker diagnostics for local CI.
# Usage: diagnostics.sh [--build-dir DIR]
set -euo pipefail
BUILD_DIR=build
while (($#)); do
  case "$1" in
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
done
echo '=== host compilers ==='
gcc --version | head -1 || true
g++ --version | head -1 || true
clang --version 2>/dev/null | head -1 || echo 'no host clang'
ld.lld --version 2>/dev/null | head -1 || echo 'no lld'
echo '=== cross compilers ==='
command -v x86_64-w64-mingw32-g++ && x86_64-w64-mingw32-g++ --version | head -1 || echo 'no MinGW cross compiler'
LLVM_MINGW="$HOME/arch-work/toolchain/llvm-mingw-20261202-ucrt-ubuntu-22.04-x86_64/bin/x86_64-w64-mingw32-clang++"
[ -x "$LLVM_MINGW" ] && "$LLVM_MINGW" --version | head -1 || echo 'no pinned llvm-mingw'
echo '=== build tools ==='
cmake --version | head -1
ninja --version
echo '=== ccache ==='
ccache -s 2>/dev/null | head -8 || echo 'no ccache'
echo '=== caches ==='
du -sh "${CCACHE_DIR:-$HOME/.cache/ccache}" 2>/dev/null || true
du -sh "$BUILD_DIR/core/kyty/thinlto-cache" 2>/dev/null || echo 'no ThinLTO cache yet'
du -sh "$BUILD_DIR" 2>/dev/null || echo "no $BUILD_DIR"
echo '=== disk ==='
df -h /home /tmp 2>/dev/null | head -4
