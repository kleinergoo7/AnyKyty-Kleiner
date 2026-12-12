#!/bin/sh
# Dev-fast incremental build for the noble (Ubuntu 24.04) build tree.
#
# Builds kyty_gpu_bundle plus only the requested guest PRXs (as per-module
# libs_<module> targets) instead of the full `libs` aggregate, and prints
# measured ninja edge counts before and after. See docs/dev/BUILD_ACCEL.md.
#
# Usage:
#   scripts/build_fast.sh                 # kyty_gpu_bundle + libs_fast
#   scripts/build_fast.sh libSceAgcDriver # kyty_gpu_bundle + libs_libSceAgcDriver
#   scripts/build_fast.sh --dry-run [modules...]
#
# Refuses to run while a game (*/run/app.elf) is active, and serializes
# every build under the shared build.lock flock. Production builds must
# still use the full `libs` target; this script is a development path.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(dirname -- "$SCRIPT_DIR")

BUILD_TREE_HOST=${ANYKY_BUILD_TREE_HOST:-/home/reng/arch-work/noble-linux-pristine}
BUILD_TREE_GUEST=${ANYKY_BUILD_TREE_GUEST:-/work/linux-pristine}
SRC_HOST=${ANYKY_SRC_HOST:-$REPO_ROOT}
SRC_GUEST=${ANYKY_SRC_GUEST:-/work/src}
CCACHE_HOST=${ANYKY_CCACHE_HOST:-/home/reng/arch-work/noble-ccache}
NOBLE_RUN=${ANYKY_NOBLE_RUN:-/home/reng/arch-work/noble-run.sh}
LOCK_FILE=${ANYKY_LOCK:-/mnt/hdd/anykyty-test/phase8-20261208/build.lock}
JOBS=${ANYKY_JOBS:-4}
if [ "$JOBS" -gt 4 ] 2>/dev/null; then
    echo "build_fast: parallel capped at 4 (got JOBS=$JOBS)" >&2
    JOBS=4
fi

DRY_RUN=0
MODULES=""
for arg in "$@"; do
    case "$arg" in
        -h|--help)
            sed -n '2,20p' "$0"
            exit 0
            ;;
        --dry-run)
            DRY_RUN=1
            ;;
        -*)
            echo "build_fast: unknown option: $arg" >&2
            exit 2
            ;;
        *)
            MODULES="$MODULES $arg"
            ;;
    esac
done

TARGETS="kyty_gpu_bundle"
if [ -n "$MODULES" ]; then
    for module in $MODULES; do
        TARGETS="$TARGETS libs_$module"
    done
else
    TARGETS="$TARGETS libs_fast"
fi

game_active() {
    pgrep -f '/run/app[.]elf$' >/dev/null 2>&1
}

if game_active; then
    echo "build_fast: refusing to run while a game process (/run/app.elf) is active" >&2
    pgrep -a -f '/run/app[.]elf$' >&2 || true
    exit 1
fi

# Serialize against every other build using the shared lock, then re-check
# for a game so a game started while we waited for the lock is not raced.
exec 9>"$LOCK_FILE"
flock -x 9
if game_active; then
    echo "build_fast: refusing to run while a game process (/run/app.elf) is active" >&2
    pgrep -a -f '/run/app[.]elf$' >&2 || true
    exit 1
fi

export NOBLE_BINDS="$SRC_HOST:$SRC_GUEST $BUILD_TREE_HOST:$BUILD_TREE_GUEST $CCACHE_HOST:/ccache"

count_edges() {
    # $1 = log file with ninja progress lines "[done/total] Description"
    total=$(grep -oE '\[[0-9]+/[0-9]+\]' "$1" | tail -n 1 | sed 's/.*\///;s/\].*//') || total=0
    building=$(grep -c 'Building CXX' "$1" || true)
    linking=$(grep -c 'Linking CXX shared library' "$1" || true)
    patching=$(grep -c 'Patching NIDs' "$1" || true)
    echo "planned_or_done_edges=${total:-0} building_cxx=$building linking_prx=$linking patching_nids=$patching"
}

DRY_LOG=$(mktemp "${TMPDIR:-/tmp/opencode}/build_fast-dry.XXXXXX.log")
trap 'rm -f "$DRY_LOG"' EXIT

echo "build_fast: targets: $TARGETS"
echo "build_fast: dry-run edge count (ninja -n) ..."
# shellcheck disable=SC2086
"$NOBLE_RUN" sh -c "cd $BUILD_TREE_GUEST && ninja -n $TARGETS" >"$DRY_LOG" 2>&1 || true
echo "build_fast: dry-run: $(count_edges "$DRY_LOG")"
if grep -q 'Re-running CMake' "$DRY_LOG"; then
    echo "build_fast: note: dry-run stopped at the CMake regeneration edge;" >&2
    echo "build_fast: counts above are a lower bound until the tree is reconfigured by a real build." >&2
fi

if [ "$DRY_RUN" -eq 1 ]; then
    echo "build_fast: --dry-run: no build performed"
    exit 0
fi

BUILD_LOG=$(mktemp "${TMPDIR:-/tmp/opencode}/build_fast-build.XXXXXX.log")
trap 'rm -f "$DRY_LOG" "$BUILD_LOG"' EXIT
START=$(date +%s)
echo "build_fast: building (parallel=$JOBS) ..."
# One cmake --build per target: robust across generators and keeps the
# progress denominator meaningful per target.
for target in $TARGETS; do
    # shellcheck disable=SC2086
    "$NOBLE_RUN" sh -c "cd $BUILD_TREE_GUEST && cmake --build . --target $target --parallel $JOBS" 2>&1 | tee -a "$BUILD_LOG"
done
END=$(date +%s)
echo "build_fast: real build seconds=$((END - START))"
echo "build_fast: real build: $(count_edges "$BUILD_LOG")"
