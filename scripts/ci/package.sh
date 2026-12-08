#!/usr/bin/env bash
# Package the Linux release. Same command as manual-linux.yml "Package".
# Usage: package.sh [--build-dir DIR] [--output DIR] [--version VER]
set -euo pipefail
BUILD_DIR=build
OUTPUT=dist
VERSION=v0.1.0
while (($#)); do
  case "$1" in
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    --output) OUTPUT="$2"; shift 2 ;;
    --version) VERSION="$2"; shift 2 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
done
mkdir -p "$OUTPUT"
"$(dirname "$0")/build-rust-linux.sh"
python3 tools/package_release.py --platform linux --build "$BUILD_DIR" \
  --output "$OUTPUT" --version "$VERSION" --bundle --format tar.gz --compression-level 3
( cd "$OUTPUT" && sha256sum ./*.tar.gz > SHA256SUMS )
ls -lh "$OUTPUT"
