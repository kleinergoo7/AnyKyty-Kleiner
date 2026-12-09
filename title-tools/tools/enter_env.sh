#!/bin/bash
# Enter the existing Ubuntu 24.04 build rootfs through noble-run.sh.
# This is for builds only; the runtime runs in the current userspace.
set -euo pipefail

ARCH_WORK=${ARCH_WORK:-$HOME/arch-work}
RUNS_ROOT=${ANYKYTY_RUNS_ROOT:-$ARCH_WORK/anykyty-runs}
ROMS_ROOT=${ANYKYTY_ROMS_ROOT:-$HOME/shared/ROMS/ps5}

cd "$ARCH_WORK"
# shellcheck disable=SC1091
source noble-binds.env
export NOBLE_BINDS="$NOBLE_BINDS $RUNS_ROOT:/runs $ROMS_ROOT:/roms:ro"
exec ./noble-run.sh "$@"
