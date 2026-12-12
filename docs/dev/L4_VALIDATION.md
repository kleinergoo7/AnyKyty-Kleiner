# L4 validation — ABI fixtures and matched L4-on/off A/B protocol

Workstream L4-VALIDATE (A3/A4). Status: host fixtures implemented and
registered (`l4_validate`, `l4_validate_import_only`,
`l4_validate_force_fallback`); the in-game matched A/B below is **not yet
executed** — game runs are main-serialized and run 6828 was active while this
round landed. No production code was changed by this round.

## 1. Evidence reconciliation (what we are actually validating)

- **Runs 6821–6825** (waves 21–24): every L4-on run terminated before
  presenting a frame with an L4-unique `std::runtime_error` —
  `sceAgcDcbSetFlip: command buffer exhausted` (6821),
  `sceAgcDcbSetFlip: invalid command buffer cursors` (6822/6823/6824A/6825),
  `sceAgcDcbSetFlip: misaligned command buffer` (681a, wave 20). Audit
  `05-blockers.md` §5.1 confirms the wave-25 root cause: the appended
  `JUMP_SLOT` sat on the csu init-array `-1` terminator at `0xA3EB700`, so
  the loader overwrote it and the walker at `app.elf:0x400010` *called the
  native packer as a constructor* (`ret=0x400064`, `RSI` = a real function
  prologue — the run-6822 probe). Two earlier lessons stack under it: the
  wrong-VA patch (wave 20) and the unhandled fail-closed sentinel leaving
  the 16-byte output unwritten while callers discarded RAX and consumed the
  output (wave 21), fixed by fallback-on-any-error plus full volatile
  restore (wave 22).
- **Run 6826** (wave 25, `3b1443f40c`): 2816 native successes,
  `fallback_n=0`, no terminate string — then repeated GPU VM faults
  (`VM_CONTEXT1_PROTECTION_FAULT_ADDR 0x0FFDAD74`, page `0x0`) and
  `SIGSEGV libSceAgcDriver.prx+0x9eaca6` with `rax=0x817d9d2f8e73938d`.
  Counters alone do **not** prove the native output bytes were correct, and
  with no L4-off control at wave 25 the final death is unattributed either
  way. That is the gap this document closes: host byte-exactness fixtures
  (§2) here, matched in-game A/B (§3) for main to run.

## 2. Host fixtures (this round, deterministic synthetic descriptors only)

Source: `core/relinker/l4/tests/L4ValidateTests.cpp`, target
`l4_validate_tests` (sources: the test TU + `Redirect.cpp` +
`NativeDescriptorPacker.cpp` + `GuestAbi.cpp`, same composition as
`l4_standalone_tests`; registration appended at EOF of
`core/relinker/CMakeLists.txt` under marker `// ACCEL-L4-VALIDATE`).

The reference model is re-derived from the documented guest semantics in
`l4/include` (descriptor layout at `GuestAbi.hpp:17-24`, error codes in
`NativeDescriptorPacker.hpp:11-19`, field2 class-mask shape from the guest
helper `0x1764420` notes; the four class-mask constants are taken from the
in-tree documentation in `NativeDescriptorPacker.cpp:30-37`, the only
in-repo source for them). The synthetic type table exercises the documented
`RawDescriptorTypeTable` encoding: types 1–8 with derived sizes 4/16/4
(shift-decoded)/1/—/—/3(probe)/0(probe), raw boundary 0x3C vs 0x3D, raw 0x40.

| Phase | What it proves | Cases |
|---|---|---|
| `direct-packer` | (a) `NativeDescriptorPacker` code + all 16 output bytes == reference model, per case; output sentinel intact on error | 30-case matrix |
| `range-direct` | (a) range-check codes `0x8A6C001B/001C/0011` directly (`001B` is unreachable through the packer — its `0x4D` gate fires first, by design — so it is asserted here) | 10 |
| `guestabi-no-trampoline` | (a)+(d) through `KytyL4DescriptorPacker`: same codes/bytes; no-table sentinel `0x8A6C0001`; throwing-table conversion (`invalid_argument`→`0x8A6C0010`, other→`0x8A6C0001`) with output untouched | 30 + 3 |
| `out-untouched` | (d) dedicated sweep: every error case leaves `PackedDescriptor` and the 16-byte output byte-identical to sentinels (the out16 lesson) | all error cases, ×2 levels |
| `fallback-equivalence` | (c) through-entry result (code + 16 bytes) == direct synthetic-guest call for every case; trampoline runs exactly once per error, never on success; throwing-table case documents that fallback masks native-code divergence by design (guest decides) | 30 + 1 |
| `volatile-preservation` | (b) all SysV volatiles (RAX, RCX, RDX, RSI, RDI, R8–R11, XMM0–15 full 128-bit), callee-saved (RBX, RBP, R12–R15) and RSP balance — native success, native error (no trampoline), fallback to a register-preserving minimal guest (guest sees exact entry state; caller sees it again), fallback to a full C++ synthetic guest (guest-entry state + callee-saved + RSP) | 4 paths |
| `known-defect-probes` | divergence probes, reported not failed (see table below) | 6 |
| `import-only` / `force-fallback` | separate ctest invocations (envs are read-once statics): import-only plans a zero-length patch; force-fallback runs the guest despite a native-ok descriptor, and without a trampoline returns the sentinel untouched (never jumps to null) | 2 + 5 checks |

Matrix error paths covered: type gate `0x8A6C0010` (incl. the dword-abuse
`type=0x10001` the 6822-era 16-bit view would have accepted), alignment
`0x8A6C0002` (size-below-gate and base alignment, incl. flag-2 nonzero
base), null base `0x8A6C000A`, stride `0x8A6C002E` (below-derived,
gate alignment, zero-stride/Field1 mismatch), range raw `0x8A6C001C`
(raw 0x3D and 0x40 through the packer), range mask `0x8A6C0011` (groups
5/6/7 and shift-9), plus success variants for flag1, flag4, flag2-null-base,
zero-stride forms, dword truncations of Field1/Field4, and derived-shift
decoding.

### Known-defect probes (documented precisely; production code not fixed this round)

| # | Probe | Input | Expected (intent/audit) | Actual (fill after run) | Verdict |
|---|---|---|---|---|---|
| 1 | gate-3 stride idiom | type 7, derived 3, gate 3, stride 3, size 16 | `0` (3 is a multiple of 3, reaches derived) | `0x8A6C002E` (stride) from `(gate-1)&stride` | **candidate** — guest-asm idiom undecidable from in-repo evidence (no proprietary bytes); needs private-DB confirmation |
| 2 | gate-0 stride idiom | type 8, raw 9, derived 0, gate 0, stride 16, field4≠0 | `0` (no gate constraint) | `0x8A6C002E` (stride) from `(0-1)&stride` underflow | **candidate**, same caveat |
| 3 | non-pow2 size alignment | type 1, size 24, base `0x8000` | `0x8A6C0002` (`0x8000 % 24 = 8`) | `0x0` — `(size-1)&base == 0` passes, packs ok | **candidate**, same caveat; real sizes are power-of-two by construction |
| 4 | YMM upper, native-success | ymm0/ymm1 full-256 sentinels across a successful call | preserved | upper qwords read back `0,0` (expected `0x3333333333333333,0x4444444444444444` / `0x7777777777777777,0x1881188118811881`) | **confirmed residual** (audit §5.1e) |
| 5 | YMM upper, fallback entry | same sentinels, error descriptor, minimal guest records at replay | guest observes caller upper halves | guest-observed upper `0,0` — legacy `movdqu` restore before the jump zeroes them | **confirmed residual** (audit §5.1e) |
| 6 | MXCSR / x87 cw, native-success | non-default MXCSR `0x5F80`, x87 cw `0x033F` across a successful call | preserved | MXCSR preserved (`probe-ok`); x87 cw read back `0x037F` vs installed `0x033F` (bit 6 differs) | MXCSR ok; x87-cw **candidate** (single reserved-ish bit; confirm against guest if ever relevant) |

Probes 1–3 only diverge for synthetic tables/sizes that cannot occur with
the real guest type table (derived sizes and sizes are power-of-two by
construction); they are recorded so a future fixture with private-DB
evidence can promote or dismiss them, not as proven in-game defects.
Probes 4–5 are the audit §5.1(e) residual, now reproduced host-side:
the naked entry saves/restores only the low 128 bits
(`GuestAbi.cpp` `movdqu` frame), so any caller keeping live YMM upper
state across the call loses it on both the native and fallback paths.
SysV-class callers should not rely on caller-saved YMM upper halves, but
the guest's own early-error paths (documented to preserve volatile
state) may — hence "confirmed residual", severity guest-dependent.

### Results (2026-12-12, Noble clang-20 build, after run 6828 exited)

```
[l4-validate] phase=direct-packer cases=30 failures=0
[l4-validate] phase=range-direct cases=10 failures=0
[l4-validate] phase=guestabi-no-trampoline cases=33 failures=0
[l4-validate] phase=out-untouched error-cases=16 failures=0
[l4-validate] phase=fallback-equivalence cases=31 failures=0
[l4-validate] phase=volatile-preservation failures=0
[l4-validate] phase=known-defect-probes defects=6 failures=0
[l4-validate] checks=398 failures=0 known-defect-probes=6
L4 validation tests passed
```

ctest: `l4_validate`, `l4_validate_import_only`,
`l4_validate_force_fallback` all **Passed**.

Pre-existing barrier found while verifying: the existing
`l4_standalone_tests` target **fails to link under Clang ThinLTO**
(`undefined symbol: gTrampolineRdi… referenced by CallPackerWithSentinels`)
— the same asm-only-symbol drop the project already guards against for
GNU in `add_test_executable` (`CMakeLists.txt:72-77`, `-fno-lto`), but the
guard does not cover Clang. Our appended registration applies the same
`-fno-lto` compile option for Clang to `l4_validate_tests` only; applying
the identical option to `l4_standalone_tests` (one line in its existing
registration block) is left to the owning session — it was out of this
round's append-only CMake ownership. Under GNU builds the existing target
is unaffected (guard already applies).

## 3. Matched in-game A/B protocol (main executes later; not run this round)

### 3.1 Invariants for every run

- Same binary revision (`git rev-parse HEAD` recorded; deploy driver/libs
  from that revision only), same `eboot.elf` input, same seed base
  (`pipeline-reliability/seed-base-10`), same duration (600 s), same stamps
  pattern. Record `sha256sum` of `eboot.elf`, the relinked `app.elf.l4`
  (where applicable) and the installed `app.elf` per run.
- One game run at a time (`pgrep -f '/run/app[.]elf$'` guard, as in
  `final/run_gameplay_input.sh:12`); restore the baseline `app.elf`
  (`cp -a` from `app.elf.before-l4-<stamp>`) before run A and after the
  last L4 run.
- Harness env reuse: `a2/l4_in_game.sh <stamp> 600` relinks with
  `KYTY_L4_REDIRECT=descriptor_packer` (relinker-process env only),
  installs `app.elf.l4`, and runs the seeded bench. Guest-visible env flows
  through `run_bench_cache.sh`'s `FORWARD_ALLOWLIST`
  (`pipeline-reliability/run_bench_cache.sh:79`, which includes
  `KYTY_L4_REDIRECT KYTY_L4_PROBE_DESC KYTY_L4_FORCE_FALLBACK
  KYTY_L4_TEST_IMPORT_ONLY`), so exporting them in the launching shell is
  sufficient — with one exception: for run D the import-only flag must
  reach the **relinker**; export it (the script inherits exported vars)
  *and* it will also be forwarded to the guest, which is harmless there.

### 3.2 Run matrix

| Run | image | game env (exported) | isolates |
|---|---|---|---|
| A (off control) | baseline `app.elf` (restore first) | `KYTY_L4_PROBE_DESC=1` (silent: no entry calls) | pre-existing death/VM-fault cadence at this revision |
| B (on) | `bash a2/l4_in_game.sh B-stamp 600` | `KYTY_L4_PROBE_DESC=1` | native packer + entry patch + trampoline |
| B2 (on, repeat) | same as B, new stamp | same as B | repeatability of counters/result distribution |
| C (force-fallback) | `bash a2/l4_in_game.sh C-stamp 600` | `KYTY_L4_PROBE_DESC=1 KYTY_L4_FORCE_FALLBACK=1` | entry patch + trampoline replay, native packer bypassed (deps skipped) |
| D (import-only) | `export KYTY_L4_TEST_IMPORT_ONLY=1; bash a2/l4_in_game.sh D-stamp 600` | `KYTY_L4_PROBE_DESC=1` | appended import / PLT / GOT mechanics only (entry bytes original) |

Commands:

```bash
H=/mnt/hdd/anykyty-test/phase8-20261208
# A: restore baseline app.elf, then standard seeded run
bash $H/final/run_gameplay_input.sh <A-stamp> 600 $H/pipeline-reliability/seed-base-10
# B, C, D:
KYTY_L4_PROBE_DESC=1 bash $H/a2/l4_in_game.sh <stamp> 600
KYTY_L4_PROBE_DESC=1 KYTY_L4_FORCE_FALLBACK=1 bash $H/a2/l4_in_game.sh <stamp> 600
KYTY_L4_TEST_IMPORT_ONLY=1 KYTY_L4_PROBE_DESC=1 bash $H/a2/l4_in_game.sh <stamp> 600
```

### 3.3 Verdict fields to extract per run (exact strings)

From `gameplay/input-<stamp>/game.log` (probe lines are throttled in
`GuestAbi.cpp`: first 32 calls, then every 64th; `[kyty-l4]` observer lines
in `L4Runtime.cpp`: first 4, then every 256th — counters are cumulative, so
the **last** line still gives exact totals):

```bash
grep -a '\[kyty-l4\] native descriptor packer executed' game.log | tail -1
  # -> n=… type=… field2=… stride=… size=… flags=… out=… result=…
  #    native_counter=… fallback_counter=… success_counter=…
grep -a '\[kyty-l4\] fallback reason=' game.log | sed 's/.*reason=\(0x[0-9a-f]*\).*/\1/' | sort | uniq -c
grep -ac '\[kyty-l4\] dependency install failed' game.log
grep -a '\[kyty-l4-probe\]' game.log   # entry/exit pairs: ret, ret_off, entry6, cont6, out16_before/after
```

Per run record: `native_counter`, `success_n` (=`success_counter`),
`fallback_n` (=`fallback_counter`; note it only counts when a trampoline is
installed, and in run C `success_counter=0` by construction — the sentinel
result is reported before the guest runs), result-code histogram,
dependency-install failures, frames (`frame-profile.txt`), and termination:

- L4-unique terminate strings (attribution keys — grep the corpus; these
  appear only in L4-on runs historically): `sceAgcDcbSetFlip: command buffer exhausted`,
  `sceAgcDcbSetFlip: invalid command buffer cursors`,
  `sceAgcDcbSetFlip: misaligned command buffer`.
- final death: `SIGSEGV … rip …+0x…` (symbolise `+0x9eaca6` this time),
  `rax`/`rdi`, first VM-fault lines in `kernel.txt` with elapsed offsets.
- alias-recurrence flags: any probe line with `ret_off=0x400064` (csu
  walker, `ret` at `0x400064`), `entry6` != `ff25…` on B/C, or `desc28`
  starting with a function prologue while `type` (high dword at +0x0C) is
  out of range — the 6822 signature. Their absence on B/C with
  `entry6=ff25…` is the runtime proof the wave-25 slot fix holds.
- out16 diffs: on probe pairs with `result=0x0`, `out16_after` must differ
  from `out16_before` exactly when the call succeeded (host fixtures prove
  the bytes; the probe samples them in-game). On any native error without
  fallback the two must be equal under the sentinel contract; with the
  trampoline installed the guest re-decides, so equality is *not* required
  there — instead B and C out16/result distributions must agree.

### 3.4 Attribution rules

- Unique-to-L4 terminate string in **B only** → native packer (or its
  result-code divergence) implicated; C exonerates the trampoline path.
- In **B and C but not D/A** → entry patch + fallback replay implicated;
  native arithmetic exonerated.
- In **D too** → import/PLT/GOT mechanics implicated, entry patch exonerated.
- In **A too** → L4 exonerated for that string (pre-existing).
- B/B2 clean (no terminate string) and A dies with the same
  `libSceAgcDriver+0x9eaca6` SIGSEGV + VM-fault cadence as 6826 → the 6826
  final death is not L4 and the wave-25 terminate fix is revalidated;
  `native_counter>0` with sampled out16 diffs correct is required before
  any "native packer works in-game" claim — counters alone never suffice.
- Repeatability: B vs B2 result-code histogram and success/fallback split
  must match up to call-count jitter from frame pacing; a histogram shift
  is a defect signal even if both runs survive.
- Any `ret_off=0x400064` (or walker-range `ret`) on B/C → slot alias has
  recurred; stop and treat as wave-≤24 regression regardless of counters.

### 3.5 Host build/run (this round's verification command)

```bash
export NOBLE_BINDS="/home/reng/arch-work/AnyKyty-Kleiner:/work/src /home/reng/arch-work/noble-linux-pristine:/work/linux-pristine /home/reng/arch-work/noble-ccache:/ccache"
pgrep -f '/run/app[.]elf$'   # must be empty before building
flock /mnt/hdd/anykyty-test/phase8-20261208/build.lock /home/reng/arch-work/noble-run.sh sh -c \
  'cd /work/linux-pristine && cmake --build . --target l4_validate_tests --parallel 4 && \
   ctest -R l4_validate --output-on-failure'
```
(ctest runs the three registered invocations with their preset envs; the
built binary is `tests/l4_validate_tests` in the build tree. Skip the
build entirely while a game process runs.)
