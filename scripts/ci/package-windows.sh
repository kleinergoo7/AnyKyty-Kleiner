#!/usr/bin/env bash
# Assemble the no-Python Windows quickstart and its patch from an existing
# Windows native build and the Rust AnyKyty executables.
#
# Usage: package-windows.sh [--native-dir DIR] [--output DIR] [--version VER]
#   --native-dir must contain relinker.exe and libs/ (the Windows build output).
set -euo pipefail
ROOT_DIR=$(cd "$(dirname "$0")/../.." && pwd -P)
NATIVE_DIR=""
OUTPUT="$ROOT_DIR/dist-windows"
VERSION="v0.3.0"
MARCH=${MARCH:-x86-64-v3}
while (($#)); do
  case "$1" in
    --native-dir) NATIVE_DIR="$2"; shift 2 ;;
    --output) OUTPUT="$2"; shift 2 ;;
    --version) VERSION="$2"; shift 2 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
done
command -v zip >/dev/null || { echo "zip is required" >&2; exit 2; }
command -v unzip >/dev/null || { echo "unzip is required" >&2; exit 2; }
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
for required in libpkgstream.dll libc++.dll libunwind.dll libwinpthread-1.dll libc.prx; do
  if [ ! -f "$NATIVE_DIR/libs/$required" ]; then
    echo "libs/$required is missing in $NATIVE_DIR" >&2
    exit 2
  fi
done
# KI-21 shipped-binary guard: fail packaging (loudly) if SPIRV-Tools
# leaked into the PE binaries that are about to ship. Requires a
# binutils/LLVM-capable nm/objdump/strings on PATH (e.g. the WinLibs
# mingw64 bin directory); a missing tool aborts with exit 2.
for required in libSceAgcDriver.prx; do
  if [ ! -s "$NATIVE_DIR/libs/$required" ]; then
    echo "libs/$required is missing or empty in $NATIVE_DIR" >&2
    exit 1
  fi
done
guard_artifacts=("$NATIVE_DIR/relinker.exe" "$NATIVE_DIR/libs/libSceAgcDriver.prx")
if [ -f "$NATIVE_DIR/libs/kyty_gpu.prx" ]; then
  guard_artifacts+=("$NATIVE_DIR/libs/kyty_gpu.prx")
fi
"$ROOT_DIR/scripts/ci/check-shipped-spirv.sh" "${guard_artifacts[@]}"
OUT_DIR="$ROOT_DIR/build-rust"
OUT_DIR="$OUT_DIR" "$ROOT_DIR/scripts/ci/build-rust-windows.sh"
STAGE="$OUTPUT/AnyKyty-$VERSION-windows-x86_64"
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp "$OUT_DIR/AnyKyty.exe" "$OUT_DIR/AnyKytyCheck.exe" "$STAGE/"
cp "$NATIVE_DIR/relinker.exe" "$STAGE/"
cp -a "$NATIVE_DIR/libs" "$STAGE/libs"
cp "$ROOT_DIR/README-WINDOWS.md" "$STAGE/"
[ -f "$ROOT_DIR/LICENSE" ] && cp "$ROOT_DIR/LICENSE" "$STAGE/"
[ -f "$ROOT_DIR/THIRD_PARTY_NOTICES.md" ] && cp "$ROOT_DIR/THIRD_PARTY_NOTICES.md" "$STAGE/"
COMMIT=$(git -C "$ROOT_DIR" rev-parse --short=12 HEAD 2>/dev/null || echo unknown)
BRANCH=$(git -C "$ROOT_DIR" rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)
cat > "$STAGE/build-info.json" <<JSON
{
  "version": "$VERSION",
  "commit": "$COMMIT",
  "branch": "$BRANCH",
  "march": "$MARCH",
  "built_utc": "$(date -u +%Y-%m-%dT%H:%M:%SZ)",
  "quickstart": "rust"
}
JSON
( cd "$OUTPUT" && rm -f "AnyKyty-$VERSION-windows-x86_64.zip" && zip -r -9 "AnyKyty-$VERSION-windows-x86_64.zip" "AnyKyty-$VERSION-windows-x86_64" >/dev/null )

# Patch files live at the ZIP root so Explorer can overlay them.
PATCH="$OUTPUT/patch-root"
rm -rf "$PATCH"
mkdir -p "$PATCH/libs"
cp "$OUT_DIR/AnyKyty.exe" "$OUT_DIR/AnyKytyCheck.exe" "$PATCH/"
cp "$NATIVE_DIR/libs/libc.prx" "$PATCH/libs/"
cp "$ROOT_DIR/README-WINDOWS.md" "$PATCH/"
cat > "$PATCH/PATCH-NOTES.txt" <<'TXT'
AnyKyty patch

Extract these files over the full v0.2.x/v0.3.0 AnyKyty folder:
  AnyKyty.exe
  AnyKytyCheck.exe
  libs\libc.prx
  README-WINDOWS.md

Delete the old Play GTA6.cmd, Check ZAR.cmd and run-gta6.cmd if present.
This build starts app.exe directly and does not create run-gta6.cmd.
TXT
( cd "$PATCH" && rm -f "$OUTPUT/AnyKyty-$VERSION-rust-patch.zip" && zip -r -9 "$OUTPUT/AnyKyty-$VERSION-rust-patch.zip" . >/dev/null )
rm -rf "$PATCH"
( cd "$OUTPUT" && sha256sum AnyKyty-"$VERSION"-windows-x86_64.zip AnyKyty-"$VERSION"-rust-patch.zip > SHA256SUMS )
ls -lh "$OUTPUT"
