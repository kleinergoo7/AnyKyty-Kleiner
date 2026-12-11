#!/usr/bin/env bash
# FRIDA-VALIDATE
#
# run_probe.sh - build the descriptor-packer contract probe against the
# private frida-gum development build and run its self tests.
#
# It builds two artifacts:
#   contract_probe      executable: --selftest and in-process attach mode
#   libcontract_probe.so shared library: LD_PRELOAD mode for a game run
#
# and then:
#   1. runs `contract_probe --selftest` (toy function, 13 cases)
#   2. builds a tiny non-PIE fixture and LD_PRELOADs the probe into it to
#      exercise the exact in-game code path (constructor attach, capture,
#      independent comparison, destructor summary) without the game.
#
# It never builds the emulator and never starts a GPU/game run.
#
# Usage:
#   tools/frida/run_probe.sh [--build-only] [--selftest-only]
#
# Environment:
#   GUM_BUILD  frida-gum build dir (default /mnt/hdd/anykyty-re/oss/frida-gum-build)
#   OUTDIR     artifact dir (default /tmp/opencode/frida-contract-probe)
#   CC         compiler (default gcc)

set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
GUM_BUILD=${GUM_BUILD:-/mnt/hdd/anykyty-re/oss/frida-gum-build}
OUTDIR=${OUTDIR:-/tmp/opencode/frida-contract-probe}
CC=${CC:-gcc}

BUILD_ONLY=0
SELFTEST_ONLY=0
for arg in "$@"; do
  case "$arg" in
    --build-only) BUILD_ONLY=1 ;;
    --selftest-only) SELFTEST_ONLY=1 ;;
    -h|--help)
      sed -n '2,30p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *)
      echo "run_probe.sh: unknown option $arg" >&2
      exit 2
      ;;
  esac
done

if [ ! -d "$GUM_BUILD" ]; then
  echo "run_probe.sh: frida-gum build dir not found: $GUM_BUILD" >&2
  exit 1
fi

export PKG_CONFIG_PATH="$GUM_BUILD/meson-uninstalled:$GUM_BUILD/meson-private${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

if ! pkg-config --exists frida-gum-1.0; then
  echo "run_probe.sh: frida-gum-1.0.pc not found under $GUM_BUILD" >&2
  exit 1
fi

GUM_CFLAGS=$(pkg-config --cflags frida-gum-1.0)
GUM_LIBS=$(pkg-config --libs frida-gum-1.0)
RPATH="-Wl,-rpath,$GUM_BUILD/gum"

mkdir -p "$OUTDIR"

echo "== building contract_probe (executable)"
# shellcheck disable=SC2086
$CC -O2 -g -Wall -Wextra $GUM_CFLAGS \
  "$HERE/contract_probe.c" -o "$OUTDIR/contract_probe" \
  $GUM_LIBS $RPATH

echo "== building libcontract_probe.so (LD_PRELOAD)"
# shellcheck disable=SC2086
$CC -O2 -g -Wall -Wextra -fPIC -shared -DCONTRACT_PROBE_LIB $GUM_CFLAGS \
  "$HERE/contract_probe.c" -o "$OUTDIR/libcontract_probe.so" \
  $GUM_LIBS $RPATH

if [ "$BUILD_ONLY" -eq 1 ]; then
  echo "== build only; artifacts in $OUTDIR"
  exit 0
fi

echo "== running --selftest"
"$OUTDIR/contract_probe" --selftest

if [ "$SELFTEST_ONLY" -eq 1 ]; then
  exit 0
fi

echo "== running LD_PRELOAD smoke fixture (no game)"
cat > "$OUTDIR/probe_fixture.c" <<'EOF'
/* FRIDA-VALIDATE: non-PIE fixture for the LD_PRELOAD probe path. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Type table snapshot read by the probe: type 2 -> raw 5 -> entry 5. */
uint64_t fixture_type_index[0x4e] = { [2] = 5 };
uint8_t fixture_type_entries[0x40 * 10] = { [5 * 10 + 3] = 3 };

static int fixture_calls;

__attribute__((noinline))
uint64_t fixture_packer (uint64_t out, uint64_t desc)
{
  uint8_t bytes[16] = {
    0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00,
    0x78, 0x56, 0x34, 0x12, 0xbc, 0x2a, 0x00, 0x20,
  };

  (void) desc;

  /* Second call deliberately corrupts the output word. */
  if (fixture_calls++ == 1)
    bytes[15] ^= 0x01;

  if (out != 0)
    memcpy ((void *) (uintptr_t) out, bytes, sizeof (bytes));

  return 0;
}

int main (void)
{
  uint8_t desc[0x28];
  uint8_t out[16];

  memset (desc, 0, sizeof (desc));
  *(uint64_t *) (desc + 0x00) = 0x1000;
  *(uint64_t *) (desc + 0x08) = 0x0000000212345678ull; /* type 2 */
  *(uint32_t *) (desc + 0x10) = 0xABC;
  *(uint32_t *) (desc + 0x14) = 8;
  *(uint64_t *) (desc + 0x18) = 0x100;
  *(uint64_t *) (desc + 0x20) = 2;

  memset (out, 0, sizeof (out));
  fixture_packer ((uint64_t) (uintptr_t) out, (uint64_t) (uintptr_t) desc);
  fixture_packer ((uint64_t) (uintptr_t) out, (uint64_t) (uintptr_t) desc);

  return 0;
}
EOF

$CC -O0 -g -Wall -Wextra -no-pie "$OUTDIR/probe_fixture.c" \
  -o "$OUTDIR/probe_fixture"

sym() { nm -n "$OUTDIR/probe_fixture" | awk -v s="$1" '$3 == s { print "0x" $1; exit }'; }
PACKER=$(sym fixture_packer)
TYPE_INDEX=$(sym fixture_type_index)
TYPE_ENTRIES=$(sym fixture_type_entries)

if [ -z "$PACKER" ] || [ -z "$TYPE_INDEX" ] || [ -z "$TYPE_ENTRIES" ]; then
  echo "run_probe.sh: fixture symbols not found" >&2
  exit 1
fi

echo "   target=$PACKER type_index=$TYPE_INDEX type_entries=$TYPE_ENTRIES"

set +e
KYTY_CONTRACT_PROBE_TARGET="$PACKER" \
KYTY_CONTRACT_PROBE_TYPE_INDEX="$TYPE_INDEX" \
KYTY_CONTRACT_PROBE_TYPE_ENTRIES="$TYPE_ENTRIES" \
KYTY_CONTRACT_PROBE_THROTTLE=all \
LD_PRELOAD="$OUTDIR/libcontract_probe.so" \
  "$OUTDIR/probe_fixture" > "$OUTDIR/preload-smoke.log" 2>&1
FIXTURE_RC=$?
set -e

if [ "$FIXTURE_RC" -ne 0 ]; then
  echo "run_probe.sh: fixture exited $FIXTURE_RC" >&2
  cat "$OUTDIR/preload-smoke.log" >&2
  exit 1
fi

if ! grep -q 'verdict\[PASS\]=1' "$OUTDIR/preload-smoke.log" ||
   ! grep -q 'verdict\[FAIL_OUTPUT\]=1' "$OUTDIR/preload-smoke.log"; then
  echo "run_probe.sh: unexpected preload smoke verdicts:" >&2
  cat "$OUTDIR/preload-smoke.log" >&2
  exit 1
fi

echo "== preload smoke OK (1 PASS + 1 detected FAIL_OUTPUT)"
echo
echo "== in-game template (main decides the run; no game run here)"
cat <<EOF
  # compute the load bias from /proc/<pid>/maps (0 for a non-PIE image)
  # then, in the game process:
  KYTY_CONTRACT_PROBE_BIAS=0x<bias> \\
  KYTY_CONTRACT_PROBE_OUT=/tmp/opencode/frida-contract-probe/game.log \\
  LD_PRELOAD=$OUTDIR/libcontract_probe.so \\
    <game command line>

  # optional overrides:
  #   KYTY_CONTRACT_PROBE_VA=0x175FE50
  #   KYTY_CONTRACT_PROBE_TARGET=0x<absolute runtime address>
  #   KYTY_CONTRACT_PROBE_TYPE_INDEX=0x<A2C51A0+bias>
  #   KYTY_CONTRACT_PROBE_TYPE_ENTRIES=0x<A2C5760+bias>
  #   KYTY_CONTRACT_PROBE_THROTTLE=32:64|all|none
  #   KYTY_CONTRACT_PROBE_FINGERPRINT=55:48   (refuse on prologue mismatch)
  #   KYTY_CONTRACT_PROBE_OFF=1     (load the .so but do not hook)
EOF
