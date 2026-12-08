#!/usr/bin/env bash
# Start the AnyKyty v0.3.0 graphical launcher.
set -euo pipefail
HERE="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
cd "$HERE"
PYTHON="${PYTHON:-python3}"
exec "$PYTHON" "$HERE/launcher.py" "$@"
