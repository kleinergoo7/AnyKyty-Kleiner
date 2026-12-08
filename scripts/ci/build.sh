#!/usr/bin/env bash
# Build Linux targets. Same commands as manual-linux.yml "Build".
# Usage: build.sh [--build-dir DIR] [--mode full|relinker|rust] [--jobs N] [--target T...]
set -euo pipefail
BUILD_DIR=build
MODE=full
JOBS=$(nproc); if [ "$JOBS" -gt 8 ]; then JOBS=8; fi
TARGETS=()
while (($#)); do
  case "$1" in
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    --mode) MODE="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    --target) TARGETS+=("$2"); shift 2 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
done
if [ "$MODE" = "rust" ]; then
  exec "$(dirname "$0")/build-rust-windows.sh"
fi
if [ "$MODE" = "rust-linux" ]; then
  exec "$(dirname "$0")/build-rust-linux.sh"
fi
if [ "${#TARGETS[@]}" -eq 0 ]; then
  if [ "$MODE" = "full" ]; then TARGETS=(kyty_gpu libs relinker)
  else TARGETS=(relinker); fi
fi
cmake --build "$BUILD_DIR" --target "${TARGETS[@]}" --parallel "$JOBS" 2>&1 | tee build.log
