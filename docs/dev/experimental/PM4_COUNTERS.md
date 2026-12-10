# PM4-elimination counters (Amendment 6 milestone gate)

Per-run counters measuring how much AGC/PM4 processing the native backend
(`KYTY_NATIVE_BACKEND_*` arms) handles instead of the PM4 translation/replay
path. Implemented in `core/kyty/graphics/host_gpu/renderer/commandScheduler.{h,cpp}`
only (Workstream G); the draw/dispatch/composite emit sites live in files that
change does not own, so those counters are exposed as a `Note*` API plus the
exact wiring sites in §4 for the integrator to land.

## 1. Counters

Process-wide (shared by the graphics and present `CommandScheduler`
instances), always on, relaxed atomics, no allocation, cumulative for the
process lifetime (no reset; one run = one process). Snapshot via
`CommandScheduler::Pm4EliminationSnapshot()` (static) or `Pm4Counters()`
(instance) returning `CommandScheduler::Pm4EliminationCounters`
(commandScheduler.h:144):

| Counter | Meaning |
| --- | --- |
| `pm4_submits` | Command-bearing `vkQueueSubmit`s via a scheduler with no noted native op (signal-only submits excluded). |
| `native_submits` | Command-bearing submits whose recording window contained ≥1 noted native op (proxy: whole-submit attribution, §3). |
| `pm4_draws` | Draws emitted by the frozen/PM4 path (incremented by `NotePm4Draw()`; §4). |
| `native_draws` | Draws emitted by the native opaque/indexed draw arm (`NoteNativeDraw()`). |
| `pm4_dispatches` | Dispatches emitted by the frozen compute path (`NotePm4Dispatch()`). |
| `native_dispatches` | Dispatches emitted by the native buffer-fill arm (`NoteNativeDispatch()`). |

Native composite presents have no dedicated counter in the Amendment 6 set:
`NoteNativeComposite()` only marks the present scheduler's next submit as a
native submit (counted in `native_submits`).

## 2. Periodic log

`[kyty-pm4-elim] native_submit=%llu pm4_submit=%llu native_draw=%llu pm4_draw=%llu native_disp=%llu pm4_disp=%llu native_pct=%.1f%%`

- Emitted from `CommandScheduler::MaybeLogPm4Elimination()`
  (commandScheduler.cpp:234), called after each successful `QueueSubmit`
  (commandScheduler.cpp:1028).
- Gated by the existing `SubmitStats::Enabled()` switch
  (`KYTY_SUBMIT_STATS=1`, submitStats.cpp:199) — the same switch and 10 s
  cadence (`SummaryNs`, submitStats.cpp:17) as the `[kyty-submit]` summary.
  Counters themselves are always on; only the log line is gated. First line
  logs on the first submit after enable (last-log starts at 0), then at most
  once per 10 s (single-winner CAS on the last-log timestamp).
- `native_pct = 100 * native / (native + pm4)` over all six counters
  (submits + draws + dispatches combined; 0.0 when nothing counted yet).

## 3. Choke points in this change

- **Submits (automatic):** `CommandScheduler::QueueSubmit`
  (commandScheduler.cpp:943, classification at :947–955) is the single choke
  point reached by both the immediate `Submit` (:912 → `QueueSubmit` at :938)
  and the deferred `SubmitRecorded` (:1104 → `QueueSubmit` at :1115). It
  claims the per-instance `m_pm4_native_ops_pending` counter
  (commandScheduler.h:291, exchanged for zero): non-zero ⇒ `native_submits++`,
  zero ⇒ `pm4_submits++`. Null-buffer (signal-only) submits are not counted.
  *Proxy, labelled as such:* attribution is per-submit — a mixed submission
  counts once as a native submit; per-op precision lives in the draw/dispatch
  counters (§4).
- **Draws/dispatches (API, not yet wired — see §4):** no clean choke point
  exists inside the owned files. Native draws are recorded via
  `CommandRecorder::RecordRaw` (renderDraw.cpp:3061) into opaque
  `CommandStream::Command` entries whose replay callback in the scheduler only
  receives Submit/TrimPool specials (commandRecorder.h:197–205,
  commandScheduler.cpp:1081ff.), and the `native_done` decision is made in
  `renderDraw.cpp`/`renderCompute.cpp`. The closest correct points are the
  `native_done` arms themselves; hence `NoteNativeDraw` / `NotePm4Draw` /
  `NoteNativeDispatch` / `NotePm4Dispatch` / `NoteNativeComposite`
  (commandScheduler.h:161ff., definitions commandScheduler.cpp:204ff.).
  Native `Note*` calls also bump `m_pm4_native_ops_pending`, which is what
  makes the submit classification above work. Until §4 is wired these four
  counters stay zero and every submit classifies as PM4 (the correct
  degenerate behaviour with all native envs off).
- **Env gates referenced (read-only):** `DrawEnabledFromEnv()` /
  `ComputeEnabledFromEnv()` / `CompositeEnabledFromEnv()`
  (nativeBackend.cpp:75/114/80; `KYTY_NATIVE_BACKEND_{DRAW,COMPUTE,COMPOSITE}`,
  default off, plus `KYTY_RAGE_NATIVE_*` aliases). The counters do not read
  these; classification follows the arms that actually recorded work.

## 4. Wiring sites for the integrator (main)

One line each, next to the existing `native_done` / `DebugCounters` sites.
Line numbers at `a7d37113df` (+ the uncommitted renderCompute gate; recheck by
symbol if they drift). Scheduler access: `m_context.GetCommandScheduler()` in
RenderExecutor files.

| Counter | Site | Call |
| --- | --- | --- |
| `native_draws` | renderDraw.cpp:3878 (`if (native_done)`, opaque/indexed arm) | `m_context.GetCommandScheduler().NoteNativeDraw();` |
| `pm4_draws` | renderDraw.cpp:3919–3922 (frozen `EmitDrawPrimitives` branch, `!native_done`) | `NotePm4Draw()` there; plus renderThin.cpp:1506 next to `DebugCounters::Add(Draws)` (thin draw) |
| `native_dispatches` | renderCompute.cpp:551 (`native_done = true`, buffer-fill arm) | `NoteNativeDispatch()` |
| `pm4_dispatches` | renderCompute.cpp:1111, renderCompute.cpp:1757, renderThin.cpp:386, renderThin.cpp:605 (next to each `DebugCounters::Add(Dispatches)`) | `NotePm4Dispatch()` |
| native composite | swapchain.cpp:1823 (`if (recorded) return;` in `RecordPresentCommands`); `present_scheduler` is in scope at the caller (swapchain.cpp:2249/2259), so pass it in or note at the caller | `present_scheduler.NoteNativeComposite();` |

Note: do **not** call both a `Note*` and a manual submit increment — submits
are counted automatically in `QueueSubmit` (§3).

## 5. Known blind spots

- Draws/dispatches count **zero** until §4 is wired (API-only stage);
  submits already classify correctly once any native `Note*` lands.
- Submit attribution is whole-submit (proxy): mixed submissions count once
  as native; `native_submits` is therefore a lower bound on native-touched
  submissions and not comparable 1:1 with per-op counters.
- Mesh-task/mesh/indirect/tessellation draw arms (renderDraw.cpp:3897–3917,
  :3925ff.) and the mesh-as-compute dispatch (renderDraw.cpp:3851) are not
  covered by the §4 sites unless wired there too; they are PM4-class work.
- Present-scheduler submits are included in the global submit totals (the
  composite arm's whole point); graphics-only comparisons should subtract
  present submits or run with `KYTY_NATIVE_BACKEND_COMPOSITE` off in both runs.
- Deferred-recording attribution assumes a single producer segment ordering
  per scheduler (true today: one GPU thread records, recording thread replays
  in tick order); concurrent producers on one scheduler would blur the
  pending-native window.
- Counters are cumulative monotonic totals (like `DebugCounters`); rates must
  be derived by differencing snapshots/log lines. `DebugCounters` totals are
  gated by the performance-overlay enable and are only a cross-check, not the
  source (`Common::DebugCounters::Add` no-ops when disabled,
  debugCounters.h:67).

## 6. How main validates

Prerequisite: build at integration (this change was not built — inspection
only per workstream constraints), and land §4 before expecting draw/dispatch
deltas (submit deltas for composite need only `NoteNativeComposite`).

1. **Zero-off sanity:** all `KYTY_NATIVE_BACKEND_*` unset/`0`, run a fixed
   workload with `KYTY_SUBMIT_STATS=1`. Expect `[kyty-pm4-elim]` lines with
   `native_submit=0 native_draw=0 native_disp=0 native_pct=0.0%` and
   `pm4_submit > 0`. Without `KYTY_SUBMIT_STATS=1`: no `[kyty-pm4-elim]`
   lines at all (counters still on, visible via snapshot if instrumented).
2. **Draw on/off:** `KYTY_NATIVE_BACKEND_DRAW=1` vs off, same workload.
   Expect `native_draw > 0` and `native_submit > 0` only in the on-run;
   `pm4_draw` remains > 0 in both (ineligible draws stay frozen).
3. **Compute on/off:** `KYTY_NATIVE_BACKEND_COMPUTE=1`. Expect
   `native_disp > 0` only in the on-run.
4. **Composite on/off:** `KYTY_NATIVE_BACKEND_COMPOSITE=1`. Expect
   `native_submit` to rise by ~present count and `pm4_submit` to fall by the
   same amount vs the off-run; draw/dispatch counters unchanged.
5. **Cross-checks:** `pm4_submit + native_submit` ≈ command-bearing
   `QueueSubmits` (skips signal-only); `pm4_draw + native_draw` ≈
   `DebugCounters::Draws` when the overlay counters are enabled (modulo the
   mesh/indirect blind spot in §5 until those arms are wired).
6. **Log cadence:** first line on the first submit, then ≥10 s apart; check
   no line spam under submit-heavy runs with stats enabled.
