#!/usr/bin/env bash
# Validate release artifacts: checksums, contents, runtime dependencies.
# Usage: validate-artifacts.sh [--output DIR] [--version VER]
set -euo pipefail
OUTPUT=dist
VERSION=v0.3.0
while (($#)); do
  case "$1" in
    --output) OUTPUT="$2"; shift 2 ;;
    --version) VERSION="$2"; shift 2 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
done
( cd "$OUTPUT" && sha256sum -c SHA256SUMS )
ARCHIVE=$(ls "$OUTPUT"/AnyKyty-"$VERSION"-linux-x86_64.tar.gz)
tar tzf "$ARCHIVE" | sed -n '1,20p'
tar tzf "$ARCHIVE" | grep -E '(^|/)relinker$' || { echo "relinker missing in archive"; exit 1; }
tar tzf "$ARCHIVE" | grep -c '\.prx$'
tar tzf "$ARCHIVE" | grep 'libpkgstream\.so' || { echo "libpkgstream.so missing"; exit 1; }
tar tzf "$ARCHIVE" | grep 'launcher/' >/dev/null || { echo "launcher missing"; exit 1; }
tar tzf "$ARCHIVE" | grep 'launcher/anykyty-tool' >/dev/null || { echo "anykyty-tool missing"; exit 1; }
tar tzf "$ARCHIVE" | grep 'docs/' >/dev/null || { echo "docs missing"; exit 1; }
echo "artifact validation OK: $ARCHIVE"
