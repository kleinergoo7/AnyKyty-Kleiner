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
# SPIRV-Tools re-audit (KI-21, W7): the checks above validate only the
# tarball's contents/checksums. A tarball not produced by package.sh in
# this run was therefore never SPIRV-audited. Audit what actually ships:
# extract the archive and run the guard on every *.prx / libkyty_gpu.a /
# relinker* found (find-based, layout-agnostic -- no internal paths
# assumed). Guard exit 1 (contamination) or 2 (missing inspector /
# unparseable input) fails this validation loudly.
# No auditable artifact => fail: this bundle shape is never PRX-less
# (package.sh --bundle; relinker is required above and the *.prx count
# above must be >0 for its grep -c to pass under pipefail), so an empty
# find means a broken bundle, not a legitimate PRX-less one.
audit_dir=$(mktemp -d)
trap 'rm -rf "$audit_dir"' EXIT
tar xzf "$ARCHIVE" -C "$audit_dir"
artifacts=()
while IFS= read -r -d '' artifact; do
  artifacts+=("$artifact")
done < <(find "$audit_dir" -type f \( -name '*.prx' -o -name 'libkyty_gpu.a' -o -name 'relinker*' \) -print0 | LC_ALL=C sort -z)
if ((${#artifacts[@]} == 0)); then
  echo "SPIRV audit: no auditable shipped binaries (*.prx/libkyty_gpu.a/relinker*) in $ARCHIVE" >&2
  exit 1
fi
echo "SPIRV audit: checking ${#artifacts[@]} shipped binary artifact(s) in $ARCHIVE"
spirv_rc=0
"$(dirname "$0")/check-shipped-spirv.sh" "${artifacts[@]}" || spirv_rc=$?
if ((spirv_rc != 0)); then
  echo "SPIRV audit FAILED (guard exit $spirv_rc) for shipped binaries in $ARCHIVE" >&2
  exit "$spirv_rc"
fi
echo "artifact validation OK: $ARCHIVE"
