#!/usr/bin/env bash
# Assemble the no-Python Windows quickstart from an existing Windows native build
# and the Rust AnyKyty.exe.
#
# Usage: package-windows.sh [--native-dir DIR] [--output DIR] [--version VER]
#   --native-dir must contain relinker.exe and libs/ (the Windows build output).
set -euo pipefail
ROOT_DIR=$(cd "$(dirname "$0")/../.." && pwd -P)
NATIVE_DIR=""
OUTPUT="$ROOT_DIR/dist-windows"
VERSION="v0.2.0"
while (($#)); do
  case "$1" in
    --native-dir) NATIVE_DIR="$2"; shift 2 ;;
    --output) OUTPUT="$2"; shift 2 ;;
    --version) VERSION="$2"; shift 2 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
done
if [ -z "$NATIVE_DIR" ]; then
  if [ -d "$ROOT_DIR/build-win" ]; then
    NATIVE_DIR="$ROOT_DIR/build-win"
  else
    echo "--native-dir is required (a directory with relinker.exe and libs/)" >&2
    exit 2
  fi
fi
if [ ! -f "$NATIVE_DIR/relinker.exe" ]; then
  echo "relinker.exe not found in $NATIVE_DIR" >&2
  exit 2
fi
if [ ! -d "$NATIVE_DIR/libs" ]; then
  echo "libs/ not found in $NATIVE_DIR" >&2
  exit 2
fi
"$ROOT_DIR/scripts/ci/build-rust-windows.sh"
STAGE="$OUTPUT/AnyKyty-$VERSION-windows-x86_64"
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp "$ROOT_DIR/build-rust/AnyKyty.exe" "$STAGE/"
cp "$NATIVE_DIR/relinker.exe" "$STAGE/"
cp -a "$NATIVE_DIR/libs" "$STAGE/libs"
cp "$ROOT_DIR/README-WINDOWS.md" "$STAGE/"
cat > "$STAGE/Play GTA6.cmd" <<'BAT'
@echo off
cd /d "%~dp0"
AnyKyty.exe %*
if errorlevel 1 pause
BAT
cat > "$STAGE/Check ZAR.cmd" <<'BAT'
@echo off
cd /d "%~dp0"
AnyKyty.exe diag-gui
if errorlevel 1 pause
BAT
( cd "$OUTPUT" && zip -r -9 "AnyKyty-$VERSION-windows-x86_64.zip" "AnyKyty-$VERSION-windows-x86_64" >/dev/null )
sha256sum "$OUTPUT/AnyKyty-$VERSION-windows-x86_64.zip" > "$OUTPUT/SHA256SUMS"
ls -lh "$OUTPUT"
