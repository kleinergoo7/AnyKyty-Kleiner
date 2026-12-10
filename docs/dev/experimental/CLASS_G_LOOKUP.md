# Class G follow-up (G7) — lookup segment instrumentation

Date: 2026-12-10. Workstream G7 (instrumentation only).
Base: `experimental/engine-native-backend` @ `04c4752440`.
Owned files: `core/kyty/graphics/host_gpu/renderer/pipeline/pipelineCache.cpp`
(instrumentation), this report. `pipelineCache.h` is **unchanged** (see §2).
**Status: UNBUILT.** Per workstream rules no build, no GPU/game run, no
commit/push was performed; a 900 s validation run on the deployed PRX was in
flight. §6 is the recipe for main to run after that lands. Verification here
is inspection only (§7).

## 1. Problem

Flood frames still spend 15–25 s in the FrameProfile stage `pipeline_lookup`
while blocking-compile waits account for only 0.5–1.3 s (measured example:
run `input-0x70726f673a`, frame 3835: 26.7 s frame, 82 % `pipeline_lookup`,
16 blocking compiles totalling 501 ms, costliest single lookup 1115 ms).
G2–G6 bounded the *waits* (per-compile/frame budgets, memoisation, ease
throttling). The remaining lookup-path CPU — queue scans, library probes,
mutex contention, per-lookup bookkeeping — is unattributed. G7 adds
env-gated segment timers to attribute it, changing no behaviour.

## 2. Mechanism

All in `pipelineCache.cpp`, anonymous namespace after `CacheSwitch`
(`:221`):

- `LookupSegmentsEnabled()` — `static const bool` from
  `CacheSwitch("KYTY_PROFILE_LOOKUP_SEGMENTS")` (exact value `1` enables).
  Parsed once; when off, every timer is a single predictable branch and no
  clock is read (constructors only call `steady_clock::now()` when enabled).
- Counters are file-statics (`LookupProfileCountersInst()`): per-segment
  `std::atomic<uint64_t>` nanosecond totals (printed as ms — ns accumulation
  avoids per-scope ms truncation, which would lose almost all sub-ms probe
  time), all updates `memory_order_relaxed`, plus `completed`, `drain_calls`,
  `drain_items`, `take_calls`, `take_items`, `take_hits`.
- `LookupProfileGuard` (per lookup): opens in an initial segment;
  `Switch(next)` debits elapsed time to the previous segment; the destructor
  debits the final segment on *every* return path (the lookups have dozens)
  and counts one completed lookup. The guard is declared first in each
  lookup, so inner locks (`m_async_mutex`) are released before it prints.
- `LookupSubTimer`: RAII sub-timers that overlap their partition segment
  (drain body, take-queue body, compute queue-scan sites).
- `NoteLookupCompleted()`: on every 2000th completed lookup (graphics +
  compute combined, shared counter) it `exchange(0)`s every counter and
  emits one `[kyty-lookup-segments]` line via `PipelineCacheLog`. Adds that
  race the exchange land in the next window; the final partial window at
  shutdown is not printed.

No header change was needed: the counters/timers are translation-unit-local,
and `<atomic>`, `<array>`, `<chrono>` are already included by the `.cpp`.

## 3. Segments

### 3.1 `GetGraphicsPipeline` (`:6262`)

Partition (sums to `gfx…total_ms`):

| Segment | Span |
|---|---|
| `drain_ms` | the entry `DrainAbandonedForegroundCompiles()` call only (`:6274`) |
| `keyfast_ms` | stage assembly, key build (render targets/blend/vertex input), `SampledDescriptorBudgetFits`, native-map probe + async-native queueing, last-key and `m_graphics_pipelines` fast probes (`:6276`→`:6558`; native sync compile switches out at `:6526`) |
| `released_lib_ms` | frame-budget memo re-check, `TakeReleasedGraphics` + whole-probe `CreateGraphicsPipelineNow`, `HeldDraw`/`LiveTargets`, async-eligibility sizing (`:6558`→`:6634`) |
| `async_ms` | from just before the `m_async_handoff \|\| ready_only` test (`:6634`): initial `m_async_mutex` acquisition, the whole wait loop incl. `WaitGraphicsPipeline` condvar waits, in-loop `CachedReady*`/`LinkReady*`/probe-now compiles, `TakeQueuedAsyncPipeline` steal scans, mid-loop drains, and the post-loop `m_graphics_pipelines[key]` insertion |
| `fore_ms` | the foreground block: stall scope + `CompileGraphicsPipeline` (`:6893`→`:6920`; native-bindings compile also lands here) |
| `other_ms` | entry cancelled check, post-foreground capture/store/`NoteUse`/`NoteFloatModes` |

### 3.2 `GetComputePipeline` (`:7359`)

Partition (sums to `comp…total_ms`):

| Segment | Span |
|---|---|
| `drain_ms` | entry `DrainAbandonedForegroundCompiles()` (`:7369`) |
| `other_ms` | fast map probe, frame-budget memo, post-loop released/`FindComputePipeline`/`QueueLateCompute` probes, post-foreground bookkeeping (`:7371`, `:7596`, `:7716`) |
| `async_loop_ms` | from just before `m_async_handoff` (`:7420`): initial `m_async_mutex` acquisition and each loop iteration **minus** nap/ease — ready-map extracts, pending checks, manifest promotion checks, stall-scope setup. Residual after subtracting `qscan_sub_ms` is lock-acquire/wake churn |
| `nap_ms` | `wake_by` computation + `m_async_finished.wait_until` incl. predicate evaluations (`:7583`) |
| `ease_ms` | `EaseMemoryWhileWaiting` incl. its unlock/pace/relock (`:7590`; note ease is internally throttled to ≤1/500 ms) |
| `fore_ms` | foreground `RunUntil` compile block (`:7634`) |
| `qscan_sub_ms` (subsegment) | timed sites only: the two compute `TakeQueuedAsyncPipeline` calls (`:7466` drop-queued, `:7507` stolen) and `ComputeDemandState` liveness (`:7532`). `TakeQueuedManifestCompute`/`ManifestComputeQueued` are **not** separately timed; they stay in `async_loop_ms` |

### 3.3 Standalone sub-counters

- `drain_total[calls, ms, items]` — whole `DrainAbandonedForegroundCompiles`
  bodies (`:5198`), including mid-loop drains from the graphics/compute wait
  loops; `items` = abandoned results harvested/destroyed. Compare against
  per-lookup `drain_ms` (entry calls only): equal ⇒ drains happen at entry;
  `drain_total.ms > drain_ms` ⇒ mid-loop/deadline drains matter.
- `takequeue[calls, ms, items_scanned, hits]` — whole
  `TakeQueuedAsyncPipeline` bodies (`:4937`), all callers (graphics +
  compute). `items_scanned` counts predicate evaluations across the
  rehydrate/async/sibling deques until hit or exhaustion.

## 4. Reading the output

One line per 2000 completed lookups (illustrative values):

```
[kyty-lookup-segments] window=2000 gfx[drain_ms=12.3 keyfast_ms=210.0 released_lib_ms=45.0 async_ms=3200.0 fore_ms=180.0 other_ms=95.0 total_ms=3742.3] comp[drain_ms=2.0 async_loop_ms=900.0 nap_ms=2500.0 ease_ms=20.0 fore_ms=150.0 other_ms=300.0 qscan_sub_ms=260.0 total_ms=3872.0] drain_total[calls=1990 ms=14.0 items=3] takequeue[calls=1400 ms=240.0 items_scanned=310000 hits=900]
```

- All times are ms accumulated over the window; divide by the segment
  `total_ms` for shares. `gfx…total_ms` + `comp…total_ms` ≈ total lookup
  wall time in the window (partition segments only).
- Subsegments (`qscan_sub_ms`, `drain_total.ms`, `takequeue.ms`) overlap
  their partition segment — never add them into a total.
- Cross-check `fore_ms` against the existing `[kyty-sync-budget]` waited-ms
  lines: they should roughly agree (foreground segment ⊇ compile wait).
- Useful derived ratios: `takequeue.items_scanned / takequeue.calls`
  (scan depth per call), `takequeue.hits / takequeue.calls` (hit rate),
  `drain_total.ms − (gfx.drain_ms + comp.drain_ms)` (mid-loop drain share),
  `comp.async_loop_ms − comp.qscan_sub_ms` (non-scan loop residual).

## 5. Expected signatures per hypothesis

| Hypothesis | Signature |
|---|---|
| **Mutex contention** (`m_async_mutex` / sync-budget mutex) | `gfx.async_ms` large while `fore_ms` and `released_lib_ms` small, and/or `comp.async_loop_ms − qscan_sub_ms − nap_ms − ease_ms` (the partition residual) dominates the compute total: time is spent acquiring/reacquiring the lock and re-waking, neither sleeping in a nap (`nap_ms` small) nor compiling. Graphics has no nap split, so corroborate with `[kyty-sync-budget]` waits being small while `async_ms` is large. `drain_total.ms` also captures `BeginSyncFrameWait` mutex time when abandoned results exist. |
| **Library / released probes** | `gfx.released_lib_ms` is a large share of `gfx…total_ms` (whole-probe `CreateGraphicsPipelineNow` on released hits, `HeldDraw`/`LiveTargets`); check against the pre-existing `m_async_probes`/`m_async_probe_ns` counters. A large `async_ms` with high probe counts can also be in-loop `CachedReady*`/`LinkReady*` probes (counted in `async_ms`, not `released_lib_ms` — see §3.1). |
| **Queue scans** | `takequeue.ms` large with `items_scanned/call` far above 1 and low `hits/calls`; `comp.qscan_sub_ms` ≈ `comp.async_loop_ms` (scan-dominated loop) and/or a large share of `gfx.async_ms`. The deques are linear-scanned (up to the 512-entry async limit ×3 deques) on every wait-loop iteration — classic flood-of-misses amplification. |
| **Bookkeeping** (key build, map probes, store/use notes) | `gfx.keyfast_ms` dominating (key construction touches every render target/blend/vertex binding and hashes/compares the full `GraphicsPipelineKey`, plus two map probes per lookup) or `comp.other_ms` dominating (fast probe + post-loop `FindComputePipeline` driver-cache lookups). `other_ms` (either kind) dominating with everything else small points at post-foreground store/`NoteUse`/`NoteFloatModes`/`CaptureQueuedPipeline`. |
| **Drain harvesting** | `drain_total.ms` ≈ the drain share and large vs totals; split by `items`: many items ⇒ harvest destroy/create cost; ~0 items with many calls ⇒ per-call overhead (`HasAbandoned` + budget check) on every lookup. |
| **Foreground compile** (control) | `fore_ms` dominates ⇒ the old story (driver compiles). Expected small per the session measurements; if `fore_ms` ≫ sync-budget waits, the residue is stall-scope/setup inside the block. |

## 6. Validation recipe (for main, after the in-flight run)

Build first (deployed PRX must be rebuilt from this tree), then the usual
300 s gameplay bench spec (same `bench-*-input` harness/invocation as the
`input-0x70726f673a` run) with exactly:

```
KYTY_SYNC_FRAME_BUDGET_MS=8000 KYTY_SYNC_COMPILE_BUDGET_MS=4000 \
KYTY_PROFILE_LOOKUP_SEGMENTS=1 \
<300 s gameplay bench spec invocation> > game.log 2>&1

grep '\[kyty-lookup-segments\]' game.log
```

Correlate the windows spanning the flood frames (frame-profile
`pipeline_lookup` spikes) against §5. A/B control: identical run with
`KYTY_PROFILE_LOOKUP_SEGMENTS` unset must produce zero segment lines and
unchanged frame times (timers off = single branch, no clock reads).

## 7. Verification performed (inspection only — unbuilt)

- Re-read the full diff (`pipelineCache.cpp`, +213/−13): switch points,
  early-return debiting, and the two restructured compute `TakeQueued`
  sites (bool `taken` extracted from the `if` condition; semantics
  unchanged — the sub-timer scope ends before the `if (taken)` body).
- Format string: 22 placeholders = 22 arguments, types in order
  (15 segment doubles inc. 2 totals, then drain counts/ms, take counts/ms).
- Types/namespaces: `LookupSeg`/counters/timers live in the existing
  anonymous namespace in `Libs::Graphics` (same pattern as
  `PipelineCacheLog`/`CacheSwitch`, used unqualified throughout the file);
  `ComputeDemandLiveness` is visible via `manifestStartup.h` (included by
  `pipelineCache.h:15`); `<array>/<atomic>/<chrono>` already included by
  the `.cpp`; `std::atomic` array is in a function-local static (zero-init).
- Brace balance delta vs HEAD is unchanged (+61/+61; the residual +2 offset
  pre-exists in HEAD, from braces inside strings/comments).
- Guard destruction order: declared first in each lookup, so
  `m_async_mutex` (inner scopes) is released before the every-2000 print.
- No build, no tests, no GPU/game run, no commit/push (per instructions).
  First main build may surface trivial issues (e.g. `-Werror` on the RAII
  timer variables); none were found by inspection.
