#!/usr/bin/env bash
# Build the real Kyty compile-notice ("Compiling shaders") loading screen as a
# winelib .exe.so and run it through the generated launcher.  The window is a
# native X11 window; the executable is ELF, not a PE file.
set -euo pipefail
ROOT_DIR=$(cd "$(dirname "$0")/../.." && pwd -P)
BUILD_DIR=${BUILD_DIR:-"$ROOT_DIR/build-winelib-loading"}
WINE=${WINE:-wine}
WINEPREFIX=${WINEPREFIX:-"$HOME/.wine"}
JOBS=${JOBS:-$(nproc)}
DISPLAY=${DISPLAY:-:0}
SECONDS_TO_RUN=${ANYKYTY_LOADING_SECONDS:-8}
SCREENSHOT=${WINELIB_SCREENSHOT:-"$BUILD_DIR/loading-screen.png"}

for tool in winegcc wineg++ wine file readelf; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "$tool was not found. Install Wine's development package (wine-devel on Fedora, wine64-dev on Debian/Ubuntu)." >&2
    exit 2
  fi
done

cmake -S "$ROOT_DIR/winelib-loading" -B "$BUILD_DIR" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ROOT_DIR/cmake/toolchains/winelib.cmake" \
  -DANYPS5_WINELIB=ON \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build "$BUILD_DIR" --parallel "$JOBS"

echo "== $BUILD_DIR/anykyty_loading.dll.so"
file "$BUILD_DIR/anykyty_loading.dll.so"
if file "$BUILD_DIR/anykyty_loading.dll.so" | grep -q 'PE32'; then
  echo "error: the loading renderer was built as a Windows PE file" >&2
  exit 1
fi
readelf -h "$BUILD_DIR/anykyty_loading.dll.so" | sed -n -e 's/^  Class:.*/&/p' \
  -e 's/^  Type:.*/&/p' -e 's/^  Machine:.*/&/p'
readelf -d "$BUILD_DIR/anykyty_loading.dll.so" | grep -E 'NEEDED|Operating System specific'

echo "== $BUILD_DIR/loading_screen.exe.so"
file "$BUILD_DIR/loading_screen.exe.so"
if file "$BUILD_DIR/loading_screen.exe.so" | grep -q 'PE32'; then
  echo "error: the loading screen was built as a Windows PE file" >&2
  exit 1
fi
readelf -h "$BUILD_DIR/loading_screen.exe.so" | sed -n -e 's/^  Class:.*/&/p' \
  -e 's/^  Type:.*/&/p' -e 's/^  Machine:.*/&/p'
readelf -d "$BUILD_DIR/loading_screen.exe.so" | grep -E 'NEEDED|Operating System specific'
echo "== $BUILD_DIR/loading_screen.exe"
file "$BUILD_DIR/loading_screen.exe"

WINE_DIR=$(dirname "$WINE")
LOG="$BUILD_DIR/loading-screen.out"
rm -f "$SCREENSHOT" "$LOG"
PATH="$WINE_DIR:$PATH" WINEPREFIX="$WINEPREFIX" WINEARCH=win64 \
  WINEDEBUG="${WINEDEBUG:--all}" \
  WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-mscoree,mshtml=}" DISPLAY="$DISPLAY" \
  ANYKYTY_LOADING_SECONDS="$SECONDS_TO_RUN" \
  "$BUILD_DIR/loading_screen.exe" >"$LOG" 2>&1 &
PID=$!
cleanup() {
  kill "$PID" 2>/dev/null || true
  wait "$PID" 2>/dev/null || true
}
trap cleanup EXIT

WID=""
if command -v xdotool >/dev/null 2>&1; then
  for _ in $(seq 1 50); do
    WID=$(xdotool search --name 'AnyKyty - Compiling shaders' 2>/dev/null | head -1 || true)
    [ -n "$WID" ] && break
    sleep 0.1
  done
fi

if [ -z "$WID" ]; then
  echo "error: the winelib loading-screen window did not appear" >&2
  cat "$LOG" >&2
  exit 1
fi
echo "window: $(xdotool getwindowname "$WID")"
if command -v maim >/dev/null 2>&1; then
  sleep 1
  maim -i "$WID" "$SCREENSHOT"
  file "$SCREENSHOT"
  echo "screenshot: $SCREENSHOT"
fi

wait "$PID"
cat "$LOG"
