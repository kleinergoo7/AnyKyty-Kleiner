#!/usr/bin/env bash
# AnyKyty Linux PGO training launcher.
set -euo pipefail

HERE="$(cd -- "$(dirname -- "$0")" && pwd)"
cd "$HERE"

STAMP="$(date -u +%Y%m%dT%H%M%SZ)"
PROFILE_DIR="$HERE/profiles-$STAMP"
mkdir -p "$PROFILE_DIR"

# One raw file per process and module. A fresh directory per training session
# prevents counters from a previous run being merged twice.
export LLVM_PROFILE_FILE="$PROFILE_DIR/anykyty-%p-%m.profraw"
export KYTY_PGO_DIR="$PROFILE_DIR"
export KYTY_PGO_DUMP_SECONDS="${KYTY_PGO_DUMP_SECONDS:-10}"

cat <<EOF
AnyKyty Linux PGO training
==========================
Instrumented build. Profile files are written to:
  $PROFILE_DIR

Run a representative workload: several titles, both graphics modes, at least
60 seconds per scene. Exit the workload normally when done.
EOF

if [[ -f "$HERE/launcher/launcher.py" ]]; then
    PYTHON="${PYTHON:-python3}"
    "$PYTHON" "$HERE/launcher/launcher.py"
else
    echo
    echo "Run your normal AnyKyty workload from $HERE, then press Enter."
    read -r _
fi

COUNT="$(find "$PROFILE_DIR" -name '*.profraw' | wc -l | tr -d ' ')"
if [[ "$COUNT" == "0" ]]; then
    echo "No .profraw files found. The workload did not load the instrumented libs." >&2
    exit 1
fi

ARCHIVE="$HERE/anykyty-pgo-profiles-$STAMP.tar.zst"
tar -C "$PROFILE_DIR" -cf - . | zstd -T0 -19 --rm -f -q -o "$ARCHIVE"

echo
echo "Wrote $ARCHIVE"
echo "Return that archive; do not merge or edit the .profraw files."
