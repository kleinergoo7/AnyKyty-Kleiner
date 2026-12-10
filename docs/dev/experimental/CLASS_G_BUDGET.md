# Class G follow-up — cumulative per-frame sync-compile budget

Date: 2026-12-10. Workstream G3 (implementation).
Branch: `experimental/engine-native-backend` @ `7bda74dabf` (working tree, not committed).
Owned files changed: `core/kyty/graphics/host_gpu/renderer/pipeline/{pipelineCache.h,pipelineCache.cpp,foregroundCompile.h}`.
`shaders.cpp` needed no change: the compile deadline is already threaded into
`CreatePipelineInternal` there, so the capped effective deadline flows through unchanged.

## 1. Problem

G2 capped each individual synchronous compile/wait at
`KYTY_SYNC_COMPILE_BUDGET_MS` (default 2000 ms). A frame that needs dozens of
first-use compiles could still spend dozens × up-to-2 s sequentially on the
execute thread before presenting, starving the guest heartbeat past its ~30 s
watchdog (Class G; reproduced 2026-12-10 as a 33.6 s frame ending in the guest
abort stub — see `CLASS_RG_DIAGNOSIS.md` §2.4/§4.2). The per-compile cap bounds
one wait, not the frame.

## 2. Mechanism

A cumulative budget caps the total synchronous pipeline wait per frame:

- `PipelineCache::SyncFrameWait` (RAII, `pipelineCache.h:893`) opens a segment
  at the start of a sync wait and debits its elapsed time to the current
  frame's accumulator on destruction/`FinishSegment()`, including on the
  early-return paths inside the wait loops. Successful waits debit too —
  elapsed wait is what starves the heartbeat, not only timed-out waits.
- `BeginSyncFrameWait` (`pipelineCache.cpp:4902`) returns the frame deadline
  `now + max(0, frame_budget − already_waited_this_frame)`.
- Every sync wait's effective deadline is
  `EffectiveSyncDeadline(per_compile_deadline, frame_deadline)` (`:4893`):
  the earlier of the two, either possibly absent (unbounded on that axis).
- Expiry behaviour is identical to G2: counted skip
  (`Common::SkipLog::Cause::NoPipeline`), once-log (below), and the abandoned
  foreground compile keeps running in the background for harvest by
  `DrainAbandonedForegroundCompiles` on a later lookup. A deadline already in
  the past at entry still queues the job in `ForegroundCompile::RunUntil`,
  times out immediately, and leaves the result for harvest
  (`foregroundCompile.h` comment).

Covered sync-wait sites (all on the execute thread):

| Site | Kind logged |
|---|---|
| Graphics async handoff/ready-only wait, `pipelineCache.cpp:6400` | `graphics-sync` |
| `CompileGraphicsPipeline` foreground `RunUntil`, `:6705` (also the native-bindings caller) | `graphics-sync` |
| Compute async handoff wait, `:7166` | `compute-sync` |
| Compute foreground `RunUntil`, `:7351` | `compute-sync` |

The async segment is explicitly finished (`FinishSegment()`) before the
foreground segment opens, so no interval is double counted. The 20 ms
`PipelineWait` grace wait in the graphics loop is now also capped by the
effective deadline. The `probe_now` driver-cache probe inside the graphics
loop runs inside the async segment, so its (lookup-only) time is debited as
part of that segment.

## 3. Frame identity

Reset happens when the frame key changes; keys are tagged by source so a
source switch also resets:

1. **`RenderContext::FlipNumber()`** (preferred, `ANYPS5_KYTY`): guest flip
   counter via `m_render` (already used by `pipelineCache.cpp` for
   `PreRehydrateWarmPipelines`/`LiveTargets`). Constant within a frame,
   increments at the flip (`graphicsRun.cpp` `NoteFlip()`), atomic — no lock
   or profiling dependency. `CommandScheduler::CurrentTick()` was rejected:
   it advances per submit (many submits per frame), which would reset the
   budget mid-frame.
2. **`Common::FrameProfile::OpenFrame()`**: only non-zero while frame
   profiling is on; with profiling off it is permanently 0 and must not be
   used as identity.
3. **Fallback window** (neither available, e.g. non-`ANYPS5_KYTY` build or no
   render context yet): a serialised window anchored at the first sync wait,
   expiring one frame budget later. State is per-`PipelineCache`, guarded by
   the existing `m_sync_budget_mutex` (the sync waits are sequential on the
   execute thread, so this is equivalent to the thread-local window).

A segment whose frame flips mid-wait is discarded rather than charged to the
new frame (`DebitSyncFrameWait` key check).

## 4. Configuration

- `KYTY_SYNC_FRAME_BUDGET_MS` (new): default **2000**, `0` = disabled (no
  cumulative cap; guards are inert and deadlines are exactly the G2 ones).
  Invalid (non-numeric, negative, >3600000) → logged once at first sync wait
  and the default is used, mirroring `KYTY_SYNC_COMPILE_BUDGET_MS` parsing.
- `KYTY_SYNC_COMPILE_BUDGET_MS` semantics unchanged: per-compile cap,
  default 2000, `0` = unlimited per compile. With per-compile unlimited and
  the frame budget enabled, the frame deadline alone bounds the wait (and is
  threaded into `CreatePipelineInternal` as before).

Log line (once per kind × shader hash × expiry class; same
`[kyty-sync-budget]` prefix as G2):

```
[kyty-sync-budget] graphics-sync 0x… waited 37 ms exceeds budget 2000 ms (frame_waited 2003 ms, frame_budget 2000 ms, frame budget exhausted); draw/dispatch skipped this frame, compile continues in background
```

`waited` is this wait's own elapsed; `frame_waited` is the cumulative
sync wait in the frame including this wait. Harvest lines are unchanged.

## 5. Validation recipe

Build (noble, serialized on the phase8 build lock):

```
NOBLE_BINDS="/home/reng/arch-work/AnyKyty-Kleiner:/work/src \
  /home/reng/arch-work/noble-linux-pristine:/work/linux-pristine \
  /home/reng/arch-work/noble-ccache:/ccache" \
flock /mnt/hdd/anykyty-test/phase8-20261208/build.lock \
  /home/reng/arch-work/noble-run.sh sh -lc \
  'ninja -C /work/linux-pristine/core/kyty kyty_gpu_bundle && ninja -C /work/linux-pristine libs'
```

Runtime (gameplay bench harness as in `CLASS_RG_DIAGNOSIS.md` §3, 300 s):

- Expect **zero** frames with `pipeline_lookup` dominance beyond ~10 s in the
  frame profile, and **zero** guest watchdog traps (abort stub) in 300 s.
- `grep -c '\[kyty-sync-budget\]' game.log` and check the
  `frame budget exhausted` lines show `frame_waited` ≈ the configured frame
  budget, followed by `[kyty-sync-budget] harvested abandoned …` lines on
  later frames (background progress retained).
- A/B control: `KYTY_SYNC_FRAME_BUDGET_MS=0` restores exact G2 behaviour;
  `KYTY_SYNC_COMPILE_BUDGET_MS=0` (per-compile unlimited) +
  `KYTY_SYNC_FRAME_BUDGET_MS=500` should cap any single frame's sync wait
  near 500 ms while still harvesting in the background.

## 6. Verification performed for this change

- Build: `kyty_gpu_bundle` + `libs` exit 0 (60/60 + 847/847); no warnings in
  owned files (39 pre-existing warnings elsewhere).
  Log: `/mnt/hdd/anykyty-test/phase8-20261208/integration/classg-framebudget-build.log`.
- `kyty_shim_stall_snapshot_tests`: **PASS** (`kyty_shim_stall_snapshot: ok`),
  also with `KYTY_SYNC_FRAME_BUDGET_MS=abc` (invalid → default path) and `=0`
  (disabled). Log: `…/integration/classg-framebudget-stall.log`,
  `…/classg-framebudget-stall-env.log`. (Env parsing is lazy, on first sync
  wait, same as G2 — the stall test itself does not reach a sync wait, so the
  invalid-value log line was not exercised there.)
- `kyty_shim_async_pipeline_waits`: **not configured in the noble build
  tree** — that target is gated on `NOT ANYPS5_KYTY_DLL`
  (`KytyShim/tests/CMakeLists.txt:533`), which this Release build
  disables; the binary present in the tree is stale (2026-12-09) and was not
  run, as it would test pre-change code. It should be run in the gcc host
  tree where it is configured. (Its recorded baseline in
  `async-waits-fe0dfcc-baseline.log` timed out before this change — unrelated
  to this diff, but worth re-checking there.)
- No game/GPU bench run was performed by this workstream; §5 is the recipe
  for the validation run.

## 7. Residual notes

- The budget bounds sync pipeline waits only. Other execute-thread stalls
  (readback/label waits) were part of the comp6/comp11 signatures
  (`CLASS_RG_DIAGNOSIS.md` §1.2); if a future Class G frame shows
  `frame_waited` well under budget with pipeline_lookup dominance gone, the
  residual stall is elsewhere and this budget is exonerated.
- Skipped draws/dispatches in a heavy first-use frame render missing geometry
  for that frame only; the compile completes in the background and the next
  frame serves the harvested pipeline (same trade-off as G2, now bounded
  per frame instead of per compile).
- Stream-replay bind pinning (Class H §9) is untouched: abandoned compiles
  harvest through the existing `DrainAbandonedForegroundCompiles`, whose
  destroy path already consults the pin registry.

## Addendum: per-frame negative memoization (2026-12-10)

Validation of the cumulative budget alone (bench-0x67333331, 300 s) still hit
the guest watchdog: the fatal frame accrued 23 s in pipeline_lookup because
860 skipped operations each re-derived the same budget-exhausted miss
(~27 ms per lookup in harvest scan + deadline handling). Fix: once a pipeline
exhausts the frame budget, `NoteSyncBudgetExceeded` records its key in
`m_sync_frame_exhausted`; `GetGraphicsPipeline`/`GetComputePipeline` check
`SyncFrameExhaustedFor` right after opening the frame segment and fail fast
(with a cheap ready-map re-check so pipelines landed meanwhile still serve).
The memo clears when the frame key changes in `BeginSyncFrameWait`.
Re-validation (bench-0x67333332, same 300 s seeded spec): zero watchdog
traps, zero crashes, skipped operations 860 -> 84, budget-exhausted lines
13. Remaining >1 s frames near the scene gate are guest wait_label /
readback-wait bound, not compile waits (compile_wait 4.0 s of 295 s).
