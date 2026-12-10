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

## 7. Addendum (2026-12-10, PM4-AUDIT-2): verified counting sites & discrepancies

Re-derived 2026-12-10 by grep for
`NoteNativeDispatch`/`NotePm4Dispatch`/`NoteNativeDraw`/`NotePm4Draw`/
`NoteNativeComposite` over `core/` on branch `experimental/engine-native-backend`
at commit `34a0044774` (working-tree line numbers; tree carried unrelated
uncommitted changes — recheck by symbol). This addendum supersedes the
"not yet wired" status in §§3–5 for the sites below: all ten executable
`Note*` call sites are now landed. Runtime counts were not re-run (docs
only); "verified" here means the call site, its guard, and its exactly-once
behaviour were read in the current tree.

> **Post-PM4-D2-FIX correction (2026-12-10, PM4-D2B).** This paragraph is an
> append-style correction: the pre-fix text below is superseded only where
> this note (and the §7.1/§7.4/§7.5 edits it flags) says so. (1) **D2 is
> fixed:** the Direct and Indirect guest `NotePm4Dispatch` sites are now
> gated on `rt_pass == 0` (S6/S9), sampled/check dispatches count 0, and the
> Direct native replaced arm carries the same belt-and-suspenders guard
> (`// PM4-D2B` in `renderCompute.cpp`); §7.5 D2 below is rewritten to the
> post-fix semantics. (2) **§7.4 composite is now wired:** the pre-fix
> "zero call sites / unwired" claim is corrected in §7.4 (swapchain present
> path, `NOTE-COMPOSITE` semantics). (3) **§7.1 line numbers re-grepped
> 2026-12-10** (`Note*` over `core/`): S6/S9 refreshed, drifted S2–S5/S7/S8
> lines updated, and the replay-tail sites (S13–S15) plus the composite site
> (S12) added; the thin sites S10/S11 were already present and are unchanged.
> Line references in §§7.2–7.3/§7.6 were not all re-derived in this pass —
> recheck by symbol there (the tree also carried concurrent DEFER3 edits
> shifting lines during this pass; §7.1 numbers are as of the final grep
> below — recheck by symbol). (4) **D3 stands unchanged** (§7.5: evidence gates
> still require `SHADOW=1` together with `REPLACE=1`).

### 7.1 Counting-site table (S1–S15)

Definitions: `commandScheduler.h:161–165`, `commandScheduler.cpp:206–232`
(zero-count calls no-op; native calls also bump the per-scheduler
`m_pm4_native_ops_pending` consumed by S1).

| Site | Counter | Location | Guard / exactly-once |
| --- | --- | --- | --- |
| S1 | submits | `commandScheduler.cpp:954–955` (`QueueSubmit`, automatic) | Exchanges pending-native count: non-zero ⇒ `native_submits++`, else `pm4_submits++`; signal-only submits excluded (§3). |
| S2 | `native_draws` | `renderDraw.cpp:4413` (`ExecutePreparedDraw`) | Only inside `if (native_done)` after `NativeDrawRecord` succeeds (:4411–4413). |
| S3 | `pm4_draws` | `renderDraw.cpp:4429` | `if (!native_done && !pipeline_null)` (:4428). Sits before the mesh/mesh-task arms (:4433ff.), so draws reaching this point — mesh arms included — count here as PM4; they have no dedicated site. Null-pipeline draws are uncounted. |
| S4 | `native_dispatches` | `renderCompute.cpp:982` (`TryConsumeComputeFill`) | Only after `NativeComputeRecordFill` succeeds and sets `native_done` (:978–982). Fallback `FillBuffer` (:993–994) has no PM4 note — see D1. |
| S5 | `native_dispatches` | `renderCompute.cpp:4699` | `else if ((prefixscan_replaced \|\| argsgen_replaced) && rt_pass == 0)` (:4692, `// PM4-D2B` belt-and-suspenders): guest suppressed, native recorded (prefix-scan / argsgen replace arms, already `rt_pass==0`-only at their set sites, :3971/:4068). |
| S6 | `pm4_dispatches` | `renderCompute.cpp:4717` | Generic direct guest dispatch: `if (!op_ts_suspect && !prefixscan_replaced && !argsgen_replaced && rt_pass == 0)` (:4716, `// PM4-D2B`). Check/sampled passes count 0 — see D2. |
| S7 | `native_dispatches` | `renderCompute.cpp:6370` (`DispatchIndirectThreads`) | `if (vis_replaced)` (:6367): visibility native op recorded, guest suppressed. |
| S8 | `pm4_dispatches` | `renderCompute.cpp:6373` | Visibility else-arm (:6367–6373): guest `dispatchIndirect` recorded (:6372). Shadow and every fallback land here. |
| S9 | `pm4_dispatches` | `renderCompute.cpp:7030` (`DispatchIndirect`) | Guest `dispatchIndirect` (:7029) in the not-dependency-blocked else-arm, counted only when `rt_pass == 0` (:7030, `// PM4-D2B`). Check/sampled passes count 0 — see D2. |
| S10 | `native_dispatches` | `renderThin.cpp:430` | Thin prefix-scan site A: only on `Outcome::Replaced`, then early-returns (:426–442). Non-replaced thin dispatches have no PM4 note — see D1. (Unchanged by this correction.) |
| S11 | `native_dispatches` | `renderThin.cpp:962` | Thin prefix-scan site B: same shape (:958–974). (Unchanged by this correction.) |
| S12 | composite (no dedicated counter) | `swapchain.cpp:2247` (`RecordPresentCommands` native-composite present path) | `scheduler.NoteNativeComposite()` once per successful native composite present, only after `RecordCompositeDraw` succeeds (:2238–2248); bumps the present scheduler's pending-native mark so its next `QueueSubmit` classifies native via S1. See §7.4. |
| S13 | `pm4_dispatches` | `renderCompute.cpp:7424` (`DeferredReplayRecordDirect`, replay tail) | Ungated guest `dispatch`/`dispatchBase` in the ProducerDirect replay tail (recorded just above the note); replay tails have no check passes, so no `rt_pass` gate is needed. |
| S14 | `pm4_dispatches` | `renderCompute.cpp:7561` (`DeferredReplayRecordIndirectThreads`, replay tail) | Ungated guest `dispatchIndirect` in the ProducerIndirectThreads replay tail (dep-block gate + visibility replace skipped by design). |
| S15 | `pm4_dispatches` | `renderCompute.cpp:7705` (`DeferredReplayRecordIndirect`, replay tail) | Ungated guest `dispatchIndirect` in the ProducerIndirect replay tail (dep-block gate skipped by design). |

No other executable `Note*` call sites exist in `core/` (grep, 2026-12-10,
post-PM4-D2B; S12–S15 added by that grep). S1 line re-verified unchanged
(`commandScheduler.cpp:954–955`).

### 7.2 GATE-FIX fallbacks: counter-clean, exactly once (per record pass)

Every GATE-FIX fallback in the prefix-scan site
(`TryPrefixScanAtDispatchSite`, `renderCompute.cpp:1278ff.`), argsgen
(:2779ff.) and visibility (`vis_note_fallback`, :3952ff.) runs **before** any
native recording and only bumps its own fallback bucket/log counters — it
never calls a `Note*`. It returns with the `*_replaced` flag still false
(prefix-scan returns `Outcome::Guest`, :1987; argsgen `return`s at :3335;
visibility's `vis_once` lambda returns, e.g. :4142/:4184), so the caller
records the guest op and counts it exactly once as PM4 (S6 :4717 or
S8 :6373), never both native and PM4 in the same pass. The in-code
shadow-evidence gates are such fallbacks: prefix-scan `compared < 64 \|\|
mismatched != 0` (:1974–1987), argsgen (:3321–3335), visibility (:4164–4184).
"Exactly once" is per `record()` invocation — diagnostic check passes that
re-invoke the same lambda are D2 below.

### 7.3 Shadow contamination: verified absent

Sampled shadow arms record the native op only into a disjoint scratch arena
and the guest dispatch still runs: prefix-scan (:2502–2506; returns
`ShadowRecorded`, :1962), argsgen (scratch arena, counters/flag read-only,
:2762–2765), visibility (dedicated arena after the guest `dispatchIndirect`,
"guest outputs untouched", :4672–4675). No `Note*` call exists in any shadow
arm (exhaustive grep, §7.1), so shadow work inflates neither `native_*` nor —
beyond the one guest count at S6/S8 — `pm4_*`. Deferred compares only
download/read back.

### 7.4 Deliberately uncounted

- **Native composite presents — now WIRED (PM4-D2B correction,
  2026-12-10).** The pre-fix claim here ("`NoteNativeComposite()` … has **no
  call site anywhere in `core/`** — unwired") is superseded: there is exactly
  one call site, `swapchain.cpp:2247` in the `RecordPresentCommands` native
  composite present path (`NOTE-COMPOSITE`, S12). Semantics: it runs once per
  successful native composite present, only after `RecordCompositeDraw`
  succeeds (failure falls through to the frozen present path unnoted), and
  it marks the present scheduler's (`present_scheduler`) pending-native
  count so the immediately following present `QueueSubmit` classifies as a
  native submit via S1 (`commandScheduler.cpp:228–232`:
  `m_pm4_native_ops_pending.fetch_add(1)`). There is still no dedicated
  composite counter (§1) — composite work shows up only in
  `native_submits`/`pm4_submits`.
- **Shadow native work itself** (§7.3) — by design; only the guest op counts.
- **Skipped work:** `op_ts_suspect` dispatches (`renderCompute.cpp:3384–3393`,
  excluded at :3414), dependency-blocked indirect dispatches (:5153–5158),
  and null-pipeline draws (`renderDraw.cpp:4181`).
- **Fallback-bucket increments** (`note_fallback`/`vis_note_fallback` and the
  evidence-gate logs) are not PM4 counters and never touch `native_*`/`pm4_*`.

### 7.5 Discrepancies

- **D1 — thin/fill denominator holes.** (a) Thin guest dispatches: `renderThin.cpp`
  notes native only on prefix-scan replacement (S10/S11); the fall-through
  `CommitThinDispatch` path carries no `NotePm4Dispatch`, and thin draws have
  no `NotePm4Draw` anywhere in `renderThin.cpp` (grep: none). `pm4_dispatches`/
  `pm4_draws` thus undercount the frozen-path denominator and `native_pct`
  (§2) is inflated in thin-heavy runs. (b) Buffer-fill fallback: when the
  native fill arm is ineligible or `NativeComputeRecordFill` fails, the guest
  `FillBuffer` at `renderCompute.cpp:993–994` runs with no `NotePm4Dispatch`
  (S4 is success-only). `native_pct` is therefore not comparable across runs
  with different thin/fill mixes; do not read it as exact without this caveat.
- **D2 — FIXED (PM4-D2B, 2026-12-10): check passes never count.** Post-fix
  semantics supersede the pre-fix double-count described in earlier drafts
  of this bullet (S6/S9 ungated, one count per sampled pass). Both guest
  sites are now gated on `rt_pass == 0`: S6 `renderCompute.cpp:4717`
  (`if (!op_ts_suspect && !prefixscan_replaced && !argsgen_replaced &&
  rt_pass == 0)`) and S9 `:7030` (`if (rt_pass == 0) NotePm4Dispatch()`),
  each tagged `// PM4-D2B (PM4-D2): check passes never count; sampled
  dispatches count 0 (PM4_COUNTERS §7.5 D2)`. The Direct native replaced arm
  (S5, `:4692`) carries the matching belt-and-suspenders `&& rt_pass == 0`
  (behavior-identical today — both replaced flags are already rt0-gated at
  their set sites, principle: future replace arms must not reintroduce
  counting). The direct `record` lambda is still re-invoked per sampled
  guest dispatch — generic passes 5+6 (`renderCompute.cpp:4766` + the
  following `record(input_info, 6)` line), RtCheck passes 1+2 (:4781/:4783),
  SplitCheck passes 3+4 (:4797/:4799); the indirect path mirrors the
  generic/Rt calls (:7057/:7069) — but those passes now count
  **0** in `pm4_dispatches`/`native_dispatches`, and a dispatch replaced on
  pass 0 no longer counts PM4 on check passes. Residual asymmetry (not
  fixed here): `DebugCounters::Add(Dispatches)` (direct `:4740`, indirect
  `:7040`) is still ungated and still counts once per pass, so the §6
  `DebugCounters` cross-check inherits a per-pass inflation that the PM4
  counters no longer have — the two are **not** symmetric any more; expect
  `DebugCounters::Dispatches` ≥ `pm4_dispatches + native_dispatches` on
  sampled paths when diagnostics are on.
- **D3 — prefix/argsgen evidence gates require `SHADOW=1` together with
  `REPLACE=1`.** Sampled compares accumulate only under shadow (prefix-scan
  `sampled_shadow` at `renderCompute.cpp:1300`, `scan_shadow_compared`/
  `_mismatched` incremented only in the deferred shadow compare, :1877–1883;
  argsgen `sampled_shadow` at :2800, increments at :3217–3223). The in-code
  replace gate then requires those in-process counters at **≥64 ok compares,
  0 mismatches** (acquire loads, mismatched read/incremented first; prefix-scan
  :1970–1974, argsgen :3317–3321). With `REPLACE=1` alone the compared counter
  stays 0, so the gate falls back on every dispatch — **replace-only never
  opens**; with `SHADOW=1` alone replacement is never attempted. Visibility is
  analogous, with its wider gate (§7.6). Consequence: `GATE_900S.md` §1.7
  previously stated "no in-code shadow-evidence minimum" for prefix-scan and
  argsgen — stale; corrected 2026-12-10 (see its dated correction note).

### 7.6 Visibility evidence gate (for reference)

Verified in `renderCompute.cpp` (`DispatchIndirectThreads`): the replace arm
(:4144–4185) requires, before recording, `shadow_compared ≥64 ∧
shadow_mismatched==0` **and** countword evidence `cw_compared ≥64 ∧
cw_mismatched==0` **and** `ticket_delta_seen==0` **and** `diversity_mask==0xF`
(`kVisDiversityAll=0xf`, :3948; buckets at :3925–3933), on top of the builder-RA
and proof gates. `GATE_900S.md` §1.7's visibility row was missing the
countword/ticket/diversity conditions; corrected 2026-12-10.
