# L3-C5 native render graph — offline pass analysis + foundation

Workstream L3-C5 (master plan §14/§15): persistent native Vulkan render-graph
foundation for GTA VI on RX 580 Polaris. Deliverables (new files only):

- `core/kyty/graphics/native_backend/renderGraph.{h,cpp}` — graph core
  (env-gated recorder OFF by default, pass nodes, template matching with
  validated replay only, ResourceBroker-facade ownership, own counters).
- `core/kyty/graphics/native_backend/renderGraphPasses.h` — template
  catalog describing the recurring sequences measured below.
- This document.

No existing file was edited; the graph is not wired into any emit site yet
(exact integration points for main in §5). No GPU/game run was performed.

## 1. Data and method

Source run: `/mnt/hdd/anykyty-test/phase8-20261208/gameplay/input-0x70726f6768/`
(frame profile: 3,630 frames in 258.8 s — loading/presentation throughput,
not gameplay FPS per plan §0).

- **Breadcrumbs:** `breadcrumbs.txt` is the last 512-entry ring snapshot.
  The 58 `bc-*.txt` periodic snapshots (47×512 + 11 smaller) were merged by
  overlap-deduplication (longest suffix/prefix tuple match) into one stream
  of **19,126 ops** (ticks 1…47808 present, 10,024 distinct ticks). Merge
  caveat, stated plainly: snapshots are periodic, so 58 tick gaps remain
  (largest 2,507 ticks, 15717→18224); all counts below are sampled lower
  bounds and frequencies are relative to this sample, not whole-run totals.
- **Builder trace:** `builder-trace.jsonl`, 30,879 records over only 25
  ticks and 58 submit serials. Its submit serial is a different counter
  domain from the breadcrumb `sub=` (max 3669 vs 51967) and must not be
  joined by serial; joining by tick is possible in principle but only one
  tick (39390) has both builder records and breadcrumb ops — the two logs
  capture different layers (guest builder calls vs host-emitted ops), so
  no 1:1 join is claimed.

Op inventory of the merged stream: SUBMIT 10,282; DISPATCH Compute 3,856;
DRAW DrawIndexed 3,818; DRAW Draw 966; DISPATCH ComputeIndirect 102;
MeshDispatch 51; MeshReadback 51. 223 distinct shader hashes (sh0).

Segmentation used below: a *submit segment* is the op sequence terminated
by a SUBMIT breadcrumb (10,282 segments, 163 distinct); a *tick sequence*
is all ops sharing a tick stamp (10,024 ticks, 148 distinct shader
sequences). Segment = template unit for the graph (templates never span a
submit boundary in this data).

## 2. Top recurring pass templates (concrete sequences)

Shader ids are breadcrumb sh0 prefixes; full 64-bit values are in
`renderGraphPasses.h`. `C:`/`CI:`/`D:`/`DI:` = Compute / ComputeIndirect /
Draw / DrawIndexed per-op prefix. Occurrence counts are from the merged
sample above.

| # | Template (one submit segment) | Segments | Notes |
|---|---|---|---|
| T0 | *(empty)* SUBMIT | 8,510 (82.8% of segments) | 7,770 ticks are submit-only. Present/signal cadence — the graph must not template these. |
| T1 | `D:1a10` SUBMIT | 366 | 1a10: 807 ops, dim (3,0,1)×700/(4,0,1)×107, vert=3–4, flags 0x640. |
| T2 | `C:7774 C:af4a C:820a` SUBMIT | 364 (372 as whole tick) | Fixed dims: 7774=(5,5,33) flags 0x680 (614/614 ops); af4a=820a=(32,1,1) flags 0x280 (697/698). Chained variants: `7774 (af4a 820a)`×3 = 32, ×4 = 49 segments. Gram check: (SUBMIT,7774,af4a,820a) ×465. |
| T3 | indexed burst: `DI:fba1`×1..8 [`DI:f2f6`] [`D:1a10`] SUBMIT | family ≈ 850 segments | fba1: 3,344 ops, always idx=30 dim (30,0,1) flags 0x641. Burst run-lengths: 6×245, 1×215, 4×145, 2×144, 7×110 (863 bursts). f2f6: 351 ops idx 66×210/129×141 (dim varies → unpinned). Top exact forms: 6×fba1+f2f6+fba1 (120), 4×fba1+f2f6+2×fba1+1a10 (67), 6×fba1+f2f6+1a10 (62), 7×fba1 (60), 6×fba1+f2f6+fba1+1a10 (59), 1×fba1 (200 tick-level). |
| T4 | `D:749d D:1a10 D:1a10` SUBMIT | 52 | plus `DI:86f7 D:749d D:1a10 D:1a10` (49; 86f7 idx=60). |
| T5 | `MD:49e1 MR:*` (MeshDispatch→MeshReadback) | 51 pairs | Pairing is exact: 51/51 MeshDispatch immediately followed by MeshReadback. Only the 32-bit shader prefix 49e1b519 was captured — full hash intentionally unpinned in the catalog. |
| T6 | `C:a2c2`×N burst | 17 bursts, 622 ops (one 512-run in the sampled tail) | Dims vary arbitrarily (1…64+), flags 0x6280. a2c2ef49… is the known 503,783-word overlay shader (`SHADER_CATALOG_DESIGN.md`); structural placeholder only, no native hook proven. |
| T7 | long-tail compute singles | — | 16fb: 372 ops (9,9,1)×367 flags 0x4480; 8a11: 304×(1,1,1); a3a8: 256 small varied dims. Late-run ticks (>32000) are compute-dominated: 2,708 dispatches vs 2,245 draws. |

Notably **absent** from this run's sample: prefix-scan `817d…` (0),
`dfb6…`/`af6e…`/`27ee…` (0), `fb3c…` (2 ComputeIndirect), `d812…` (2),
`bbaa…` (1). This sampled run never reached the steady geometry phase
where those subsystems dominate; they remain in the catalog as single-op
templates keyed to the existing L3 hooks (`prefixScan.h`,
`argsGen.h`) but their frequency here is zero. First native-substitution
candidates *from this evidence* are therefore T2 (fixed triplet), T3
(indexed burst — needs per-draw hook, variable length via repeat ranges)
and T5 (mesh pair), in that order.

**Builder-trace structure** (guest layer, for guest_pc provenance): kinds
direct 28,982 / indirect_threads 1,563 / indirect 334; 4,975 run-length
runs. Dominant PCs: `0x9330eb6` (14,839; data `0xa93d900`×5,096, `0xa8f5600`,
`0xa937b00`), `0x93581d5` (3,136; always data `0xa892b00`), `0x9355d6c`
(1,886; `0xa830b00`×1,627), `0x9354287` (1,875; `0xa82d700`×1,620),
`0x626ee7` (1,768; `0x1064980200`×1,110). Three ticks carry almost all
records (46234: 21,732; 46245: 6,312; 47648: 2,615) while ticks
2624–2771 show a single `direct @0x23edb32` per ~9 ticks (18×) — an idle/
present builder cadence. PC↔data_addr pairing is many-to-few: each hot PC
writes a small set of guest data addresses, which is exactly the
`(guest_pc, data_addr)` signature the graph stores per node for later
enclosing-routine promotion (plan §15.1.2). No PC semantics beyond these
frequencies are claimed from this data.

## 3. Graph design (`renderGraph.h/.cpp`)

Single-producer builder (mutex-guarded anyway), Vulkan-free, no exceptions/
RTTI dependencies beyond the broker headers.

- **Pass node** (`PassNode`): `PassKind` enum (Compute, ComputeIndirect,
  Draw, DrawIndexed, MeshDispatch, MeshReadback, CompositePresent,
  PrefixScan, Visibility, IndirectArgs, GeometryPrep, GenericNative),
  guest input/output `ResourceRange`s (guest addr+size, access, stage,
  optional name/format for broker bindings, backing-id hint), shader hash,
  flags, dims, vertex/index/instance counts, tick + flip + submit stamps,
  guest_pc, tag, and the native op hook as **fn-ptr + context**
  (`bool (*)(void*, const PassNode&)`; false = not executed). No
  `std::function` in stored records (hot path, `-fno-exceptions` build).
- **Env gate:** `KYTY_NATIVE_BACKEND_RENDER_GRAPH` /
  `KYTY_RAGE_NATIVE_RENDER_GRAPH` (unset/empty/`0` = off, same rule as
  `DrawEnabledFromEnv`). Disabled ⇒ `NoteOp` returns immediately, stores
  nothing, allocates nothing. `SetEnabledOverride(-1/0/1)` for tests and
  shadow wiring.
- **Recorder seam (the API main wires):** one process-wide slot,
  `RegisterRenderGraphRecorderSeam(MakeRenderGraphRecorderSeam(&graph))`
  (second registration rejected), fed via
  `NotifyRenderGraphTickBegin/Op/Submit` — each a no-op when no seam is
  registered, so emit sites can call them unconditionally behind the
  existing env checks. Direct `BeginTick/NoteOp/NoteSubmitBoundary/EndTick`
  and `AddPass` forms are equivalent.
- **Templates:** `PassTemplate` = step list (kind, optional shader hash,
  optional flags pin+mask, dim Any/Exact, optional first-input range pin,
  **repeat ranges** min..max for bursts) + optional broker
  `CommandTemplate` + observed-count provenance. Matching is exact per
  step with backtracking over repeat ranges; adjacent steps must differ in
  (kind, shader) (documented contract, enforced by construction in the
  catalog).
- **Validated replay only.** A structurally matched segment executes
  natively iff: every node has a hook; every declared range resolves
  (resolver callback or backing hint → `ResourceBroker::AttachResource`,
  live `Lookup` re-validation of cached handles); a stamped broker
  template (when present) passes `Broker::ValidateTemplate` against the
  live broker with bindings built from named ranges; and per-node
  declare/acquire succeeds. **Any** mismatch/failure ⇒ the segment is
  reported `translated` and the caller runs the frozen per-op path.
  Acquire is per-node (declare→acquire→hook→release sequentially):
  holding all nodes' tokens up-front was tested and correctly rejected
  with DoubleOwnership when op N+1 reuses op N's output buffer — guest
  sequences do this routinely.
- **Partial execution honesty:** phases 1–2 (resolve + validate) run
  before any hook, so the only mid-segment failures are a late acquire
  rejection or a hook returning false. Those stop the segment;
  `SegmentResult.native_ops` counts exactly the ops that ran (the caller
  translates only the remainder; `FrameResult` splits
  native/translated draws/dispatches accordingly). Hooks must validate
  before recording GPU work (existing `Record*` discipline).
- **Modes:** shadow/record-only (`allow_native_replay=false` or
  `SetNativeReplayEnabled(false)`) counts matches and coverage without
  executing; this is the safe first wiring step.
- **Ownership facade:** the graph owns no resources and keeps only a
  `backing_id → ResourceHandle` resolution cache. Attach/declare/acquire/
  release/clear-usage/signal-timeline all go through the injected
  `ResourceBroker*` (broker of record: the production stack in
  `productionBroker.h`). Known broker API gap: there is no
  backing_id→handle query, so if the integrator `Attach()`es elsewhere it
  must seed the cache via `PrimeHandleCache()` (handles read back via
  `CachedHandle()`); otherwise the graph's attach fails with
  AlreadyAttached and the segment falls back translated (counted).

## 4. Pass-coverage accounting

Own relaxed-atomic counters (`RenderGraphCounters`, snapshot via
`Snapshot()`, one-line rendering via `FormatRenderGraphCounters()`):
windows/segments total+native, passes native vs translated (overall and
per-kind arrays), ops recorded, template matches vs validation failures,
missing/failed hooks, broker attach/acquire failures, unresolved ranges,
submit boundaries; `native_pass_pct()` derived.

PM4 integration: the graph deliberately does not include
`commandScheduler.h`. The integrator folds each `FrameResult` into the
existing counters (PM4_COUNTERS.md §4 sites, same arms):

```cpp
auto& sched = m_context.GetCommandScheduler();
if (frame.native_draws)       sched.NoteNativeDraw(frame.native_draws);
if (frame.native_dispatches)  sched.NoteNativeDispatch(frame.native_dispatches);
if (frame.translated_draws)       sched.NotePm4Draw(frame.translated_draws);
if (frame.translated_dispatches)  sched.NotePm4Dispatch(frame.translated_dispatches);
```

`NoteNative*` also marks the next submit native in `QueueSubmit`, so no
submit-level graph counter is needed. Log line suggestion: emit
`FormatRenderGraphCounters(Snapshot())` on the existing 10 s
`[kyty-pm4-elim]` cadence (main side, gated by `KYTY_SUBMIT_STATS`).

## 5. Integration points for main (not done here)

1. **Lifetime:** add the graph next to the production broker stack
   (same insertion pattern as `productionBroker.h:54-76`: member after the
   broker stack in `RenderContext`, constructed from
   `stack->broker()`, dies before it). Hold by `unique_ptr`.
2. **Resolver:** trampoline guest-range → backing_id over
   `MemoryTrackerBackingStore` range tokens (`stack->backing_store()`),
   then `graph.SetResourceResolver(fn, ctx)`. Until this exists, ranges
   carry `backing_id_hint` or stay unresolved (counted, still recordable).
3. **Seam registration** (once, env-gated):
   `RegisterRenderGraphRecorderSeam(MakeRenderGraphRecorderSeam(graph.get()))`.
4. **Emit sites** (call the `Notify*` helpers; guest ranges + hook ctx are
   filled where the arm already has them):
   - `NotifyRenderGraphTickBegin(tick, flip)` at tick-record start;
     `NotifyRenderGraphSubmit(tick, sub)` at the submit boundary
     (`CommandScheduler::QueueSubmit` choke point, PM4_COUNTERS.md §3);
     `EndTick(flip, {&current_key})` at tick end **before** that tick's
     submits are emitted.
   - `NotifyRenderGraphOp(desc)` at the same arms that call the PM4
     `Note*` hooks (renderDraw `native_done`/frozen arms,
     renderCompute fill/debug sites, swapchain composite) — one site can
     do both. The breadcrumb emit site is a fallback source for
     kind/shader/dims/flags only (no guest ranges there).
   - **Sequencing decision (main):** frozen translation must not already
     have emitted a segment's ops when `EndTick` decides native.
     Supported wirings: (a) shadow mode first (record + count only,
     zero behaviour change); (b) native substitution at a
     complete-but-unemitted choke point (deferred-recording replay /
     CommandStream boundary), where `EndTick` runs hooks into the
     current command buffer and translated segments go through the
     frozen emit for those ops only.
5. **Hooks:** bind existing recorders as hook ctx in the integrator's
   files — `RecordPrefixScanCombined` (prefixScan.h),
   `RecordArgsGen` (argsGen.h), compute-fill and bound-draw replays
   (nativeBackend.h), composite draw — each already validates before
   recording and returns false on rejection.
6. **Catalog:** `RegisterObservedTemplates(graph)` (renderGraphPasses.h)
   registers T2/T3/T4/T5/T6 + L3 singles; add `broker_template`s only
   after priming handles via `CachedHandle` (§3).

## 6. Verification performed here

- Standalone test (outside the repo tree, `/tmp/opencode/l3c5/`): fake
  `IResourceBackingStore` + real `ResourceBroker` + graph with catalog
  templates and counting hooks, built with the production flags
  (`-fno-exceptions -fno-rtti -Wall -Wextra`). 21/21 checks pass:
  env-off no-op; exact triple native (3 dispatches); dim mismatch
  translated; missing hook → TemplateMismatch with zero execution;
  mid-segment hook failure accounting (1 native + 2 translated);
  indexed-burst repeat matching (3×fba1+f2f6+1a10); shadow
  RecordingOnly; broker-template priming via `CachedHandle` + validated
  native + range-pin mismatch fallback; seam registration/duplicate
  rejection/seam-fed native execution.
- `kyty_gpu_bundle` build-verified under noble with flock; log at
  `/mnt/hdd/anykyty-test/phase8-20261208/integration/l3c5-build.log`.
  (Module is picked up by the existing `GLOB_RECURSE CONFIGURE_DEPENDS`
  over `graphics/*.cpp`; no CMake edit needed or made.)
- Not verified (by constraint): any GPU/game execution, PM4-counter
  movement, hook differential equivalence. First live gate for main:
  shadow mode on a seeded run — expect `templates_matched > 0` with
  `pass_native = 0`, then per-template hook sign-off before enabling
  replay for that template.

## 7. Production wiring (RG-INTEGRATE): record + match-log only

Status: **record and match-log only. No suppression, no replay execution**
(`suppressed` is 0 by construction this phase). Compile correctness is by
inspection only — no build was run for this workstream (main builds
serially); no GPU/game run was performed.

### 7.1 Wiring (seam used)

- **Seam:** `SubmitDescriptor` in
  `core/libs/prx/libSceAgcDriver/KytyShim/src/EntryGpu.cpp`, after
  `TapSubmit`/`TraceBuilderDispatches` and before the guest submit is
  accepted. This is the TapSubmit submit-drain point owned by this TU: the
  guest buffer is validated/live, and nothing has been emitted yet. The
  call is `RecordRenderGraphSubmit(descriptor, queue)`.
- **Walk:** a bounded PM4 walk local to a thread on the stack (same shape
  as the L3 builder-trace walk in the same file: depth ≤ 4, 4M-dword
  budget, mapped-only indirect dereference, cycle set, malformed/REWIND
  stops the walk, exceptions swallowed). One `PassNodeDesc` per guest op:
  `DISPATCH_DIRECT` → `Compute` (dims from the packet body),
  `DISPATCH_INDIRECT` → `ComputeIndirect` (dims 0 — args live in guest
  memory and are not dereferenced), `DRAW_INDEX_AUTO` → `Draw`,
  `DRAW_INDEX_2`/`DRAW_INDEX_OFFSET_2`/`DRAW_INDEX_MULTI_INST` →
  `DrawIndexed` (index count from the body, mirroring the breadcrumb
  `dim[0]=index_count`), indirect draws → `Draw`/`DrawIndexed` with the
  indirect flag. `NUM_INSTANCES` within the submit is tracked.
- **Shader identity — the honest limit of this seam.** Breadcrumb/op-ts
  records (`gpuBreadcrumbs.*`, `renderDraw.cpp`/`renderCompute.cpp`) carry
  the *host* module `shader_hash` (breadcrumb sh0), which is minted
  CP-side after pipeline lookup and **does not exist at the guest submit
  seam**. So seam records carry `shader_hash = 0` and instead key on the
  guest binding: `guest_shader_addr` = CS `data_addr` for compute,
  ES/VS `data_addr` for draws, `guest_shader2_addr` = PS `data_addr`
  (new `PassNode`/`PassNodeDesc` fields), reconstructed from `SET_SH_REG`
  PGM_LO/HI writes *within this submit* with the CP handlers' exact masks.
  Bindings written by earlier submits read as 0 (same known limitation as
  `BuilderTraceWalk`). Consequences: (a) fingerprints (below) key on the
  guest binding, so observed-ring repeats are the primary hit signal;
  (b) catalog templates pinning host hashes (`renderGraphPasses.h`)
  structurally match seam segments only where a step leaves the hash
  unpinned (e.g. the mesh pair) — a `pin_guest_shader_addr` step pin was
  added for future guest-keyed catalog entries, which main may populate
  once a guest→host hash join exists. `flags` at this seam are synthetic
  PM4-derived bits (indirect/thread-dims/indexed), *not* the breadcrumb
  host flag word. `guest_pc` reuses the existing exact-match rings:
  `CaptureBuilderOrigin` for compute packets, `CaptureDrawOrigin` for
  draw packets (0 = no match, never guessed).
- **Recorder:** `NativeBackend::RenderGraphRecorder::RecordSubmit`
  (`renderGraph.{h,cpp}`) fingerprints the exact step sequence
  (`TemplateFingerprint`, FNV-1a over count + every `StepKey` field;
  `StepKeyOf` from `PassNode`/`PassNodeDesc`), classifies it, and logs.
  The recorder is fed a process-lifetime `RenderGraph` (in `EntryGpu`,
  heap-allocated, `SetNativeReplayEnabled(false)`,
  `RegisterObservedTemplates` applied). The tick-window seam
  (`RegisterRenderGraphRecorderSeam`/`Notify*`) is deliberately **not**
  registered this phase: seam-fed ops would interleave with the
  per-submit classification window and make ownership of `EndTick`
  ambiguous. A CP-side phase that emits at the breadcrumb arms should
  register the seam *instead of* (not in addition to) this path, or gate
  the two by queue.
- **Catalog:** exact structural match via the existing backtracking
  matcher, exposed as `RenderGraph::MatchNodes` (no tick state, executes
  nothing, increments `templates_matched`).

### 7.2 Template catalog persistence

- **In-memory ring:** bounded FIFO of 2,048 `ObservedTemplate` entries
  keyed by fingerprint (hash map + slots, oldest evicted). Each entry
  stores the first-seen step list (capped at 256 stored steps;
  `steps_truncated` marks longer segments), observed count, and
  first/last (submit serial, tick). A repeat hit requires **exact**
  step-sequence equality (for truncated entries: full-sequence
  fingerprint + stored prefix). A 64-bit fingerprint collision is never
  a hit and never overwrites the existing entry (counted as dropped).
- **File export:** newly observed templates are appended as JSONL to
  `KYTY_RENDER_GRAPH_FILE` (opened once, lazily, at first new template;
  unset/empty = no export; write failures are silent and counted).
  Line shape: `{"type":"render-graph-template","fingerprint":"0x…",
  "observed_id":N,"first_submit":S,"tick":T,"steps":N,"stored_steps":N,
  "truncated":0|1,"catalog_template":ID,"ops":[{"kind":…,
  "shader_hash":"0x…","guest_shader":"0x…","guest_shader2":"0x…",
  "flags":N,"dim":[x,y,z],"vert":N,"idx":N,"inst":N},…]}` (stored steps
  only). Repeats are not re-exported; counts live in the log counters.

### 7.3 Envs and expected log lines

| Env | Meaning |
|---|---|
| `KYTY_NATIVE_BACKEND_RENDER_GRAPH=1` | Enable (default OFF; also `KYTY_RAGE_NATIVE_RENDER_GRAPH=1`, existing `RenderGraphEnabledFromEnv` rule). Cached once in the seam. |
| `KYTY_RENDER_GRAPH_FILE=<path>` | Optional JSONL export of new observed templates (append). |
| `KYTY_NATIVE_BACKEND_RENDER_GRAPH_REPLAY=1` | Arms the replay *gate* only — no hook is registered this phase, so replay still always falls back (see §7.5). |

Expected stderr lines (throttled; the guest path is never blocked on
logging beyond one bounded line):

```
[render-graph] production recorder enabled (record+match-log only; suppressed=0)
[render-graph] template-hit candidate observed=<id> catalog=<id|0> fingerprint=0x… steps=<n> submit=<serial> tick=<tick> reason=<catalog-match|observed-repeat>
[render-graph] submitted=… recorded_seg=… recorded_ops=… matched=… mismatched=… catalog=… new=… dropped=… overflow_ops=… suppressed=0
```

Hit lines log the first 64 hits, then every 256th. The counter summary
prints every 4,096 submitted segments (and is available via
`RenderGraphRecorder::Snapshot()` / `FormatRenderGraphProductionCounters`
for a future summary-path hook). Counter definitions: `submitted` =
`RecordSubmit` calls while enabled (incl. empty submits); `recorded_seg`/
`recorded_ops` = classified non-empty segments/ops; `matched` =
observed-ring exact repeat **or** catalog structural hit; `mismatched` =
neither (incl. first sight); `catalog` ⊆ matched; `new` = first sights
inserted; `dropped` = lock contention + oversized segments + fingerprint
collisions + export write failures; `overflow_ops` = ops past the
per-segment cap dropped by the walk; `suppressed` = **0 always** (this
phase).

### 7.4 Threading / bounded work

Submits may come from many guest threads. The walk is thread-local. The
recorder is mutex-guarded with `try_lock` only: contention drops the
segment (counted) instead of blocking the guest thread. Per-submit work
is bounded by the walk budget (4M dwords, ≤1024 recorded ops/segment —
larger segments are `TooLarge`, counted) and one catalog scan over the
registered templates. Lock order is recorder → graph; `MatchNodes` never
calls back into the recorder. All state is process-lifetime heap
statements in `EntryGpu` (leaked-singleton precedent, cf. `state()`).

### 7.5 Replay execution contract (stub, not armed)

`RenderGraphRecorder::TryReplaySegment(const RenderGraphReplayRequest&)`
is the documented, gated stub: it returns `false` (= caller runs the
frozen per-op guest path) unless **all** hold: `KYTY_NATIVE_BACKEND_
RENDER_GRAPH_REPLAY` enabled, a hook registered via `SetReplayHook`, and
a non-empty request. `RecordSubmit` never calls it this phase. Before a
future phase may suppress/replay a segment, the integrator must satisfy,
per template, in addition to the existing §3 validation (hooks present,
broker resolve/validate, per-node declare/acquire):

1. **Exact match:** the segment's fingerprint and full `StepKey` sequence
   equal the validated template's (no wildcard/dim-clamped hits — the
   `observed-repeat`/`catalog-hit` classifications here are exact already,
   but the hook must re-verify against the *signed-off* template, not
   merely against the observed ring).
2. **Pre-emission seam:** replay runs at a point where the segment's ops
   have not yet been emitted (the TapSubmit point qualifies; CP-side
   seams must be complete-but-unemitted per §5.4). Partial execution
   honesty of §3 applies unchanged: a hook returning `false` mid-segment
   means the remainder — and only the remainder — goes through the frozen
   per-op path, and hooks must validate before recording GPU work.
3. **Hook returns false ⇒ nothing recorded** for that op (the stub
   contract); `suppressed` may only move when a hook returns `true` for
   ops that were therefore not emitted via the guest path.
4. Per-template sign-off (differential equivalence vs the frozen path on
   a seeded run) before arming that template's hook; env
   `..._REPLAY` is the global kill switch back to record-only.

### 7.6 Validation recipe (for main, at build/run time)

1. Build `kyty_gpu` + `libSceAgcDriver` (serial, main-owned). Confirm no
   new warnings in `renderGraph.cpp` / `EntryGpu.cpp` render-graph block.
2. Disabled default: run a seeded guest replay **without** the env;
   expect zero `[render-graph]` lines and byte-identical breadcrumb/op-ts
   output vs baseline.
3. Record-only: rerun with `KYTY_NATIVE_BACKEND_RENDER_GRAPH=1` and
   `KYTY_RENDER_GRAPH_FILE=<tmp>/render-graph-templates.jsonl`.
   Expect: one `production recorder enabled` line, throttled
   `template-hit candidate` lines, periodic counter summary with
   `suppressed=0`, `matched+ mismatched == recorded_seg`, and guest
   output identical to step 2 (PM4 counts unchanged — nothing suppressed).
   Cross-check a T2-shaped segment (`7774 af4a 820a` from §2) if the run
   reaches it: as a *repeat* it should appear as `observed-repeat`
   (host-hash catalog pinning cannot match at this seam, §7.1); a
   first-sight line goes to the JSONL export instead.
4. Export sanity: `jq -e '.type=="render-graph-template"'` over the file;
   `steps >= stored_steps`, `truncated` only on >256-op segments.
5. Contention sanity (optional): multi-queue compute load; expect
   `dropped` may rise but no guest-thread stalls/hangs and counters stay
   self-consistent (`submitted ≈ recorded_seg + empty + dropped`).

### 7.7 Risks / open items

- **Guest-address fingerprints are run-relative.** `guest_shader_addr`
  values are guest VAs of one run's load layout; a catalog exported from
  one run does not transplant to another without a guest→host hash join
  (a main/integrator task — the join point is CP-side, outside this
  workstream's file ownership). Within-run repeats are sound.
- **Cross-submit register state is invisible** (bindings/`NUM_INSTANCES`
  set by earlier submits read as 0/1), so segments whose setup lives in a
  prior submit fingerprint “noisier” than breadcrumb segments (which see
  full CP state). Expect more `new` templates and fewer catalog hits
  than offline §2 suggests; treat first-run numbers as a floor.
- **Limits by construction:** mesh (`MeshDispatch`/`MeshReadback`) and
  composite-present ops are host-side constructs with no single PM4
  packet at this seam, so they are not recorded here; `DISPATCH_DRAW`
  (0x8D) has no CP handler in this tree and is skipped. Indirect draws/
  dispatches record dims 0 (args not dereferenced) — two different
  indirect draws with the same binding collide into one template.
- **Cost when enabled:** one extra bounded PM4 walk per submit (the
  builder-trace walk already pays a similar one when its env is on; the
  two walks are independent this phase — merging them is a future
  optimization for main). Keep the env off for perf-sensitive runs.
- **Recorder object size** (~2048 ring slots): allocate on heap/static
  (the `EntryGpu` wiring does); do not stack-allocate in tests.
- The recorder's hit-line throttle counter is a function-local static
  (process-wide across recorder instances); harmless with the single
  production instance, note for multi-instance tests.
