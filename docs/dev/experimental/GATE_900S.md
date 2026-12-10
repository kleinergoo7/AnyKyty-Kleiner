# GATE_900S — 900 s gate runbook (prep only, no run launched)

**Status:** prep document, 2026-12-10. No build was run and **no game run
was launched** while preparing this runbook. Branch verified at prep:
`experimental/engine-native-backend` (the branch line in
`NATIVE_BACKEND_PLAN.md` §13 agrees; the older header in §0 of that plan
names a superseded branch). This file is the only deliverable of the prep
workstream; script changes below are for the main session to make.

Sources read for this runbook: `docs/dev/NATIVE_BACKEND_PLAN.md` §§13–15
(2026-12-10 amendment, controlling), `docs/STATUS.md`,
`/mnt/hdd/anykyty-test/phase8-20261208/final/run_gameplay_input.sh`,
`/mnt/hdd/anykyty-test/phase8-20261208/pipeline-reliability/run_bench_cache.sh`
(current state, incl. freshness guards), and the env-gated replacement
code in `core/kyty/graphics/host_gpu/renderer/renderCompute.cpp`.

## 0. Gate definition (exact)

> **G1:** reproducible, correctly rendered, player-controlled gameplay at
> **≥3 actual rendered FPS sustained ≥900 s**, zero device loss, zero
> kernel ring-gfx timeouts, zero guest watchdog failures, zero skipped
> essential operations.

Binding semantics (plan §§0, 13–15):

- Loading/presentation FPS **never** counts as gameplay FPS. The
  reachable-3D baseline was ~0.2 actual FPS; player-controlled gameplay
  has not yet been demonstrated. Report **cold / warm / steady**
  separately, always.
- "Sustained ≥900 s" means 900 s of the **steady, player-controlled**
  window (§3.4), not 900 s of wall clock spent loading. Total session
  duration must therefore be 900 s **plus** the measured startup
  allowance; the verdict is computed on the steady window, not on the
  harness duration argument.
- Milestones folded into this gate (plan §13): **M2** (zero ring
  timeouts in a 900 s seed run), **M3** (animated, non-identical
  consecutive scene frames at steady cadence), **M4 = G1**
  (player-controlled gameplay at 3–5 actual FPS). **M5** (four
  toolchains + two reviews) is *not* part of the 900 s run itself but
  remains required before claiming G2/G3.
- "Reproducible": a single pass is a *candidate* pass. G1 is confirmed
  only by a second run under the same PRX sha256, seed counts and env
  table (§1.6) with the same verdict.

### Run labelling (mandatory)

| Label | Meaning |
|---|---|
| **L3 gate** | At least one replacement flip (§1.6) was ON, its preconditions were met *before* launch, and its `replaced` counter moved in-run. May be cited as L3-C1/C2/C3 evidence (plan §14). |
| **Stability gate** | No flip met its preconditions (or no flip was claimed); all `*_REPLACE` off. Tests M2 stability only. Must never be reported as an L3 gate or as G1 progress beyond stability. |
| **Invalid** | Freshness guards tripped (stale log/profile accepted warning), env actually reaching the guest differs from the table, or a claimed flip never fired (`replaced=0`). Discard; do not quote any FPS from it. |

## 1. Pre-flight checklist

Variables used below (export once, reuse everywhere):

```bash
STAMP=gate900-$(date +%Y%m%d-%H%M%S)          # fresh, never reused
BASE=/mnt/hdd/anykyty-test/phase8-20261208/pipeline-reliability/seed-base-10
RUN=/home/reng/arch-work/anykyty-runs/2026-12-06-gta6
OUT=/mnt/hdd/anykyty-test/phase8-20261208/gameplay/input-$STAMP
BENCH=/mnt/hdd/anykyty-test/phase8-20261208/pipeline-reliability/bench-$STAMP-input
```

### 1.1 Fresh stamp and clean bench/output dirs

- [ ] `STAMP` is new; neither `$OUT` nor `$BENCH` exists beforehand
      (both harnesses `rm -rf` their dirs — `run_gameplay_input.sh:14`,
      `run_bench_cache.sh:48` — but verify absence first so a reused
      stamp cannot silently destroy the previous run's evidence):
  ```bash
  ls -d "$OUT" "$BENCH" 2>&1   # both must be "No such file or directory"
  ```
- [ ] Pass the seed base **explicitly** as arg 3. Trap:
      `run_gameplay_input.sh:8` defaults to `seed-base-8` when arg 3 is
      omitted — a gate run without arg 3 silently uses the wrong seed.

### 1.2 PRX sha256 recorded + deployed copy verified

The guest-visible modules for this gate are `libSceAgcDriver.prx`
(builder-token minting, `EntryGpu.cpp`) and `libSceAgc.prx`
(`Dispatch.cpp` builder shadow), deployed under `$RUN/opt/libs/`.
Rollback dirs (`libs.rollback-*`) must not be used.

- [ ] Record sha256 of the **built** PRX produced by the main session's
      build (path recorded in the run notes), then of the **deployed**
      copy, and confirm they are identical:
  ```bash
  sha256sum "$RUN/opt/libs/libSceAgcDriver.prx" "$RUN/opt/libs/libSceAgc.prx"
  sha256sum <built-libSceAgcDriver.prx> <built-libSceAgc.prx>   # must match
  ```
  Snapshot at prep time (re-record at pre-flight; do not trust it):
  `libSceAgcDriver.prx 92805707…4985e8` (24 MB, 2026-12-10 21:10),
  `libSceAgc.prx aebc3c01…643dc0e3c`. `opt/build-info.json` is stale
  w.r.t. a PRX-only redeploy — never cite it as the PRX identity.
- [ ] Also record `relinker`, `libc.prx`, `libkernel.prx`,
      `libSceVideoOut.prx` hashes (per phase8 `final/CHECKLIST.md`).
- [ ] Record `git -C /home/reng/arch-work/AnyKyty-Kleiner rev-parse HEAD`
      and `git status --short`. At prep the tree was **dirty** (e.g.
      `EntryGpu.cpp`, `visibility.*`, `bufferCache.*`,
      `pipelineCache.*`, `renderDraw.cpp`, `seed_merge.py` modified) —
      a gate PRX built from a dirty tree is legal only if the dirty
      file list and HEAD are both recorded in the evidence bundle.

### 1.3 seed-base-10 integrity (manifest counts)

- [ ] Required files present (`run_bench_cache.sh:40-43` enforces the
      first two and aborts otherwise):
  `$BASE/PPSA38500_01.002.001.kpm`,
  `$BASE/PPSA38500_01.002.001.compute-v1/` (binaries),
  `$BASE/PPSA38500_01.002.001.code`, `.use`, `PPSA38500.bin`,
  `PPSA38500.renderer.bin`, `PPSA38500.linked-v1/`.
- [ ] Record counts + kpm hash *before* launch (the harness
      auto-merges learned pipelines back into `$BASE` after the run —
      `run_gameplay_input.sh:65-78`, config-gated atomic merge via
      `scripts/seed_merge.py`, previous seed kept at `$BASE.old` — so
      pre/post counts are both evidence):
  ```bash
  wc -l  "$BASE/PPSA38500_01.002.001.kpm"
  grep -c '^M ' "$BASE/PPSA38500_01.002.001.kpm"
  ls "$BASE/PPSA38500_01.002.001.compute-v1" | wc -l
  ls "$BASE/PPSA38500.linked-v1" | wc -l
  sha256sum "$BASE/PPSA38500_01.002.001.kpm"
  ```
  Snapshot at prep (re-measure; do not trust): kpm 6,482 lines / 3,042
  `M` lines, sha256 `b4fd9751…a09c4e09c`; compute-v1 3,073 files;
  linked-v1 745 files; 3,823 files total, 769 MB.

### 1.4 No orphan game process

- [ ] ```bash
  pgrep -f '/run/app[.]elf$'    # must print nothing
  ```
  Both harnesses also refuse to start if this matches
  (`run_gameplay_input.sh:13`, `run_bench_cache.sh:19-22`, exit 2) —
  but a pre-flight failure here means an orphan owns the GPU; stop and
  clean up before anything else. A wedged orphan after a ring timeout
  is investigated, not killed-and-retried blindly (§2).

### 1.5 Disk space

- [ ] ```bash
  df -h /mnt/hdd "$RUN"
  ```
  Runbook thresholds (abort pre-flight if below): ≥20 GB free on the
  evidence filesystem (`/mnt/hdd`) and ≥10 GB free on the RUN
  filesystem (game logs + FrameProfile accumulate there). **Prep-time
  warning:** `/home` had only **8.1 GB free (99 %)** and `/mnt/hdd`
  93 GB free (93 %) — free space on `/home` before the gate or the
  profile copy step is the likeliest silent failure.

### 1.6 Harness freshness guards — verified in current script state

Re-read `run_bench_cache.sh` before launch; the guards below were
present at prep (line numbers may shift if main patches the script —
verify by content, not number):

| Guard | Location | Effect |
|---|---|---|
| Orphan refusal | lines 19–22 | exit 2 if `app.elf` already running |
| Pixel-guard refusal | lines 23–26 | exit 2 if `KYTY_GUARD_PIXEL_LOOPS` set (gate must be unguarded) |
| Base-inside-output refusal | lines 27–31 | exit 2 if seed base lies inside the run dir (would be `rm -rf`'d) |
| Base validation before delete | lines 33–46 | seeded mode requires kpm + compute-v1 dir *before* `rm -rf "$OUT"` |
| Fresh game log only | lines 104–113 | copies only a `game-*.log` with mtime ≥ start−5 s; else `WARNING: no fresh game log…` and **no** log copy |
| Fresh FrameProfile only | lines 118–123 | same mtime rule for `_FrameProfile` dirs; else `WARNING: no fresh FrameProfile dir…` |
| Kernel window bounded | lines 115–116 | `journalctl -k --since START --until END`, filtered `amdgpu\|ring\|reset\|VM fault\|device lost` |

- [ ] `grep -n 'newermt\|stale\|already running\|GUARD_PIXEL' run_bench_cache.sh`
      returns all of the above. Any missing guard ⇒ **Invalid** run
      risk; do not launch until main restores it.
- [ ] Post-run: `grep -c WARNING "$BENCH/result.txt"` must be `0`.
      A WARNING means the evidence is stale/absent ⇒ verdict **Invalid**
      regardless of FPS (§3).

### 1.7 Env for the gate attempt — exact precondition table

**Critical plumbing fact (verified at prep):** neither harness forwards
arbitrary outer-shell env into the guest. `run_bench_cache.sh:88-98`
passes an explicit `--env` list to `tools/run_session.py`
(`ANYPS5_FULLSCREEN=windowed`, `SDL_VIDEODRIVER=x11`,
`KYTY_ASYNC_PIPELINES=0`, `KYTY_SHADER_CACHE_STAMP=$STAMP`,
`KYTY_PIPELINE_CACHE_ALLOW_GROWTH=1`, resolutions). **Main must patch
the script's `--env` list before the gate**; setting the variables in
the launching shell alone does nothing. Verify after patching by
`grep` on the script *and* by the recorded env (§1.8) in the run.

All flips default OFF in code (env must equal exactly `1`).
Shadow mode never suppresses the guest dispatch in any of the three
modules; sampled dispatches stay shadow+guest even in replace mode
(live oracle). `KYTY_SUBMIT_STATS=1` enables the 10 s `[kyty-pm4-elim]`
line (`commandScheduler.cpp:246`).

> **Correction (2026-12-10, DOC-PM4 / PM4-AUDIT-2):** the prefix-scan and
> argsgen rows below previously claimed **no in-code shadow-evidence
> minimum** — that is stale. Both now have an in-code evidence gate
> (≥64 ok shadow compares, 0 mismatches, accumulated in-process) which
> requires `SHADOW=1` together with `REPLACE=1`; replace-only never opens.
> The visibility row gains its countword/ticket-delta/diversity conditions.
> Evidence: `PM4_COUNTERS.md` §7 (D3, §7.6) and the gate code cited there.

| Flip (env pair) | Guest hash | In-code replacement gate | Runbook precondition (prior *shadow-only* run, same PRX+seed) | Token / RA precondition | If unmet |
|---|---|---|---|---|---|
| **Prefix-scan** `KYTY_PREFIXSCAN_SHADOW=1` + `KYTY_PREFIXSCAN_REPLACE=1` | `817d9d2f8e73938d` | hash ∧ builder RA == `0x9330eb6` (`kPrefixScanDominantBuilderRa`) ∧ proof gates (magic pair, host-verified count, subgroup 64, 1×1×1, A/B ident). **Corrected 2026-12-10:** in-code evidence minimum **now exists** — replacement requires **in-process** `scan_shadow_compared ≥64 ∧ scan_shadow_mismatched==0` (ok compares only, accumulated every 64th dispatch; gate in `TryPrefixScanAtDispatchSite`, `renderCompute.cpp:1970–1974`), checked **before** recording. Compares accumulate **only under `KYTY_PREFIXSCAN_SHADOW=1`** (`sampled_shadow`, `renderCompute.cpp:1300`), so the gate needs `SHADOW=1` **with** `REPLACE=1` — replace-only keeps compared=0 and *never* fires (falls back via the `shadow-evidence-gate` fallback). RA comes from `ComputeDispatchTrace` ⇒ requires `KYTY_COMPUTE_DISPATCH_ORIGINS=1`, else RA=0 and replacement *never* fires. | `[prefixscan-shadow]` compares **≥64, mismatched=0**, with **both branches exercised** (plan §15.1: init ∧ merge; evidence in `match branch=init/merge … compared=… mismatched=0` lines and/or `branch_init>0 ∧ branch_merge>0` in the last `[prefixscan] hist` line). | `[l3-shadow-token] summary`: **matched>0, mismatched=0** (requires `KYTY_L3_BUILDER_SHADOW=1`; token path is log-only and is *not* the code gate for this replace — it is runbook evidence that builder attribution aligns). | REPLACE off → **stability gate** |
| **Argsgen** `KYTY_ARGSGEN_SHADOW=1` + `KYTY_ARGSGEN_REPLACE=1` | `d812658a…` finalizer (`kArgsGenGuestFinalizerHash`) | `ValidateArgsGenDesc` + SRT cross-checks (counters/lo/hi ident, flag word). No RA gate. **Corrected 2026-12-10:** in-code evidence minimum **now exists** — replacement requires **in-process** `argsgen_shadow_compared ≥64 ∧ argsgen_shadow_mismatched==0` (ok compares only; gate `renderCompute.cpp:3317–3321`), checked **before** recording. Compares accumulate **only under `KYTY_ARGSGEN_SHADOW=1`** (every-64th samples, `renderCompute.cpp:2800`), so the gate needs `SHADOW=1` **with** `REPLACE=1` — replace-only keeps compared=0 and *never* fires (falls back via the `shadow-evidence-gate` fallback). | `[argsgen-shadow]` compares **≥64, mismatched=0** (last `match … compared=… mismatched=0` line; sampled every 64th dispatch). | None in code. Token not required for this flip. | REPLACE off → **stability gate** |
| **Visibility** `KYTY_VISIBILITY_SHADOW=1` + `KYTY_VISIBILITY_REPLACE=1` | `fb3ca6c727da6121` | **In-code:** builder RA == `0x9357eb9` (`kVisBuilderRa`, needs `KYTY_COMPUTE_DISPATCH_ORIGINS=1`) ∧ **in-process** `shadow_compared ≥64 ∧ shadow_mismatched==0` (`kVisEvidenceMin`, accumulated from every-64th samples even in replace mode) ∧ **countword evidence `cw_compared ≥64 ∧ cw_mismatched==0`** (`vis_countword_compared/_mismatched`) ∧ **`ticket_delta_seen==0`** ∧ **`diversity_mask==0xF`** (`kVisDiversityAll=0xf`, all four buckets seen; gate `renderCompute.cpp:4164–4166`) — **corrected 2026-12-10** to add the countword/ticket/diversity conditions ∧ subgroup/geometry/SRT proof gates. | `[visibility] summary`: `shadow_compared ≥64, shadow_mismatched=0` in a prior shadow-only run (in-run accumulation alone does not qualify the gate as pre-validated L3). | RA gate above is in-code; token matched>0 recommended as cross-evidence, not a code gate. | REPLACE off → **stability gate** |

Mandatory instrumentation for **every** labelled gate run (not flips):
`KYTY_SUBMIT_STATS=1`, `KYTY_GPU_BREADCRUMBS=1` (plus
`KYTY_GPU_BREADCRUMBS_FILE=<path under the evidence dir, never /tmp>`;
writer snapshots every 2 s), and `KYTY_COMPUTE_DISPATCH_ORIGINS=1`
whenever a RA-gated flip (prefix-scan or visibility) is claimed.
Fixed by the harness and not to be overridden:
`KYTY_ASYNC_PIPELINES=0`, `KYTY_GUARD_PIXEL_LOOPS` unset,
`KYTY_PIPELINE_CACHE_ALLOW_GROWTH=1`, windowed X11, 1280×720 output
(bench args in `run_gameplay_input.sh:17`).

**Decision rule:** each flip is decided independently per the table.
Any flip whose precondition is unmet runs with `*_REPLACE` unset/0
(its `*_SHADOW=1` may stay on — shadow is evidence-gathering only) and
the run is labelled **stability gate**, even if the other two flips
are live. A stability-gate pass satisfies M2 only.

### 1.8 Record the intended env, then launch

- [ ] Save the env *as intended to reach the guest* into the evidence
      bundle before launch and diff against §1.7:
  ```bash
  mkdir -p "$OUT"
  env | grep -E '^(KYTY|ANYPS5|APS5|SDL)_' | sort > "$OUT/intended-env.txt"
  ```
  (Main's patched script should also echo the `--env` values it passes
  into `$BENCH/config.txt`; absence of a claimed flip there ⇒ Invalid.)
- [ ] Launch (one run only, no retry loop):
  ```bash
  bash /mnt/hdd/anykyty-test/phase8-20261208/final/run_gameplay_input.sh \
      "$STAMP" "$DURATION" "$BASE"
  ```
  `DURATION` ≥ 900 + measured startup allowance (§0).

## 2. In-run monitoring (read-only only)

Run from a second terminal. Do not attach debuggers, do not start a
second instance, do not write into `$BENCH`/`$OUT` except the separate
monitor log. Poll every 30–60 s:

1. **Kernel ring check** (the abort trigger):
   ```bash
   journalctl -k --since "$START" --no-pager 2>/dev/null \
     | grep -iE 'amdgpu|ring|reset|VM fault|device lost' | tail -20
   ```
   (`START` = launch time, ISO format, same value the bench script
   records in `result.txt`.)
2. **Wedge-candidate watch** — live game log (newest under
   `$RUN/logs/game-*.log`), pipeline stalls and breadcrumbs:
   ```bash
   grep -aE 'Pipeline stall:|\[kyty-gpl\] stall|ring gfx|device lost|ErrorDeviceLost' \
       "$RUN"/logs/game-*.log 2>/dev/null | tail -20
   tail -5 "$BREADCRUMBS_FILE"        # must keep advancing (2 s writer)
   ```
   A stall line alone is a watch item; a ring timeout is an abort (§2.1).
3. **Frame-profile growth** — newest profile dir must keep gaining
   files/bytes; a flat profile for >120 s while screenshots continue
   is a wedge candidate to note with timestamps:
   ```bash
   find "$RUN/distrobox-data/profiles" -path '*_FrameProfile*' -newermt "$START" \
       -printf '%T@ %p\n' 2>/dev/null | sort -nr | head -3
   ```
4. **Screenshot animation check** — the harness already captures
   window-targeted `shot-$i.png` every ~5 s into `$OUT`:
   ```bash
   sha256sum "$OUT"/shot-*.png 2>/dev/null | tail -6   # hashes must keep changing
   ```
   Identical consecutive hashes during the gameplay segment ⇒ not
   animated (M3 fail candidate); record which shot indices froze.

### 2.1 Abort rules

- **One ring timeout stops the test.** On any kernel `ring gfx
  timeout` / soft-recovery / device-lost line (§2 item 1): stop the
  run immediately (terminate harness/game), capture the journal window,
  last screenshots, breadcrumbs file and frame-profile dir *as-is*.
  **Do not restart or stress a wedged GPU.** Verdict: **FAIL (M2)**;
  the timeout timestamp and last tick are the headline result.
- **Guest watchdog failure or guest/host crash = failed gate.**
  Terminators to record verbatim (pattern + timestamp + last log line):
  guest fatal/abort-stub exit, `SIGSEGV`/`SIGBUS` host exception,
  non-zero `rc=` in `result.txt`, or a guest watchdog abort in the game
  log. Record *which* terminator ended the run; a run ended by a crash
  at 899 s is a fail, not a near-pass.
- Abort also on: second `app.elf` appearing, evidence filesystem
  filling (§1.5 thresholds), or loss of the X11 window (input evidence
  impossible). Note the abort reason in the monitor log.

## 3. Post-run verdict procedure

Exact extraction commands (`$OUT`/`$BENCH`/`$START` as in §1;
`$GAME` = `$OUT/game.log`):

```bash
cat "$BENCH/result.txt"                       # rc=, start=, end=; WARNINGs?
grep -c WARNING "$BENCH/result.txt"           # must be 0, else Invalid (§1.6)

# Ring timeouts / device loss (kernel + game log)
grep -ciE 'ring gfx timeout'        "$BENCH/kernel.txt" "$GAME" 2>/dev/null
grep -ciE 'soft recovered|device lost|ErrorDeviceLost|VM fault' \
    "$BENCH/kernel.txt" "$GAME" "$OUT/session.log" 2>/dev/null

# Watchdog traps / crashes / terminator
grep -aiE 'watchdog|SIGSEGV|SIGBUS|host exception|segfault|guest.*fatal' \
    "$GAME" "$OUT/session.log" 2>/dev/null | head -20
tail -3 "$GAME" "$OUT/session.log"            # record terminator line verbatim

# Skipped essential operations (frame profile is authoritative)
grep -E '^rendering:' "$OUT/frame-profile.txt"
grep -acE 'skipped .*dispatch|dependency-blocked' "$GAME" 2>/dev/null
```

Per-module native/replaced/shadow counts — take the **last** cumulative
line of each series (counters are monotonic in-process; if a series is
absent, its flip never fired):

```bash
grep -a '\[kyty-pm4-elim\]'        "$GAME" | tail -1   # native_pct = headline
grep -a '\[prefixscan\] hist'     "$GAME" | tail -1   # ops, branch_init/merge, replaced, ra_*
grep -aE '\[prefixscan-(shadow|replace)\]' "$GAME" | tail -3
grep -a '\[argsgen-replace\] replaced' "$GAME" | tail -1
grep -aE '\[argsgen-shadow\]'     "$GAME" | tail -2   # last compared=/mismatched=
grep -a '\[visibility\] summary'  "$GAME" | tail -1   # seen/shadow_compared/shadow_mismatched/replaced/fallbacks
grep -a '\[visibility-replace\]'  "$GAME" | tail -3   # ra-gate + replaced
grep -a '\[l3-shadow-token\] summary' "$GAME" | tail -1   # matched/mismatched/empty/minted
grep -a '\[l3-shadow-token\]'     "$GAME" | tail -2   # fallback if no summary emitted
```

Note: `[*-replace] fallback reason=…` lines are **not** skipped
operations — the guest dispatch ran. Only frame-profile `skipped`
counts against the gate. Also note shadow `match` lines are only
logged for the first few compares (prefix-scan/argsgen) — the last
shadow line's `compared=/mismatched=` counters are as-of that log
point, not necessarily final; quote them as such, and prefer the
periodic `[visibility] summary` / `[prefixscan] hist` lines where
available.

### 3.1 Animated-frame verification (M3)

```bash
sha256sum "$OUT"/shot-*.png | awk '{print $1}' > /tmp/g900-hashes.txt  # scratch only
awk 'NR>1 && $0!=prev {d++} {prev=$0} END {print "distinct-consecutive:", d, "of", NR-1}' /tmp/g900-hashes.txt
```
(Scratch file only — evidence stays in `$OUT`.) Requirement: in the
steady window (§3.2), consecutive screenshots are **non-identical**
(≥90 % of consecutive pairs differ) **and** an operator has visually
confirmed player-controlled 3D gameplay (not loading/menu/compile
screen) in the steady-window shots. Hash churn on a loading progress
bar does not satisfy M3.

### 3.2 FPS computation (actual rendered, methodology)

Source: `tools/frame-profile.py` output (`$OUT/frame-profile.txt`),
**not** the harness screenshot cadence and not presentation/flip rate.

- **Cold:** time to first presented frame (`startup: frame … first
  presented at … s`, incl. its `share` of frame time). No FPS quoted.
- **Warm:** first 60 s after the first presented frame.
- **Steady (the gate number):** `after it N frames in S s (F fps)`
  from the `after_startup` summary, **minus** the 60 s warm tail
  (frames/s in the remaining window, stated explicitly in the report).
  The tool's headline `X frames in Y s (Z fps)` mixes startup in and
  must not be quoted as the gate FPS. Cross-check with the
  `game: … flips …` line: if flips ≫ steady frames, presentation is
  ahead of rendering — investigate, do not average them.
- Applied only to windows whose screenshots show player-controlled 3D
  gameplay (§3.1). A steady number computed over loading/menu content
  is rejected by definition (§0).

### 3.3 Verdict matrix

| Criterion | Pass requires |
|---|---|
| Freshness | `WARNING` count = 0; env in evidence matches §1.7 |
| Ring / device | kernel + game-log ring-timeout count = 0, device-lost = 0 |
| Watchdog / crash | no watchdog trap, no SIGSEGV-class terminator; `rc=0` or clean harness exit |
| Skipped ops | frame-profile `rendering: no skipped operations…` (skipped = 0, null_images = 0) |
| Actual FPS | steady (§3.2) ≥ 3.0, over a steady player-controlled window ≥ 900 s |
| Animation (M3) | §3.1 satisfied in the steady window |
| L3 claim (only if labelled L3) | each claimed flip: precondition met pre-launch (§1.7), `replaced > 0` in-run, `[kyty-pm4-elim]` native_pct moved vs a flips-off baseline, shadow mismatched = 0 in-run |
| Reproducibility | second identical-verdict run (§0) before claiming G1 confirmed |

Any failed row ⇒ gate **FAIL** (or **Invalid** for the freshness/env
rows). State cold/warm/steady FPS, frame times p50/p90/p99/max from
`after_startup`, late-compile count (`compiles` in frame-profile), and
the terminator if the run ended early.

## 4. Evidence bundle layout

Everything under the harness-created `$OUT` (gameplay) and `$BENCH`
(bench) dirs — never `/tmp`:

```
gameplay/input-$STAMP/            (harness + operator)
├── intended-env.txt              §1.8 (operator, pre-launch)
├── preflight.txt                 §1.2–1.5 outputs (hashes, counts, df, git)
├── shot-*.png  window.txt        harness screenshots/input evidence
├── bench.log  seed-merge.log     harness logs (merge result + post counts)
├── result.txt  frame-profile.txt kernel.txt  game.log   (copied by harness)
└── verdict.md                    §3 extraction outputs + matrix (operator)

pipeline-reliability/bench-$STAMP-input/
├── config.txt  result.txt  session.log  pipeline-lines.log
├── kernel.txt  game.log  frame-profile.txt
├── FrameProfile/  PipelineCache/  session-*.json
└── (breadcrumbs file copy, if KYTY_GPU_BREADCRUMBS_FILE pointed here)
```
Plus a monitor log from §2 (timestamps of ring checks, stall watches,
abort if any). Private captures/logs/caches stay outside Git (plan §2).

## 5. STATUS.md entry template

Add as a new dated section at the top of `docs/STATUS.md` (below the
v0.3.0 intro block; newest-first is the existing convention). Copy,
fill every field, delete inapplicable rows — do not edit old entries.

```markdown
## 2026-12-10 GATE_900S attempt (<stamp>) — <PASS|FAIL|INVALID> (<L3|stability> gate)

- Verdict: <one line; terminator if ended early>
- Label: <L3 gate|stability gate> — flips ON: <prefix-scan|argsgen|
  visibility|none> (preconditions: <shadow compared/mismatched per
  module, token matched/mismatched, RA evidence>)
- Identity: HEAD <sha> (+dirty list), PRX sha256 libSceAgcDriver
  <…> == deployed <…>, libSceAgc <…>; seed-base-10 pre counts
  <kpm lines/M-lines/compute-v1/linked-v1/kpm sha> → post-merge <…>
- Duration: wall <s> (result.txt start/end), steady window <s>
- FPS (actual rendered, player-controlled): cold <startup s>,
  warm <fps>, steady <fps> (frames/window, §3.2 method); frame p50/
  p90/p99/max <ms>; late compiles <n>
- Animation (M3): consecutive-screenshot distinct <d>/<n>, visually
  confirmed gameplay shots <indices>
- Safety counters: ring timeouts <n>, device lost <n>, watchdog <n>,
  SIGSEGV-class <n>, skipped ops <n>, null images <n>
- Native coverage: [kyty-pm4-elim] last line <…>; per-module
  replaced <prefixscan n, argsgen n, visibility n>, shadow
  compared/mismatched <…>, token matched/mismatched <…>
- Evidence: gameplay/input-<stamp>/, bench-<stamp>-input/ (+verdict.md)
- Next: <investigation owner / repeat-run required for G1 confirm>
```
