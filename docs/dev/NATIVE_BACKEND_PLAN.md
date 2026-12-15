# AnyKyty — Experimental RAGE-native graphics backend (authoritative master plan)

**Status:** approved and active
**Date:** 2026-12-09 (updated 2026-12-12, §24)
**Branch:** `experimental/engine-native-backend`
**Frozen reference:** `modernization/m3-m4` at `559b861423`, tag
`checkpoint/original-renderer-frozen-2026-12-09` (copy:
`docs/dev/frozen/MODERNIZATION_PLAN_v3.1.md`)

This document supersedes `MODERNIZATION_PLAN.md` as the development
roadmap. The old M1–M6 roadmap is frozen as reference/fallback only.

## 0. Performance semantics (binding)

The 15–30 FPS figures in prior documents are **loading-screen,
presentation and early-frame throughput**. They are **not gameplay FPS**.

- Reachable 3D scene baseline: **approximately 0.2 actual rendered FPS**.
- Player-controlled gameplay: **not yet demonstrated**.
- Gameplay FPS = frames of player-controlled 3D scene per second, measured
  from the frame profile with input evidence, window-targeted screenshots,
  no skipped/fabricated operations, and reported cold/warm/steady-state
  separately.
- Never present loading/presentation FPS as gameplay or as evidence of a
  rendering improvement.

### Objective ladder

- **G1:** stable, correctly rendered, player-controlled gameplay at
  **3–5 actual rendered FPS**.
- **G2:** 10 actual rendered FPS, correct output.
- **G3:** 30+ actual rendered FPS at a chosen internal resolution with
  reversible reductions, where hardware permits.
- Continue autonomously through G1→G3; no routine approvals at intermediate
  milestones. Stop only at a genuine unavoidable barrier after exhausting
  reasonable alternatives, with evidence.

## 1. Why a new backend

The general-purpose PM4 path is blocked by defects that bypassing PM4
alone will **not** fix, because they are shared:

- GPU ring timeout at ~240 s (input38: `amdgpu ring gfx timeout, soft
  recovered` + Vulkan device lost), after the earlier PS `0x3506`
  count-loop ring was mitigated by unconditional producer-range validation.
- Descriptor stage/push-stage mismatch (`descriptors.cpp:5581`, diagnostic
  in place, root cause unresolved).
- Late graphics compiles and giant compute foreground stalls.
- Guest-mirror/window-table churn and image-heap rebind storms.
- Unserved large compute variants, stale count-image provenance
  (`0xffff0000`) not yet source-fixed.

Hypothesis to test, not assume: a native/AGC-level native backend that
intercepts identified rendering passes, owns resources explicitly, and
translates directly to Vulkan can avoid generic PM4 interpretation churn
**and** expose the shared shader/sync/resource defects at a higher level
where they can be fixed once. The original renderer stays as correctness
reference and optional fallback at pass boundaries.

## 2. Hard constraints (unchanged)

- Reuse relinker, direct FPKG streaming, guest libraries, shader compiler,
  Vulkan infrastructure, launcher and presentation. Do not rewrite working
  C++ infrastructure.
- Original renderer frozen: touch only for shared infrastructure or
  reference validation, with explicit synchronization/shared ownership.
- Direct FPKG streaming preserved; no new whole-archive extraction path.
- Four-toolchain portability (Linux GCC/Clang, win-gcc, win-llvm); LLVM
  ThinLTO/PGO preserved.
- Windows: offline compilation/static validation only. Never execute
  Windows binaries (no Wine/Proton/VM).
- Cross-vendor Vulkan: RADV, NVIDIA, Intel feature detection with
  fallbacks; no RADV-only assumptions in native paths.
- Desktop stability: no compositor hangs, no leaked GPU contexts, clean
  shutdown.
- Persistent GitHub checkpoints after each verified phase; private
  captures/logs/caches stay outside Git.
- No permanent loop caps, unconditional stretching, fabricated counters,
  or skipped operations presented as fixes. Temporary safeguards must be
  labelled as such with removal criteria.
- Rust only where measurable architectural/safety/performance benefit is
  demonstrated; no unnecessary rewrite of working C++.

## 3. Architecture

### 3.1 Interception layers (priority order)

1. **RAGE-level interception (target).** Genuine engine rendering functions
   and pass setup identified from the guest binary: signatures, call
   sites, argument semantics, verified against capture/replay. Hook only
   where semantics are reliably known. This is the architecture goal.
2. **AGC submit tap (discovery/compatibility only).** The AGC DCB/CCB
   submit boundary plus register shadow (`sceAgcDriver*` in
   `core/libs/prx/libSceAgcDriver`, `KytyShim/src/EntryGpu.cpp`,
   `EntryPackets.cpp`) records submitted streams before PM4 generation and
   reconstructs AGC operations. It is an initial discovery mechanism and
   fallback boundary — **not** the final architecture, and must not become
   a second general-purpose PM4 renderer under a different name.
3. **PM4/general path (frozen fallback).** Existing
   `guest_gpu/command_processor` + host renderer, unchanged except shared
   infrastructure/reference validation.

Decision rule: a pass is “native” only when intercepted at layer 1, or
layer 2 with proven AGC semantics and a validated translation. Everything
else falls back explicitly at a pass/queue boundary.

### 3.2 Native backend interface

New code root: `core/kyty/graphics/native_backend/` (`backend`, `pass`,
`resourceBroker`, `commandCache`, `shaderCatalog`, `fallback`), tools in
`tools/native-backend/`. C++ hot path; Rust only for isolated components
(§6).

Pass-scoped operations:

- `BeginPass(PassDesc)` / `EndPass`
- `BindPipeline`, `BindResources`, `PushConstants`
- `Draw`, `DrawIndirect`, `Dispatch`, `DispatchIndirect`
- `Barrier`, `Resolve`, `Copy`, `Present`
- `Acquire/Release` via `ResourceBroker` with ownership tokens
- `Handoff` tokens at pass/queue boundaries for fallback transfers

Neither backend may touch a resource concurrently. Ownership transfer is
explicit, timeline-synchronized, and recorded.

### 3.3 Shared resource ownership & synchronization (Phase 0.5 gate)

**Minimal shared ownership must exist before any native pass executes.**

- `ResourceBroker`: registry of guest/host resources with generation IDs,
  ownership tokens (Native/Fallback/Shared-read), per-pass usage
  declarations, lifetime/refcount, residency tier (device-local/host
  spill/mirror).
- Synchronization: explicit timeline semaphores/fences at every handoff;
  barrier sets derived from declared usage, not guesses.
- The 40 GiB guest mirror remains for guest-visible/fallback memory.
  Covered native resources are engine-owned and must not depend on mirror
  slot adjacency.
- Descriptor/resource staleness defects (the likely shared class behind
  both the ring and the stage mismatch) are investigated here first:
  hung-operation identification, indirect bounds/count semantics, barrier
  completeness, aliasing, recycled-image reads, producer execution.

### 3.4 Command templates (validated, never blind replay)

Cache reusable **command templates**, never raw recorded Vulkan command
buffers replayed blindly.

Template key: pass signature (native/AGC state hash), pipeline state,
descriptor layout + dynamic-binding schema, resource generations,
barrier pattern, queue family, device/driver feature set.

At bind time validate **every** dynamic binding: handles, offsets,
formats, views, pipeline compatibility, synchronization state. Any
mismatch rebuilds the template. Templates are versioned, persisted
across sessions, and invalidated on driver/device/feature changes.

### 3.5 Shader & pipeline AOT

- Reuse the existing shader recompiler/SPIR-V emitter and pipeline/binary
  caches (`KYTY_PIPELINE_*` seed contracts: normal cache authoritative,
  seed read-only).
- AOT discovery from captures, manifests, and known pass shaders **before**
  the pass runs. Persistent shader catalog keyed by guest hash + variant
  + pipeline state.
- Gate: zero late compiles for covered passes in seeded runs.
- Missing large compute: queued off the render thread (existing FIFO
  policy), never a multi-second foreground `vkCreateComputePipelines`;
  dispatch skipped only with an exact logged reason, never fabricated.

### 3.6 Mesh/task fallback

- Reuse mesh-as-compute + readback vertex shader
  (`PrepareMeshFallback`, bounded record buffers, `maxDrawIndirectCount`
  chunking, explicit compute→vertex/indirect barriers).
- Native mesh shaders when supported; feature-detected fallback
  otherwise. Bounded indirect dispatch; no unbounded count loops on
  covered passes.
- The descriptor stage mismatch (`descriptors.cpp:5581`) is a blocking
  shared defect for mesh fallback: root-cause it (stage vs.
  `push_stages` vs. `mesh_record_push`) before relying on this path.

### 3.7 Reversible graphics reductions

Internal-resolution scale, dynamic resolution, FSR/upscaler, quality
tiers — all runtime-reversible, per-pass flags where possible, and a
strict reference mode with reductions off. Every reduction is validated
against the reference output and measured for actual rendered FPS.
Loading art is guest-intended quarter content: no stretching to fake a
fix; the missing stage is a frontend/platform scaler or display pass.

## 4. Phases and acceptance gates

| Phase | Deliverable | Gate |
|---|---|---|
| 0 | Checkpoint/freeze/branch/docs correction; research inventory | `559b861423` pushed+tagged; branch pushed; tree clean except preserved dirty submodules |
| 0.5 | Shared `ResourceBroker` + sync model (no native execution yet) | Ownership/handoff invariants tested; fallback unchanged |
| 1 | AGC tap + pass inventory; RAGE signature/call-site discovery; **hang root cause** | Pass list matches reference draw/dispatch/barrier counts; ring cause identified or precisely scoped; interception map with confidence levels |
| 2 | Composite PoC (architectural correctness test) | Pixel match vs reference (SSIM ≥0.99, max channel diff ≤2); stable 120 s; **performance measured, no mandatory 2× threshold**; no late compiles |
| 3 | Gameplay PoC immediately after composite: one opaque geometry/material pass + one compute pass | Reference-validated output; input-driven progression; path to 3–5 actual FPS demonstrated |
| 4 | Command-template cache + persistent state | Validated bindings only; zero stale replays; cache hit/startup measured |
| 5 | AOT shader catalog & pipeline binaries | Zero late compiles for covered passes (seeded 180 s) |
| 6 | Mesh/task fallback, engine-aware residency, reductions | No ring/device loss in 300 s covered run; bounded dispatch; reversible reductions |
| 7 | Coverage expansion & optimization | G2 (10 FPS), then G3 (30+ FPS) with correct output |
| 8 | Full acceptance | 900 s player-controlled; no ring; four toolchains; cross-vendor; two independent reviews |

## 5. Parallel workstreams (bird’s-eye ownership)

| Stream | Owns | Deliverable |
|---|---|---|
| A Checkpoint/docs | `docs/dev/*`, tags | Frozen checkpoint, corrected claims, this plan |
| B AGC interception | `libSceAgcDriver/KytyShim` tap, shadow | Pass inventory, operation reconstruction |
| C RAGE identification | guest-binary signatures/call sites | interception map (private research archive) with confidence |
| D Hang root cause | shared shader/sync/resource defects | Root cause or precise scope + reproducer |
| E Shader/pipeline AOT | catalog, binaries, manifest | Zero-late-compile gate |
| F Resource broker/templates | `native_backend/resourceBroker`, `commandCache` | Ownership, validated templates |
| G Mesh/reductions | mesh fallback, resolution scaling | Bounded fallback, reversible tiers |
| H Rust evaluation | isolated new components | Measured adopt/reject per component |
| I Capture/replay/validation | `tools/native-backend`, capture harness | Pixel/perf comparison vs reference |
| J Upstream research | existing private research archive | Architecture reuse, licensing |

Reuse existing research (`00`–`11`, M1/M2) and capture/replay
infrastructure; do not repeat completed work. Shared interfaces require
review before integration; no overlapping edits.

## 6. Rust evaluation

Candidates (isolated, C ABI, cargo+CMake, four toolchains, offline
Windows static checks): pass graph/scheduler, command-template cache,
shader/pipeline catalog & discovery index, capture annotator/offline
analysis, resource-lifetime policy model.

Keep Vulkan submission and the hot path in C++ initially. Adopt Rust per
component only with measured benefit (safety invariants, correctness
suites, or performance). Record each decision in
`docs/dev/experimental/RUST_EVALUATION.md`.

## 7. Evidence & reporting discipline

- Report cold/warm/steady-state separately; actual rendered FPS, frame
  times (p50/p90/p99/max), compile counts, memory, correctness.
- Focused short runs before any 900 s gate; equivalent conditions per A/B.
- Screenshots must be window-targeted and inspected; a static frame is
  not gameplay, and a black/compile-overlay screen is a blocker, not FPS.
- Update this plan + dated evidence after every verified result; push
  checkpoints.

## 8. Known blockers carried into the new backend

1. Ring at ~240 s — shared defect class, owner stream D.
2. Descriptor stage mismatch at commit — owner streams D/F; diagnostic
   prints stage/hash/push-stages/mesh flag/layout.
3. Count-image stale source (`0xffff0000`) — validation is a safeguard,
   not the fix; runtime trace still pending.
4. Loading quarter-art — guest content; missing frontend scaler/display
   pass, owner stream B/I.
5. Six late pixel-only compiles + unserved compute variants — owner
   stream E.
6. Player-controlled progression not yet established — owner streams
   B/C/I; input-driven benchmarks with focused XTEST input.

## 9. First implementation actions

1. Phase 0 checkpoint (done at branch creation; push branch + frozen copy).
2. Launch streams B–J in parallel with exclusive directories.
3. Phase 0.5 broker/sync model + tests before any native pass execution.
4. Phase 1 AGC tap/inventory + RAGE discovery + hang root cause.
5. Phase 2 composite PoC as architectural correctness test.
6. Phase 3 gameplay geometry/material/compute PoC immediately after.

## 10. Revision history

| Rev | Date | Change |
|---|---|---|
| 1.2 | 2026-12-09 | Dump streams K1–K5 integrated: AGC PLT/call-site map (84 stubs, 2,403 sites), RAGE-string negatives, heap pointer-table candidates, targeted-capture design; T0 tap validated (443 submits/60 s). |
| 1.1 | 2026-12-09 | Streams B–J integrated: facade broker (116 checks), AGC tap design at SubmitDescriptor, RAGE promotion procedure, hang classified R≠D5581 (E1b required), measured Rust verdicts, validation protocol. Phase 0 complete; 0.5/1 in progress. |
| 1.0 | 2026-12-09 | Initial RAGE-native master plan. Original renderer frozen at `559b861423`; FPS claims corrected (loading throughput ≠ ~0.2 actual 3D FPS); targets G1 3–5, G2 10, G3 30+ actual FPS; resource ownership before native execution; composite = architecture test without mandatory 2× performance threshold. |

## 11. Integration of workstreams B–J (2026-12-09)

Phase 0 is complete. Phase 0.5 (broker core) and Phase 1 (design/discovery)
are implemented as designs/prototypes; no native pass has executed yet.
All changes are new files; the frozen renderer is untouched.

| Stream | Deliverable | Status |
|---|---|---|
| B AGC tap | `AGC_TAP_DESIGN.md`, `tools/native-backend/agc_pass_inventory.py` (tests pass) | Single tap at `Entry::SubmitDescriptor` (`EntryGpu.cpp:620`); no register shadow exists — reuse `submitScan` pattern |
| C RAGE ID | interception map (private research archive) | No genuine RAGE VA exists in evidence; Layer-1 is a promotion procedure (stable T0 signature ∧ stable caller PC ∧ strict replay). Phase-3 targets: direct compute, non-indirect indexed opaque draw, register/resolve tap |
| D Hang cause | hang analysis (private research archive) | Input38 hung op NOT identified (breadcrumbs were off); r8 rerun negative (no ring, CPU stall) ⇒ trigger is progression/timing-dependent. E1b (exact harness + breadcrumbs) required. Class R ≠ Class D5581 |
| E Shader AOT | `SHADER_CATALOG_DESIGN.md`, `shader_catalog.py` (18 tests) | Key mirrors manifest identities; device/compiler stamp = invalidation only |
| F Broker | `core/kyty/graphics/native_backend/resourceBroker/*` (116 checks, ASan/UBSan clean) | **Facade** over backing store (C1 resolved); real MemoryTracker/VMA adapter + timeline mapping are the next integration step |
| G Mesh/reductions | `MESH_AND_REDUCTIONS.md` | 5581 precondition: creation-time validation + single-producer stamping; tiers T0–T5 reversible, reference mode strict |
| H Rust | `RUST_EVALUATION.md`, `tools/native-backend/rust-probe/` (7/7 tests) | Adopt offline: catalog parser, annotator. Conditional: lifetime policy behind broker (4 gates). Reject: template-cache runtime (25–31 ns vs 9–11 ns C++), scheduler defer |
| I Validation | `VALIDATION_PROTOCOL.md`, `rage_compare.py` (tests pass) | SSIM ≥0.99/max-diff ≤2 gate + strict-replay gate reported separately; loading FPS rejected as gameplay evidence |
| J Upstream | `UPSTREAM_SYNTHESIS.md` | GPL-2.0-only reuse; GPL-3 facts-only; KI-21 Apache SPIRV-Tools must not widen |

### Conflict resolutions (J C1–C10)

- **C1:** Broker is a facade over `MemoryTracker`/mirror/VMA via an
  injected backing-store interface; it stores no resource state. (Done, stream F.)
- **C2:** Rust scope reduced to H’s measured verdicts; no scheduler/lifetime
  in Rust until gates pass. Preserve-C++ decision stands for hot paths.
- **C3:** Catalog keying reuses manifest identities with device/compiler
  stamps as invalidation fields only (stream E); no frozen descriptor
  specialization invented.
- **C4:** Template keys carry device-UUID/driver/feature stamps (stream F
  implemented); persistence keyed additionally by recompiler stamp.
- **C5:** RAGE hooks require signature + build-pin + no-game-tables
  provenance and the §4 promotion procedure (stream C); none exist yet.
- **C6:** PM4 bypass does not fix shared defects (stream D criteria §7);
  pixel gate reported alongside strict-replay gate (stream I).
- **C7–C10:** Follow-up items tracked in stream docs (adapter seam,
  digest parity before Rust catalog adoption, KI-21 non-widening,
  tap-bypass counters on stub paths).

### Immediate next steps (ordered)

1. **E1b:** rerun input38 harness with `KYTY_GPU_BREADCRUMBS` + hang
   snapshots to name the hung operation (D §8). No Class-R assignment without it.
2. **5581:** creation-time validation + single-producer stamping; close the
   `LinkReady` asymmetry hypothesis test (D-H1 falsifiers).
3. **T0 tap:** implement `KYTY_AGC_TAP` (default off) in `SubmitDescriptor`,
   record-then-accept, with `tap_bypass_stub_hits` counter; Phase-1 gate =
   inventory matches `submitScan` counts with every residual bucket-explained.
4. **Broker adapter:** real `MemoryTracker`/VMA backing-store adapter +
   `SyncPoint`→timeline-semaphore mapping; wire standalone test into the
   parent build behind the existing test structure.
5. **Phase 2 composite PoC** (validation protocol §6), then **Phase 3**
   gameplay passes (protocol §7) in C’s target order.

## 12. Guest-memory dump integration (2026-12-09, streams K1–K5)

Private dump `<private-dump-dir>/` (13 GiB, read in place, never in Git)
is now a first-class research source alongside captures. Merged database:
dump function database (private research archive).

Load-bearing results:

- **AGC boundary is concrete:** 84 PLT stubs @`0x9368D50`, GOT
  @`0xA7EB460`, 2,403 direct call sites; top targets keep VA ids (exact NID
  names unrecoverable from this dump). Caller VAs of top stubs are the
  promotion candidates for engine submit builders.
- **No `grc*`/Tempest/SwapChain strings exist** in the executable; only two
  genuine `Rage.*` tokens. Interception premises on those strings are
  retired. PSR/Scaleform/Agc::Toolkit vocabulary is present instead.
- **Heap:** vtable-shaped pointer-table candidates identified (medium
  confidence); sampled heap contains no AGC code pointers and no seed
  shader bytecode (bounded negative).
- **Targeted capture is the path forward**, not bigger dumps: T0 tap is
  live and validated (443 submits/60 s, honest `caller_pc` provenance via
  the submit-origin ring); correlator joins tap ↔ dump index ↔ PM4
  inventory ↔ breadcrumbs/M2 with labelled provenance. Guest-builder
  origin recording (libSceAgc builders + draw-origin trace) is the next
  instrumentation step, then promoted RAGE points per stream C.

E1b (input38 harness + breadcrumbs, full 300 s) is the active experiment
to name the Class-R hung operation; r8 diverged, so no assignment without it.
E1b outcome (2026-12-09): exact input38 harness + breadcrumbs diverged
again — no ring; guest reached its own abort stub (`mov [0],imm` @ dump VA
`0x8fd3a40`) at 238 s after late mesh compiles. Dump correlation is byte-verified at sampled
VAs only — dump and ROM are not necessarily the same version (see
`dump function database (private research archive)` caveat; per-VA byte verification required). Class R still unnamed; new Class G
(guest fatal) recorded in hang analysis (private research archive). 13 new binaries merged
into seed-base-8 (2,820).
Composite PoC result (2026-12-09, PRX `48daddbd…`): native present arm
enabled via `KYTY_NATIVE_BACKEND_COMPOSITE=1` in `Swapchain::RecordPresentCommands`
(plain-blit arm only, frozen fallback on any failure). 120 s seeded input run:
1,856 frames, no errors/ring; screenshot shows the compile-progress screen
rendered through the native composite (fullscreen-triangle FS sampling the
guest frame). Pixel gate on the static title band vs frozen-path capture:
**SSIM 1.0000, max-diff 0 PASS** (`gameplay/input-0x636f6d7031/compare-title.md`).
Full-frame diff differs only by compile-progress timing content. This is an
architectural correctness proof for the present path, NOT gameplay and NOT a
performance claim (loading/presentation throughput only). Next: Phase 3
native compute + opaque draw passes.
Native compute + D5581 closure (2026-12-09, PRX `a89caef0…`): the 5581
instance was captured (Pixel `0xb504de5b`, empty Pipeline) and root-caused to
default-inserted empty cache entries surviving deferred compiles — fixed in
both compute and graphics paths (erase on defer/failure + self-heal), crash
point passed in 240 s runs. Native buffer-fill compute arm now fires on the
title’s real fills (0xC000–4 MiB, incl. non-zero value) via stream-safe
replay recording; skipped operations back to 0. Still loading-scene
throughput only — not gameplay FPS.


## Publication (2026-12-09)

Repository published as `kleinergoo7/AnyKyty-Kleiner` (public). KI-21 resolved
by excising SPIRV-Tools from shipped binaries (test builds only, gated by
`KYTY_TESTS_IN_PRX`); KI-22 documented in the completed dependency table
(`THIRD_PARTY_NOTICES.md`). History scrubbed of commercial-title evidence and
personal paths; detailed RE research retained in private storage (not in
this repository). Backend development resumes at Phase 3b (native opaque draw).

Native opaque draw validated (2026-12-09): direct non-indexed triangle-list
draws execute through the backend (`DrawBoundReplay`, broker-staged render
targets, frozen preparation retained) with pixel-identical output vs the
frozen path on the compile-progress scene (title-band SSIM 1.0000), zero
skipped operations and zero compile defects in a 120 s seeded run. This is
loading-scene content — not gameplay and not a performance claim. Next:
indexed/indirect draws, mesh-as-compute native path, Class R/G diagnosis.

## 13. Amended architectural direction (2026-12-10)

GTA VI is the sole compatibility target; RX 580 Polaris (GFX8) / Mesa RADV
Linux is the primary platform (Ryzen 7 5800X, 24 GB RAM). L1 (frozen
renderer fallback) < L2 (GPU-operation HLE, supporting) < L3 (engine-level
HLE, primary); L4 design-compatible only; L5 out of scope. The text below
is the controlling amendment set for §§1-12 where they conflict.


Date: 2026-12-10. Branch: experimental/engine-native-backend. Supersedes prior
workstream ordering in the approved plan; incorporates user amendments verbatim
in intent. Apply to the master plan at checkpoint closure (Milestone M1).

## Amendments (controlling)

1. **L3 engine-function interception is the primary implementation workstream**,
   not a research task. It progresses from function discovery to independently
   validated native replacements for: prefix sums, visibility/occlusion,
   indirect-command generation, meshlet processing. Each replacement must pass
   differential validation against the frozen renderer path it replaces
   (pixel/buffer-output equivalence on captured inputs) before becoming the
   default path, and must be measurable in the AGC/PM4 elimination counters
   (Milestone M2.5 below).
2. **Workstream B ultimate guarantee:** producer/consumer correctness is
   achieved through dependency-aware scheduling, prioritized compilation, and
   deferred execution. Skipping a dependent operation is temporary diagnostic
   containment only; no new skip gates. Existing suspect gates are removed as
   each dependency path lands, with the removal itself validated by op-ts.
3. **No arbitrary dispatch limits as correctness mechanism.** Replace policy
   caps with verified, engine-specific workload bounds derived from the
   identified engine functions (expected group-count ranges, buffer sizes,
   sentinel invariants). Legitimate work is never truncated: out-of-bounds
   means proven-invalid inputs (producer dependency violated or cache
   corruption), which are handled by B/F fixes, not silent clamping. Existing
   DispatchGuard bounds remain only as device-safety backstops until per-
   function bounds replace them.
4. **Polaris/RADV optimization starts immediately, in parallel** with stability
   work (subgroup/Wave64 efficiency, occupancy/LDS/atomics on the identified
   kernels, ACO/NIR behavior, VRAM/GTT tiering under 8 GB). Capability-gated;
   RX 580 (2048SP, GFX8, Mesa RADV Linux) is the primary platform, Ryzen 7
   5800X / 24 GB RAM the reference CPU.
5. **Seed auto-merge is configuration-gated:** only merge pipeline caches whose
   config fingerprint matches (seed format version, driver/device identity,
   .code store version). Merges are validated (manifest parse + entry checks)
   and persisted atomically (write temp + rename; never overwrite a good seed
   with a partial merge). Incompatible caches are quarantined, not merged.
6. **New explicit milestone gates:** (a) native engine-function interception
   demonstrated for at least one subsystem end-to-end (prefix-sum or
   visibility first); (b) measurable elimination of AGC/PM4 processing —
   counters for submits/draws/dispatches handled natively vs. via PM4
   translation, reported per validation run, trending to majority-native for
   the intercepted subsystems.
7. **Safety:** a single ring timeout stops the individual test run for
   investigation; no repeated stress loops against a wedged GPU. Screenshot/
   profile evidence is captured at the stop.
8. **Subagents:** deployed continuously across the 11 subsystem areas without
   model/provider restriction; file ownership coordinated per workstream;
   existing implementations audited before new code (no duplicated infra).

## Workstream architecture (revised ordering)

- **L3 (primary):** engine-function identification → native replacements
  (render-graph scheduling, geometry submission, meshlet compute, visibility,
  material binding, texture residency, AOT shader catalog, RT alternatives on
  Polaris, native sync, resolution control, post passes). First targets, in
  evidence order: prefix-sum, visibility compaction, indirect-command
  generation, meshlet processing — the exact functions behind the captured
  Class R wedges (fb3ca6c727da6121, 817d9d2f8e73938d class).
- **L2 (supporting):** mesh/task emulation, indirect preparation, detiling,
  recurring compute (prefix sums/visibility are L3/L2-shared), descriptor/
  state reconstruction elimination, polling/sync reduction, template caching.
  L2 exists to serve L3, not as a generic emulator.
- **B (dependency scheduling):** write-range registry per dispatch; budget
  skip becomes impossible for registered producers (priority compile +
  deferred consumer execution instead). Suspect gates removed per-path as B
  coverage lands.
- **C (AOT):** config-gated atomic seed merge (Amendment 5); coverage-driven
  precook toward zero late compiles in covered passes.
- **E (Polaris):** immediate, parallel (Amendment 4).
- **F (corruption source):** eviction/coherence audit with op-ts timeline;
  fixes land in bufferCache/residency, not in consumers.
- **G (measurement):** actual-3D-FPS only (animated-frame cadence), PM4-
  elimination counters (Amendment 6), zero-ring/watchdog gates.

## Milestone gates (evidence required)

- M1: checkpoint closure (validate-or-revert direct-dispatch gate from the
  interrupted 6746 run; orphan-process check; this §13 merged into master
  plan; STATUS updated) — pushed.
- M2: dependency scheduling (B) live for indirect/dispatch consumers; suspect
  gates removed for covered paths; zero ring timeouts in 900 s seed run.
- M2.5: first L3 native replacement validated differentially + PM4-elimination
  counters reported (Amendment 6).
- M3: animated, non-identical consecutive scene frames at steady cadence.
- M4 (G1): player-controlled gameplay at 3–5 actual FPS.
- M5: four-toolchain rebuilds, two independent reviews; then G2/G3.

## Preservation (unchanged)

Frozen original renderer as fallback; direct FPKG streaming; <=1 ring timeout
per test then stop-and-investigate (Amendment 7); no history rewrites;
private evidence outside public repo; shipped builds KYTY_TESTS_IN_PRX=OFF;
every skip counted/logged; no fabricated metrics.

## Execution start sequence (on switch to implementation agent)

1. M1 checkpoint closure (above).
2. Launch subagents: A (L3 discovery, primary), E (Polaris profiling),
   C (seed merge automation), F (eviction audit), G (counters/harness).
3. Implement B incrementally behind op-ts validation; L3 replacements per A
   ranking; D (args sanitization) only where per-function bounds (Amendment 3)
   justify it.

## 14. Effort allocation and L3 coverage milestones (2026-12-10)

Effort split: **~70% L3 engine-level interception**, ~20% supporting L2,
~10% shared stability. L3 is implementation, not research: discovery feeds
directly into independently validated native replacements. The 900 s
stability gate of the L1 renderer is NOT a prerequisite for L3 work; native
replacements are validated differentially (focused experiments against the
frozen path) while stability fixes proceed concurrently. Stop investing in
elaborate low-level containment when the subsystem can be replaced at
engine level (suspect gates are diagnostic containment, scheduled for
removal as Workstream B dependency scheduling covers each path).

### L2 vs L3 distinction (mandatory labelling)

- **L2 shader-pattern replacement (host executor):** recognizing a guest
  shader/command pattern at DispatchDirect/DispatchIndirect/draw resolution
  and substituting a native Vulkan implementation. Bridge technology,
  explicitly not the destination.
- **L3 engine-function interception:** intercepting the enclosing RAGE
  routine before AGC/PM4 generation (hot paths inline PM4 in guest code —
  confirmed by Workstream A: no PLT stubs for the multi-draw builders), then
  executing the operation natively with engine-resource contracts preserved.

### L3 coverage milestones (measured via PM4-elimination counters, G-workstream)

- **L3-C1:** first native replacement live behind differential validation
  (prefix-sum scan for the 817d pattern), with pc_elim counters showing its
  dispatches eliminated from the PM4 path.
- **L3-C2:** visibility compaction native path (fb3c tier-a: native float
  atomics in recompiler or full replacement per equivalence proof).
- **L3-C3:** indirect-command generation replaced at the enclosing routine
  or args-production level (producer registration + native args assembly).
- **L3-C4:** meshlet processing via compute geometry generation (Polaris has
  no HW mesh shaders; mesh-as-compute fallback only).
- **L3-C5:** render-graph pass interception (first full pass native).

Coverage metric: per-run [kyty-pm4-elim] line (native vs PM4 submits/draws/
dispatches) plus pass-level accounting added with each interception. Honest
FPS only: actual rendered 3D frames/sec with animated content.

### Infrastructure invariants

- seed-base-10 is the current persistent seed (config-gated atomic merges via
  scripts/seed_merge.py; harness auto-merges after every run).
- Op-timestamp attribution and buffer watchpoints remain the diagnostic
  standard for Class R; tools live outside /tmp (server restarts wipe it).
- Workstream B (dependency-aware scheduling) is the architectural
  correctness mechanism for producer/consumer ordering; F1/F5/F6 coherence
  fixes stay. Suspect gates are removed per-path as B coverage proves out.

## 15. Acceleration directive (2026-12-10, user-approved)

Effort remains ~70% L3 / 20% L2 / 10% shared stability. L3 concrete native
implementations take priority over further diagnostic infrastructure. The
900 s stability gate is NOT a prerequisite for L3 work; validate replacements
independently (differential tests, focused experiments) in parallel.

### 15.1 Immediate implementation sequence

1. **Prefix-sum preamble port (completes L3-C1).** Port the full 817d guest
   operation in the native module: header checks (A+236 magic pair, trap on
   mismatch → fallback), branch on signed(A+24.word0<<20), init path
   (8x DWORDX4 sentinel stores to B+0..112), merge path (MIN3/MAX3 row merge
   + B+0 mask store), scan (existing module), common tail (7 stores to A:
   +144/+24/+128/+160/+240/+192/+224). Host-side preamble where values are
   scalar/constant; tiny preamble dispatch only for merge MIN3/MAX3.
   Count: host-verified via download-first peek (measured <=8 normally);
   invalid/unproven => guest fallback, never clamp (Amendment 3).
   Differential gate: shadow mismatches must go to zero across init AND
   merge branches (sample until both branches exercised, branch logged),
   then flip env-gated replacement on with PM4-counter verification.
2. **Enclosing-routine interception (first genuine L3 path).** Builder-trace
   run (per-dispatch guest-PC capture joined to breadcrumbs by tick) to
   attribute 817d/fb3c dispatches to enclosing routines; implement shim-
   builder hook at stub30 (wrapper tail-jmp gives caller RA) so the native
   operation replaces the engine call BEFORE PM4 packet generation.
   Fallback placement: CP hash-match (L2-labelled) until shim hook lands.
3. **Coherent subsystem replacement (visibility + geometry prep + indirect
   generation as one native pipeline).** These share buffers and run in
   sequence per tick; replace together to eliminate intermediate
   guest-memory dependencies (the corruption surface) and translation
   overhead in one design:
   - Stage 1: native indirect-args generation (replaces producer chain
     dfb6/af6e -> d812 halver -> 27ee/bbaa semantics; verified bounds from
     A-report capsule analysis; output = family args buffer contract).
   - Stage 2: native visibility compaction (fb3c semantics: ticketed LDS
     AABB reduction + sentinel walk replaced by ballot compaction;
     equivalence proof vs guest on captured inputs first).
   - Stage 3: meshlet/geometry prep compute (Polaris: no HW mesh shaders;
     meshlet decode in compute, fed by Stage 1/2 outputs directly in
     device memory — no guest-memory round-trips).
   Shared device-resident buffers owned by the native pipeline; guest
   mirrors maintained only at subsystem boundaries the guest CPU reads.
4. **Deferred execution done right (replaces skip semantics).** Producer
   budget-skip triggers prioritized compile; consumer dep-block becomes:
   stall-compile producer within watchdog-safe bound, then REPLAY producer
   from stored record context (input_info + bindings snapshot) immediately
   before consumer in the same stream. If replay is impossible for a path,
   consumer stalls the tick (submission not fake-completed) rather than
   skipping silently. Guest-visible completion only after real execution.
5. **P3/P4/P6 coherence fixes in parallel:** spoiled-bind elimination
   (fail submit into re-recordable error vs executing unbound), BDA
   fault-drain ordering (drain before first bind of the tick's footprint,
   not just refault-ring-gated), window move/drop residency repair.

### 15.2 Measurement (Amendment 6, extended)

- PM4-elimination counters (live): native vs PM4 submits/draws/dispatches.
- Per-interception: eliminated PM4 packets/dwords per call (ENCLOSING
  estimates), native pass GPU time (op-ts pair durations + frameGpuTimer),
  differential mismatch counters.
- Coverage gates: L3-C1 = prefix-sum native path live with zero shadow
  mismatches (both branches) and PM4 counters moving; L3-C2 = visibility
  native; L3-C3 = indirect generation native; L3-C4 = meshlet native;
  L3-C5 = first full pass in native render graph. Each gate also requires
  its subsystem's Class R wedge class to stop recurring in validation.

### 15.3 Execution notes

- Subagents: implementation responsibilities with disjoint file ownership
  (L3-scan preamble+hook, L3-subsystem pipeline stages, B-deferred-execution,
  F-coherence P3/P4/P6, Polaris tuning per landing). No model restrictions.
- Master plan §15 merged at next checkpoint; STATUS.md updated per run.
- Safety unchanged: one ring timeout stops the test; evidence preserved.

## 16. Wave-2 documentation sync (2026-12-10, HEAD `34a0044774`)

Append-only sync against `git log` on `experimental/engine-native-backend`
(HEAD `34a00447743d14973b1150be4c982e6b668028f5`) and the run ledger in
`phase8-20261208/STATUS.md` (tail through run 6782; runs 6783–6791 verified
from their evidence dirs). Corrections to earlier sync notes are recorded
in §16.5. Effort split unchanged (§14/§15): ~70% L3 / 20% L2 / 10% stability.

### 16.1 Wave-2 landed (committed)

- **Visibility shadow hookup** (`813abf4be0`, refined `79b50c4843`,
  `34a0044774`): integrated in `RenderExecutor::DispatchIndirectThreads`.
  `KYTY_VISIBILITY_SHADOW=1` shadows every 64th fb3c
  (`fb3ca6c727da6121`) dispatch against the guest result (sampled dispatches
  stay shadow+guest even in replace mode, as a live oracle).
  `KYTY_VISIBILITY_REPLACE=1` is evidence-gated replacement: non-sampled
  dispatches may replace only with the ENC2 builder-RA conjunction and
  `>=64` prior shadow comparisons (`kVisEvidenceMin = 64`); descriptor/
  capacity/readback failures fall back with counted buckets, never silently.
- **L3 builder-token shadow, pre-PM4 seam phase 1** (`813abf4be0`):
  `sceAgcCbDispatch` mints a shadow token *after* the PM4 packet is emitted
  (the packet is always emitted; nothing is suppressed in phase 1). Minting
  originally required 1x1x1 geometry + builder RA `0x9330eb6`; `79b50c4843`
  ungates the RA (that gate produced zero tokens — the RA in this TU is the
  CP-side caller class, e.g. `0x2f91f70`) so every 1x1x1 dispatch mints and
  the CP-side token match (token RA, derived `data_addr`, and re-proven
  `shader_hash == 817d…`) is the discriminator. Token sink:
  `AgcDriverL3BuilderShadowRecord_nid_no_patch` in KytyShim `EntryGpu.cpp`.
- **Strong-symbol fix** (`34a0044774`): the token declaration changes from
  weak to strong — a weak undefined symbol stays null across the PRX/NID
  loader boundary and the mint never fires. Same commit adds the VIS
  S-layout dump (first 48 words of the staging buffer).
- **L3 modules** (`deee313abc`): visibility compaction, meshlet decode, and
  native render graph landed as host-differential-tested standalone modules
  (enable/host tests per STATUS: visibility 396/0, meshlet 2591/0,
  render graph 21/21 before later expansions). Prefix-scan preamble/shadow
  groundwork: `18c0d83354`, `b257127c0b` (GPU preamble dispatch, live-A
  reads, status word); args-gen hookup at `d812658a`: `cf3d4e0a41`
  (shadow + env-gated replacement, fallback-safe).

**Not committed at HEAD (dirty tree at sync time — do not cite as landed):**
meshlet shadow classification (`KYTY_MESHLET_SHADOW=1`, default off,
`ValidateMeshletDesc`-only bucket counters in `renderDraw.cpp`) and the
render-graph record+match production wiring (`RenderGraphRecorder::
RecordSubmit` expansions in `renderGraph.cpp/.h` plus the `RecordSubmit`
call in KytyShim `EntryGpu.cpp`) exist only as uncommitted working-tree
changes on top of `34a0044774`. They require a commit + build before any
evidence claim. The standalone render-graph seam
(`RegisterRenderGraphRecorderSeam`/`MakeRenderGraphRecorderSeam`) is in
HEAD via `deee313abc`; production recording is not.

### 16.2 Stale-replay harness bug (runs 6788/6790) — fixed, private harness

Evidence: runs 6788 and 6790 both “completed” in ~13 s wall
(21:12:37–21:12:50 and 21:13:01–21:13:14) yet carry a `game.log` byte-
identical (same MD5) to run 6787’s and a frame profile identical to
6787’s (3169 frames / 294.888 s). Root cause, verified in the private
harness (not repo code):

- `run_session.py` scanned the previous session’s `game-*.log` tail, so a
  prior run’s ring/device-lost lines matched the new session’s fatal
  patterns and aborted it instantly (false abort).
- `run_bench_cache.sh` copied the newest game log / FrameProfile without a
  freshness check, silently replaying the previous run’s evidence as the
  new run’s.

Fixes applied to the private harness: `run_session.py` records baseline
log sizes at spawn and only scans growth beyond baseline in a log created
after session start (comment in-tree cites runs 6788/6790);
`run_bench_cache.sh` copies only a game log / FrameProfile with mtime
after run start (−5 s skew) and warns otherwise. Post-fix run 6791
produced a distinct fresh log/profile (389.739 s profiled), validating
the guard. **Rule: freshness-guard every future evidence copy** (log,
profile, kernel window, screenshots) against the run’s start epoch;
a copy that fails the guard is absent evidence, never replayed evidence.

### 16.3 Current blockers (ranked) and ordered gates to G1

1. **fb3c device-side corruption** — still wedging (6791: op-ts candidate
   `fb3ca6c7` tick 57131, ring gfx timeout soft-recovered, device lost).
   Host transition logs show zero upload/download/evict/forget transitions
   on watched SRT targets before wedges (6782); the corrupting transition
   is device-side only (deferred-replay window move / BDA slot divergence
   class), invisible to host logs. SRT layout corrected along the way:
   `+88 = 0`, `+96 = 1.0f` — D/E pointers are descriptor-encoded
   (Base48 in ShaderBufferResource qword pairs), not raw heap qwords.
2. **Prefix-scan replacement-flip evidence (L3-C1)** — shadow B-scan clean
   (`dwordsBscan=0`, prestatus ok; A-region off=24 mismatch is a
   compare-time overwrite artifact), but `replaced>0` not yet observed:
   817d binds are rare pre-fb3c-death, and 6791’s token queue was empty
   (`empty=7 matched=0`). Flip requires a bind-rich run with both
   init and merge branches exercised.
3. **Flood compile storms / watchdog terminations** — long frames remain
   compile-wait bound (6791: 116.8 s first frame, 20.4 s max post-startup
   frame, 8494 skipped ops); several zero-ring 600 s runs still end via
   watchdog/guest termination instead of completing.
4. **Frozen scene frame** — scene frames present but frozen/corrupt;
   actual rendered 3D ≈ 0.2 FPS. Player-controlled gameplay (G1) not
   demonstrated. No loading/presentation throughput figure is gameplay
   evidence (§0, §16.4).

Ordered gate list toward G1: (1) **name the fb3c corrupting transition**
(device-vs-backing D/E peek at bind joined by tick; descriptor-decoded
SRT watch targets) → (2) **flip prefix-scan L3-C1** (clean shadow, both
branches, RA∧hash, `replaced>0`, PM4-elimination counters moving) →
(3) **argsgen/visibility evidence** (shadow compares at/above evidence
thresholds with mismatches → 0; replacement counters, fallback buckets
accounted) → (4) **builder-token suppression phase 2** (suppress the PM4
packet at the pre-PM4 seam only after token matches are proven non-empty;
fallback-safe) → (5) **900 s gate run** (zero ring; one timeout stops
the run) → (6) **four-toolchain rebuilds + two independent reviews**,
then G1 assessment (3–5 actual rendered FPS, player-controlled).

### 16.4 Evidence hygiene (binding)

- Report **cold / warm / steady-state separately**; actual rendered FPS
  with frame times, compile counts, skip counts. Never present
  loading/presentation FPS as gameplay FPS or as evidence of a rendering
  improvement (6791’s profile states this explicitly: “rendering: failed
  … FPS does not demonstrate a rendering improvement” — its 10.89 fps
  profile figure is not a gameplay claim).
- **Ring-timeout stop rule:** one ring timeout ends the individual test
  run for investigation; evidence is preserved at the stop, no repeated
  stress loops against a wedged GPU (§13 Amendment 7).
- Freshness-guard all evidence copies (§16.2); every skip counted and
  logged; no fabricated counters/frames.

### 16.5 Corrections to prior sync notes

- Strong-symbol fix hash is **`34a0044774`** (HEAD), not `934a0044…` as
  stated in the originating sync brief; `git log` shows no such commit.
- §0 header branch (`experimental/native-backend-backend`) is stale;
  actual branch is `experimental/engine-native-backend`. Noted here
  rather than rewritten (append-only §16).
- STATUS.md tail ended at HEAD `06cf8fd4+` / run 6782; commits
  `813abf4be0`…`34a0044774` and runs 6783–6791 postdate it. The appended
  STATUS entry (2026-12-10) supersedes those tail lines.
- Meshlet shadow classification and render-graph record+match wiring are
  uncommitted working-tree changes at HEAD (§16.1), not landed commits.

## 17. Wave-2 uncommitted batch sync + run 6791 verdict (2026-12-10, HEAD `34a0044774`)

Append-only sync. HEAD remains `34a0044774` on
`experimental/engine-native-backend`; **no wave-2 batch item below is
committed**. Verified here against `git status --porcelain` (42 tracked
files modified, +6664/−356, plus 7 untracked: 5 native-backend test files,
`scripts/test_tool_freshness.py`, `docs/dev/experimental/GATE_900S.md`),
`git log --oneline -5`, and `df`. Items sourced only from the originating
workstream briefs (EVIDENCE-6791 / main-session reports) are marked
*(brief)* and were not independently re-run in this docs-only sync.

### 17.1 Wave-2 uncommitted batch inventory (grouped, all uncommitted)

| Group | Files (working tree) | State |
|---|---|---|
| L3 module evidence APIs | `visibility.cpp/.h`, `prefixScan.cpp/.h`, `argsGen.cpp/.h` (+351/+233 argsGen, +198/+136 visibility, +162/+208 prefixScan) | Expanded evidence APIs; see §17.4 host counts *(brief)* |
| Consumer wirings | VIS-WIRE / PREFIX-WIRE / ARGSGEN-WIRE in `renderCompute.cpp` (+385/−73), `renderDraw.cpp` (+152), `EntryGpu.cpp` (+773/−10), `Settings.cpp` (+73; `KYTY_VISIBILITY_{SHADOW,REPLACE}`, `KYTY_PREFIXSCAN_{SHADOW,REPLACE,PROBE}`, `KYTY_ARGSGEN_{SHADOW,REPLACE}`, `KYTY_MESHLET_SHADOW`, `KYTY_RENDER_GRAPH_FILE`, `KYTY_DEFERRED_*` registered — verified by grep) | Env-gated shadow/replace wiring; flips pending evidence (§17.5) |
| Gating fixes pending | GATE-FIX-ALL B1/B2/B3 in `pipelineCache.cpp/.h` (+519/+230), `pipelineManifest.cpp`, `bufferCache.cpp/.h`, `faultManager.cpp/.h`, `renderContext.cpp` | In flight *(brief)*; corresponds to GATING-REVIEW ledger §17.3 |
| ENC phase-1 token + phase-2 plumbing | `EntryGpu.cpp` L3 shadow token (`L3ShadowToken`, CP ack registry 8192 slots, `kL3MaxSuppressCandidatesPerWalk=64`), `Dispatch.cpp` (+8) | Phase 1 mint-after-emit (landed `813abf4be0`/`79b50c4843`/`34a0044774`); phase-2 = would-suppress *decision logging only* — verified in-tree comment: "no env combination suppresses a packet", nothing excised/substituted |
| ENC-FIX pending | (same `EntryGpu.cpp`) | Fix in flight for ENC-REVIEW MAJOR-1/2/3 *(brief)* |
| Render-graph record/match + RG-FIXES | `renderGraph.cpp/.h` (+388/+215) | Production `RecordSubmit` wiring still uncommitted (§16.1 stands); mutable-compile bug fixed+verified *(brief)*, §17.3 |
| Meshlet shadow | `renderDraw.cpp` (`KYTY_MESHLET_SHADOW`) | Classification only, default off; uncommitted |
| DEFER queue+drain+manifest+B1-fix | `pipelineCache.cpp/.h`, `pipelineManifest.cpp` (`KYTY_DEFERRED_DRAIN_BUDGET`, `..._MAX_ENTRIES`, `..._MAX_TICKS`) | DEFER-REVIEW B1 fixed *(brief)*; queue/drain/manifest present in tree |
| BDA G1/G2 registration fixes + BDA-S3 drain-before-evict | `bufferCache.cpp/.h`, `faultManager.cpp/.h` | S3 in tree *(brief)*; **BDA-S4 spec'd only, not implemented** |
| Broker F1–F7 | `resourceBroker.cpp/.h`, `commandTemplate.cpp`, `productionBroker.h`, `templateStore.cpp/.h` | In tree *(brief)* |
| Template store caps/durability | `production/templateStore.cpp/.h` (+156/+5) | Caps + atomic durability in tree *(brief)* |
| Tool freshness | `scripts/seed_merge.py` (+167/−26), `tools/frame-profile.py` (+66/−3), untracked `scripts/test_tool_freshness.py` (471 lines, 2 test functions) | Harness wiring landed in private harness (§16.2); reported 26/26 tests *(brief, count unverified here — see §17.6)* |
| CI guard rewrite + workflow wiring pending | `scripts/ci/check-shipped-spirv.sh` (+257/−72), `package.sh`, `package-windows.sh` | Script rewritten in tree; workflow wiring pending at first check (no `.github/workflows/` change), but by end of this sync concurrent work had modified `.github/workflows/manual-windows.yml` + `release.yml` and `KytyShim/src/Config.cpp` (not this sync) — wiring in flight, uncommitted |
| Env-registry fix pending | `Settings.cpp` | Fix pending *(brief)*; stale-warning hygiene §17.6 |
| Label-diag pending | (no dedicated file in `git status`) | Pending *(brief)*; unverified in tree |
| Docs (other owners, not this sync) | `CLASS_R_DEEPDIVE.md`, `POLARIS_KERNELS.md`, `PROGRESSION_ANALYSIS.md`, `l3/{ENCLOSING_ROUTINES_2,MESHLET,RENDER_GRAPH}.md`, untracked `GATE_900S.md` (437 lines; header verified: gate = ≥3 actual FPS, ≥900 s steady player-controlled, zero ring/device-loss/watchdog/skips) | In tree, uncommitted |
| Disk reclamation | — | `noble-linux-instr` absent under `/mnt/hdd` (verified); `/` 11G free (verified, matches brief); **`/mnt/hdd` now 166G available per `df` — contradicts brief's 79G** (see §17.6) |

Submodule entries `3rdparty/jxrlib`, `3rdparty/tracy` show modified with
0-line diffs (pointer-only; do not cite as content changes).

### 17.2 Run 6791 verdict (fresh; per EVIDENCE-6791 + main, corroborated by §16/STATUS)

- **Freshness:** post-fix fresh log/profile (389.739 s profiled), not a
  6788/6790-style replay (§16.2). Guard validated.
- **Wedge:** fb3c still wedges — op-ts candidate `fb3ca6c7` tick **57131**,
  ring gfx timeout soft-recovered 21:20:44 *(time per brief; tick/wedge
  corroborated by §16.3)*, device lost.
- **Builder token:** queue **empty 7/7** (`empty=7 matched=0`); token mint
  still **undemonstrated** end-to-end. Builder rows at tick 53108 vs CP
  checks **+175** lag *(brief)*.
- **Expected-data default stale:** in-tree default is `0xa8f5600`
  ("run-6768 817d cluster", verified `EntryGpu.cpp:970`) vs deterministic
  `0xa957a00` *(brief)*. Override exists and is verified in-tree:
  `KYTY_L3_BUILDER_SHADOW_DATA_ADDR` parsed via `strtoull(...,0)`.
  Run 6792 must pass the override explicitly (§17.5).
- **VIS identification:** ident + S-layout dump fired; `word0=0x34333231`
  ("1234" LE pattern) *(brief; dump mechanism landed `34a0044774`)*.
  **48B slot hypothesis unproven**; s-dump retained for follow-up.
- **Prefix shadow:** A-artifact only (B-scan clean, A-region off=24
  compare-time overwrite — §16.3); no clean both-branch shadow yet.
- **Writer-candidates:** 0 — watch armed only 1 tick pre-wedge *(brief)*;
  too late to attribute. Early-watch arming required in 6792.
- **Skips:** 8494 skipped ops (corroborated §16.3).
- **FPS:** presentation figure is **not** gameplay. Brief cites **16.02 fps
  presentation** vs §16.4's **10.89 fps profile figure** — both loading/
  presentation throughput; actual 3D ≈ **0.2 fps**, scene frozen per
  FROZEN-FRAME H-E *(brief)*. Figure discrepancy flagged in §17.6; neither
  number is a gameplay claim (§0 binding).

### 17.3 Review findings ledger

| Finding | State |
|---|---|
| DEFER-REVIEW B1 | Fixed *(brief)* — in-tree with DEFER batch §17.1 |
| GATING-REVIEW B1/B2/B3 | Fix in flight (GATE-FIX-ALL, §17.1) *(brief)* |
| RG-MESH-REVIEW | Fixed *(brief)* |
| ENC-REVIEW MAJOR-1/2/3 | Fix in flight (ENC-FIX, §17.1) *(brief)* |
| renderGraph mutable-compile bug | Fixed + verified *(brief)* |

No review artifacts were located under `docs/dev/` by grep for these IDs
in this sync (only historical F1/F5/F6 references); states above rest on
the workstream briefs and are marked *(brief)* accordingly.

### 17.4 Host-test status (all pre-main-build, standalone g++)

Reported *(brief; not re-run in this docs-only sync)*: prefixScan **100**,
argsGen **246424**, visibility **432**, meshlet **2591**, renderGraph
**ALL PASS** (standalone g++); freshness tools **26/26**. Untracked test
files present in tree: `prefixScanTest.cpp` (580 lines), `argsGenTest.cpp`
(737), `visibilityTest.cpp` (298), `meshletTest.cpp` (365),
`renderGraphTest.cpp` (455); `tests/CMakeLists.txt` +53 wires them.
**In-tree ctest suite pending main build** — no count here is a built-tree
result. Note visibility 432 supersedes §16.1/STATUS's 396 (expanded
uncommitted test; §17.6).

### 17.5 Blockers ranked + ordered next gates

1. **fb3c device-side corruption** (6791 tick 57131; zero host transitions
   6782; D/E descriptor-encoded, SRT +88=0/+96=1.0f) — token mint also
   undemonstrated (empty 7/7), so ENC phase-2 cannot be evaluated yet.
2. **GATE-FIX-ALL / ENC-FIX fixes in flight** — gating correctness blocks
   trustworthy flips; ENC MAJORs block token-suppression arguments.
3. **Prefix/argsgen/visibility flip evidence** — shadow A-artifact only;
   `replaced>0` unobserved; both-branch shadow not yet clean.
4. **Flood compile storms / watchdog terminations** (8494 skips in 6791;
   §16.3) and **frozen scene** (~0.2 actual FPS; G1 not demonstrated).

Ordered gates: (1) **main build of the wave-2 batch** (ctest suite §17.4)
→ (2) **commit batch** (per-group, this inventory) → (3) **evidence run
6792** with `KYTY_L3_BUILDER_SHADOW_DATA_ADDR` override (§17.2), VIS probe
(S-dump analysis), and **early watch arming** (≫1 tick pre-wedge) →
(4) **flips** (prefix L3-C1, then argsgen/visibility, each on clean
both-branch shadow + RA∧hash + counters moving) → (5) **BDA-S4**
implementation (S3 done, S4 spec'd) → (6) **900 s gate** per
`GATE_900S.md` (≥900 s steady player-controlled ≥3 actual FPS, zero ring/
device-loss/watchdog/skips; one ring stops the run) → four-toolchain +
two reviews → G1 assessment unchanged (§16.3 tail).

### 17.6 Evidence hygiene + contradictions found in this sync

- **PRX identity not logged in artifacts** — PRX-LOG logging pending
  *(brief)*; run verdicts must not cite an assumed PRX hash.
- **Env-registry stale warnings** — fix pending *(brief)*; warnings in
  existing logs are not evidence of env misconfiguration until fixed.
- **Freshness guards now in harness + tools** — private harness guards
  (§16.2) plus in-tree `seed_merge.py`/`frame-profile.py` freshness
  handling and `test_tool_freshness.py`; rule unchanged: freshness-guard
  every evidence copy vs run-start epoch.
- **Contradictions flagged (not silently resolved):**
  1. Disk: brief "79G free on /mnt/hdd" vs `df` **166G available** at sync
     time (`/` 11G matches brief). Reclamation may have freed more after
     the brief; use 166G as current, re-check before citing either.
  2. Run 6791 FPS: brief **16.02 presentation fps** vs §16.4 **10.89 fps
     profile figure**. Different counters presumed; both non-gameplay.
     Reconcile from the 6791 profile before citing either in future.
  3. Visibility host count: §16.1/STATUS **396** vs brief **432**
     (uncommitted expanded test). 432 is the later figure; unverified here.
  4. Freshness "26/26": untracked test file has 2 top-level test functions;
     26 presumably counts internal cases *(brief)* — unverified here.
  5. §0 header branch (`experimental/native-backend-backend`) remains
     stale vs actual `experimental/engine-native-backend` (already noted
     §16.5; not rewritten, append-only).
  6. §16.1 “meshlet shadow + render-graph RecordSubmit uncommitted” —
     **still true** at this sync (files `M`, no new commit); not a
     contradiction, recorded so §16 is not misread as landed.

## 18. Wave-3 checkpoint — post-6791 (2026-12-10, HEAD `34a0044774`)

Append-only checkpoint. DOCS ONLY: no code, build, or game/GPU run by
this sync. HEAD remains `34a0044774` on
`experimental/engine-native-backend`; **nothing in wave-3 below is
committed and the main build has NOT run** (§18.4). Snapshot taken
2026-12-10 21:54 CET: `git status --porcelain | wc -l` = **75**
(67 tracked modified + 8 untracked: 6 native-backend `*Test.cpp`
incl. `productionTestStubs.cpp`, `scripts/test_tool_freshness.py`,
`docs/dev/experimental/GATE_900S.md`); `git diff --stat` tail
**67 files changed, 12314 insertions(+), 646 deletions(-)**.
Insertion/deletion totals were still moving during this sync
(12201/644 → 12314/646 — concurrent editors active); re-verify at
land/commit time and do not cite §17.1 per-file +/- figures as
current. `df`: `/` **11G free** (98% full), `/mnt/hdd` **168G
available** (supersedes §17.6's 166G; §18.6.7). Items sourced from
workstream reports are marked *(brief)*; items checked in-tree in
this sync are marked *(verified)*. In-flight items are labelled as
such — nothing below marked in-flight is landed evidence.

### 18.1 Wave-3 inventory grouped (post-6791, all uncommitted)

- **GATE-FIX-1/2** *(brief)*: gating fixes over the §17.1
  GATE-FIX-ALL B1/B2/B3 groundwork. Gate fallbacks counter-clean per
  PM4-AUDIT-2 *(verified, `PM4_COUNTERS.md` §7.2)*.
- **ENC chain** *(brief; TOKEN-DERIVE verified in-tree)*:
  M1 peek/pop; **TOKEN-DERIVE record-all** mint (every 1x1x1 stub30
  dispatch recorded with RA + builder-derived `data_addr` as-is,
  `EntryGpu.cpp:1171ff` *(verified)*); KIND2-WIRE;
  **TOKEN-FIX-6792 stale-drop** (in flight; see TOKEN-CHAIN-REVIEW,
  §18.2 — 6792 run must discriminate staleness by evidence, not
  pre-filter).
- **BDA-S4 + FIX** *(brief)*: S4 now implemented + fix in tree
  (supersedes §17.1 “spec'd only”, §18.6.3). Builds on
  BDA-S3 drain-before-evict (§17.1).
- **DEFER** *(brief)*: queue/drain/fix in tree; **REPLAY-1 capture**
  done; **REPLAY-2 in flight**; **DEFER1-REVIEW BLOCKER B1** open —
  deque-erase self-pointer corruption; fix queued (shared_ptr
  indirection + sig coverage M1-parts, est. M2). Distinct from the
  §17.3 DEFER-REVIEW B1 (fixed); do not conflate (§18.6.9).
  `DEFERRED_REPLAY_BUDGET` / `DEFERRED_REPLAY_MAX_AGE` settings
  pending DEFER-REPLAY-2 *(verified absent by grep;
  `KYTY_DEFERRED_DRAIN_BUDGET` is registered, `Settings.cpp:52`)*.
- **Broker/template lifetimes** *(brief)*: S1/S2/S3/S6, DRAW-UNIFY,
  SWAP-TEMPLATE / COMPUTE-TEMPLATE / TEMPLATE-PATH, FIND-COPY,
  thread-safety hardening. LIFETIME-REVIEW found no reachable
  blocker; its M1–M4 fixes are **in flight** (§18.2).
- **Label diagnostics** *(brief)*: LABEL-DIAG / MEMSEMA / WATCHDOG
  (supersedes §17.1 “pending, unverified in tree”, §18.6.5).
- **CI W1-W7 complete** *(brief; 6 `.github/workflows/*.yml` files
  modified in current `git status` — verified)*: supersedes §17.1
  “workflow wiring pending” (§18.6.4).
- **Settings registry** *(brief)*: **214 green**, settings checker
  exit 0 (§18.3); except the two DEFER-REPLAY-2 settings above.
  Supersedes §17.1/§17.6 “env-registry fix pending” (§18.6.4).
- **Harness**: env forwarding + freshness guards (§16.2/§17.6
  stand; `seed_merge.py`/`frame-profile.py` + private harness).
- **Seed sweep** *(brief)*: seed re-sweep in wave; auto-merge
  contract unchanged (§14).
- **Disk state** *(verified)*: `/` 11G free; `/mnt/hdd` 168G
  available at snapshot.

### 18.2 Review ledger update

| Review | Outcome (this checkpoint) |
|---|---|
| BDA-S4-REVIEW | B1 blocker **fixed** *(brief)* |
| GATE-FIX-REVIEW-2 | **Verified**; MAJOR-1/2 fixed by GATE-FIX-2 *(brief)* |
| DEFER-REVIEW | **Fixed** *(brief)* — this is the §17.3 B1; separate from DEFER1-REVIEW below |
| TOKEN-CHAIN-REVIEW | **2 BLOCKERS**: stale-head wedge → TOKEN-FIX-6792; RA contradiction → 6792 discriminates, **DO NOT pre-filter** *(brief)* |
| TEMPLATE-WIRE-REVIEW | M1/M2/M3 → FIX-A/B **in flight** *(brief)* |
| LIFETIME-REVIEW | **No reachable blocker**; M1–M4 fixes **in flight** *(brief)* |
| DEFER1-REVIEW | **BLOCKER B1** (deque erase self-pointer corruption); fix queued: shared_ptr indirection + sig coverage M1, est. M2 *(brief)* |
| PM4-AUDIT-2 | **Clean**; D1/D3 implications for gate runs *(verified in-tree, `PM4_COUNTERS.md` §7)*: D1 = thin/fill denominator holes inflate `native_pct` (§7.5); D3 = prefix/argsgen gates need SHADOW+REPLACE together (§7.5, §18.5/§18.6.8) |

### 18.3 Host-test status (standalone, pre-main-build)

Reported in workstream summaries *(brief; NOT re-run in this
docs-only sync — no build was run)*:

| Suite | Count |
|---|---|
| prefixScan | 396 |
| argsGen | 606463 |
| visibility | 432 |
| meshlet | 2591 |
| renderGraph | 70 |
| adapter | 46 |
| production | 101 stock / 114 ANYPS5 variant |
| freshness tools | 26/26 |
| settings checker | exit 0 (214 registered) |

Supersedes §17.4 figures (prefix 100, argsGen 246424, renderGraph
“ALL PASS”) — §18.6.2. Visibility 432 stands (§17.4). **In-tree
ctest suite still pending the first main build (§18.4)** — no count
here is a built-tree result.

### 18.4 Pre-build state

**BUILD-PREP PASS** *(brief)*: no compile blockers found statically.
Caveats: the settings checker was red at sweep time and is now green
(214, §18.3); one POLARIS blank-line nit outstanding *(brief)*.
**The build has NOT yet run — the first compile of the wave-2/3
batch is the next milestone** (§18.5 step 2). Do not cite any
host count in §18.3 as ctest evidence.

### 18.5 Ordered next gates (backbone unchanged, order updated)

1. **Land editors** — all in-flight items above reach a stable tree
   (incl. TOKEN-FIX-6792, FIX-A/B, LIFETIME M1–M4, DEFER1-B1 fix,
   DEFER-REPLAY-2 settings).
2. **Serialized build** (single build lock; first compile, §18.4).
3. **Fix-up** — compile/link fallout only, no scope additions.
4. **ctest** — in-tree suite (§18.3 counts are the expectation,
   not the result).
5. **Commit batch** — per-group commits; **split `EntryGpu.cpp`
   ENC/RG hunks** into separate commits (ENC chain vs
   render-graph RecordSubmit wiring).
6. **Deploy** (PRX set to the test harness).
7. **6792 evidence run** — envs **SHADOW+TRACE+ORIGINS mandatory**
   for the token chain; **token addr override no longer needed**
   post-TOKEN-DERIVE telemetry *(verified, `EntryGpu.cpp:981ff,
   1171ff`)*; do not pre-filter (TOKEN-CHAIN-REVIEW, §18.2); VIS
   probe layouts from **VIS-LAYOUT-RE**; early watch arming (§17.2).
8. **Flips per evidence** — prefix (L3-C1), then argsgen/visibility;
   each on clean shadow + RA∧hash + PM4 counters moving, with
   **SHADOW+REPLACE together** (D3, §7.5).
9. **DEFER-REPLAY-2/3 validation** (incl. the two pending settings).
10. **900 s gate** per `GATE_900S.md` (≥900 s steady
    player-controlled ≥3 actual FPS, zero ring/device-loss/
    watchdog/skips; one ring stops the run) — noting D1/D3 caveats
    (§18.2) → four-toolchain + two reviews → G1 unchanged (§16.3).

### 18.6 Contradictions / superseded §17 claims

1. **Token override (§17.2, §17.5): superseded.** §17 required
   `KYTY_L3_BUILDER_SHADOW_DATA_ADDR` explicitly for 6792 because
   the expected-data default was stale. Post-TOKEN-DERIVE the mint
   records RA + builder-derived `data_addr` as-is and the expected
   address is telemetry-baseline only *(verified,
   `EntryGpu.cpp:981ff, 1171ff`)* — override no longer needed, and
   pre-filtering by it is prohibited by TOKEN-CHAIN-REVIEW (§18.2).
2. **Host counts (§17.4): superseded** — prefix 100→396, argsGen
   246424→606463, renderGraph “ALL PASS”→70; adapter (46),
   production (101/114), settings checker (214) are new rows.
   Visibility 432 unchanged.
3. **BDA-S4 (§17.1 “spec'd only, not implemented”): superseded** —
   BDA-S4 + FIX in tree *(brief)*.
4. **CI wiring + env-registry (§17.1 “pending”): superseded** — CI
   W1-W7 complete, settings 214 green (§18.1).
5. **Label-diag (§17.1 “pending, unverified”): superseded** —
   LABEL-DIAG/MEMSEMA/WATCHDOG in wave-3 inventory *(brief)*.
6. **Gate order (§17.5 build→commit→6792→…→BDA-S4): superseded**
   by §18.5 (editors land first, BDA-S4 before build, DEFER-
   REPLAY-2/3 before the 900 s gate, EntryGpu split commit).
7. **Disk (§17.6): partially superseded** — `/mnt/hdd` 166G→**168G**
   at this snapshot (churn; re-check before citing). `/` 11G
   unchanged. The §17.6 flag (brief's 79G vs df) remains unresolved
   history; cite df, not the brief.
8. **GATE_900S env nuance (already corrected upstream)**: §17.5
   cited the 900 s gate without the D3 caveat. `PM4_COUNTERS.md`
   §7.5 D3 *(verified)* corrects `GATE_900S.md` §1.7's former
   “no in-code shadow-evidence minimum” for prefix-scan/argsgen:
   replace gates require **SHADOW=1 together with REPLACE=1**
   (≥64 ok compares, 0 mismatches); replace-only never opens. D1
   (§7.5) likewise qualifies any `native_pct` read in gate runs.
   Recorded here so §17.5 is not read standalone.
9. **DEFER B1 naming collision**: §17.3 DEFER-REVIEW B1 (fixed) ≠
   DEFER1-REVIEW BLOCKER B1 (open, deque self-pointer, §18.2).
10. **Diffstat churn**: §17.1 “+6664/−356” and this sync's opening
    snapshot are both stale within minutes under concurrent
    editors (12201/644 → 12314/646 during §18 drafting). Porcelain
    count (75) was stable; +/- totals are a moving target until
    editors land (§18.5 step 1).
11. **Carried, NOT superseded**: 6791 FPS figure discrepancy
    (16.02 presentation vs 10.89 profile, §17.6.2) still
    unreconciled — both non-gameplay; fb3c device-side corruption
    and frozen-scene blockers (§17.5) unchanged; actual 3D ≈0.2 FPS,
    G1 not demonstrated.

## 19. Review-fix ledger checkpoint — post-§18 (2026-12-10, HEAD `34a0044774`)

Append-only checkpoint. DOCS ONLY: no code, build, or game/GPU run by
this sync. HEAD remains `34a0044774` on
`experimental/engine-native-backend`; **nothing in §19 below is
committed and the main build has NOT run** (§19.4). Snapshot verified
in-tree at **2026-12-10T22:01:44+01:00**: `git status --porcelain |
wc -l` = **79** (71 tracked-modified porcelain entries + 8 untracked:
6 native-backend `*Test.cpp` incl. `productionTestStubs.cpp`,
`scripts/test_tool_freshness.py`,
`docs/dev/experimental/GATE_900S.md`); `git diff --stat | tail -1` =
**71 files changed, 13823 insertions(+), 706 deletions(-)**.
Tree was still moving at snapshot (newest mtimes: `renderCompute.cpp`
22:01:26, `EntryGpu.cpp` 22:00:27, `POLARIS_KERNELS.md` 21:59:07 —
*verified*); re-verify counts at land/commit time (§19.6.13).
Items from workstream briefs are marked *(brief)* and were NOT
re-verified here unless marked *(verified)*.

### 19.1 Review-fix ledger (finding → fix workstream → status)

| Finding | Fix workstream | Status |
|---|---|---|
| DEFER-REVIEW B1 (the §17.3 item; ≠ DEFER1-REVIEW B1, §18.6.9) | DEFER-FIX | **Fixed** *(brief)* |
| BDA-S4-REVIEW B1 + M1–M3 | BDA-S4-FIX | **All fixed** *(brief; §18.2 recorded B1 only — §19.6.6)* |
| GATE-FIX-REVIEW-2: B1 partial / B2 / B3 | GATE-FIX-2 | **Verified** *(brief)*; GATE-FIX-2 closed **MAJOR-1 race** + **MAJOR-2 ticket vacuity**; **GATE-FIX2-REVIEW confirms both CLOSED**; remaining **MINOR-1 observability → VIS-REWORK counters** (open, §19.2) *(brief)* |
| TOKEN-CHAIN-REVIEW **BLOCKER-1** stale-head wedge | TOKEN-FIX-6792 (**K=16 drop**) + TOKEN-FIX2 (**dims gate / `drop_no_symbol`**) | **Both reviewed PASS** *(brief)* |
| TOKEN-CHAIN-REVIEW **BLOCKER-2** RA contradiction | — (by design) | **UNRESOLVED by design**: 6792 discriminates via `stamped`/`ra_vs_expected` counters; **do not pre-filter** *(brief)* |
| TEMPLATE-WIRE-REVIEW M1/M2/M3 | FIX-A / FIX-B / FIX-B2 | **Landed** *(brief)*; FIX-A-REVIEW: no blocker/major; FIX-B-REVIEW minors → FIX-B2 |
| LIFETIME-REVIEW M1–M4 (review itself: no reachable blocker) | FIX-1/2/3 | **Landed** *(brief)*; FIX-REVIEW: **MAJOR-1/2 addressed by FIX-3, review of FIX-3 in flight** — not yet closed |
| DEFER1-REVIEW **BLOCKER B1** deque corruption | DEFER1-FIX (**shared_ptr** indirection) | Fix landed *(brief)*; **review in flight** (§19.4) — not closed. M1 sig unified; M2 est.; M3 sentinel docs *(brief)* |
| DEFER2-REVIEW: BLOCKERS B1 cpu-args live re-read, B2 validation coverage, B3 missing dep-check/taint in tails; MAJORs M1–M8 (below) | DEFER2-FIX | **QUEUED after REPLAY-3** *(brief)*; **DEFER-REPLAY execution must stay env-off until DEFER2-FIX lands** (§19.5) |
| PM4-AUDIT-2 | — (audit) | **Clean** *(brief)*; D1/D2/D3 noted; **D2 check-pass double-count fix queued** |

DEFER2-REVIEW MAJORs *(brief)*: M1 confirmation-after-drop; M2 budget
counts grants not records; M3 thin live-match miss; M4 live-match
`cs_regs` vacuity (**REPLAY-3 widening in flight**); M5 index
stability; M6 CoversMeta indexing; M7 EXIT_IF paths; M8
guard-refused-as-success.

### 19.2 VIS wrong-buffer finding (VIS-LAYOUT-RE, VISIBILITY.md §7)

**Verified in-tree** (`VISIBILITY.md` §7.1, §7.4-H1): the compaction
records live in the **SRT buffer** (`s48` = SRT buffer at index `v13`);
**q72 = index source** (`v13` comes from q72-buffer words) — the hook
slot-scans the q72 buffer, i.e. the **wrong buffer**. The
terminator-as-count **heuristic has no guest counterpart** (absence of
a terminator falsifies terminator-as-count, not a stride).
**VIS-REWORK in flight** *(brief)*: SRT-buffer scan + layout
candidates + ticket counters (absorbs GATE-FIX2-REVIEW MINOR-1,
§19.1) + **s-dump 46-arg bug fix**. **VIS replacement remains
fail-closed** until VIS-REWORK lands — no q72-buffer evidence can open
the replace gate (§19.6.8).

### 19.3 Test ledger update (standalone, pre-main-build)

Reported *(brief; NOT re-run in this docs-only sync — no build)*:

| Suite | §18.3 | Now |
|---|---|---|
| adapter | 46 | **55** |
| production | 101 stock / 114 ANYPS5 variant | **101/114** (unchanged) |
| templateWiring | — (no row) | **89** (new row) |
| renderGraph | 70 | **70** (unchanged) |
| freshness tools | 26/26 | **26/26** (unchanged) |
| settings checker | exit 0 (214 registered) | **exit 0 (216 registered)** |

Rows not restated by the brief (prefixScan, argsGen, visibility,
meshlet) are carried from §18.3 as **unverified here**. The +2
settings delta is *consistent with* the two DEFER-REPLAY settings
§18.1 found absent — now **present** *(verified)*:
`KYTY_DEFERRED_REPLAY_BUDGET` / `KYTY_DEFERRED_REPLAY_MAX_AGE_FRAMES`
(`Settings.cpp:56,58`); the 216 count itself is *(brief)*.
**In-tree ctest still pending the first main build (§19.4)** — no
count here is a built-tree result.

### 19.4 Pre-build state

- **Final editors in flight — build NOT yet started** *(brief)*:
  DEFER-REPLAY-3, DEFER1-FIX-REVIEW, LIFETIME-FIX3-REVIEW + reviews
  (VIS-REWORK §19.2 also in flight; DEFER2-FIX queued, not yet an
  editor). Discernible in-tree *(verified)*: mtimes minutes-to-seconds
  before the §19 snapshot (renderCompute 22:01:26, EntryGpu 22:00:27);
  a per-editor list beyond the brief's is **unverified**.
- **BUILD-PREP PASS earlier** *(brief; carried from §18.4)*: no compile
  blockers found statically. Settings checker green (§19.3); **POLARIS
  nit fixed** *(brief; `POLARIS_KERNELS.md` touched 21:59:07 —
  verified mtime only, nit content unverified here)*.
- **Seed merge manual6791 running** *(verified process)*: `seed_merge.py`
  merging bench-0x70726f6791 PipelineCache.run into
  `seed-base-10.next.manual6791` (started 21:49, still running at
  snapshot); started after the **wrapper-killed auto-merge** *(brief
  provenance; kill itself unverified here)*.

### 19.5 Ordered next gates

build → fix-up → ctest → commit (split `EntryGpu.cpp` ENC/RG hunks)
→ deploy → **6792** → **DEFER2-FIX validation** → flips → 900 s gate
(per `GATE_900S.md`, → four-toolchain + two reviews carried from
§18.5 step 10). Notes: 6792 must discriminate TOKEN BLOCKER-2 by
counters, never pre-filter (§19.1); VIS evidence now comes via
VIS-REWORK (fail-closed until then, §19.2); **DEFER-REPLAY execution
stays env-off by default until DEFER2-FIX lands** (queued after
REPLAY-3) — replay *code* landing does not open the env gate.

### 19.6 Contradictions / superseded §18 claims

1. **TOKEN-FIX-6792 (§18.2 “in flight”): superseded** — landed
   (K=16 drop) + TOKEN-FIX2 (dims gate/`drop_no_symbol`), both
   reviewed PASS *(brief)*. BLOCKER-2 RA contradiction remains
   unresolved by design; “DO NOT pre-filter” (§18.2) stands.
2. **TEMPLATE-WIRE FIX-A/B (§18.2 “in flight”): superseded** —
   FIX-A/B/B2 landed; FIX-A-REVIEW no blocker/major; FIX-B-REVIEW
   minors → B2 *(brief)*.
3. **LIFETIME M1–M4 fixes (§18.2 “in flight”): superseded** —
   FIX-1/2/3 landed; MAJOR-1/2 addressed by FIX-3; FIX-3 review in
   flight, so LIFETIME is **not closed** *(brief)*.
4. **DEFER1-REVIEW B1 (§18.2 “open; fix queued”): superseded in
   part** — DEFER1-FIX (shared_ptr; M1 unified, M2 est., M3 sentinel
   docs) landed per brief, but DEFER1-FIX-REVIEW is in flight (§19.4):
   treat as **unclosed until reviewed**. The §18.6.9 naming collision
   (DEFER-REVIEW B1 ≠ DEFER1-REVIEW B1) still stands.
5. **GATE-FIX-REVIEW-2 (§18.2 “Verified; MAJOR-1/2 fixed”):
   expanded, not contradicted** — B1 partial/B2/B3 verified;
   GATE-FIX2-REVIEW confirms MAJOR-1/2 CLOSED; new MINOR-1
   observability → VIS-REWORK counters *(brief)*.
6. **BDA-S4-REVIEW (§18.2 “B1 fixed”): expanded** — B1+M1–M3 all
   fixed by BDA-S4-FIX *(brief)*.
7. **PM4-AUDIT-2 (§18.2 “D1/D3 implications”): expanded** — D1/D2/D3
   noted; D2 check-pass double-count fix queued *(brief)*.
8. **VIS probe assumptions (§18.5 steps 7–8): superseded** — §19.2
   wrong-buffer finding (records in SRT buffer, q72 = index source;
   terminator heuristic has no guest counterpart; *verified*,
   `VISIBILITY.md` §7) removes q72-layout probing as VIS evidence;
   VIS-REWORK (SRT scan + candidates + counters + s-dump fix) is in
   flight and replacement stays fail-closed.
9. **DEFER-REPLAY settings (§18.1 “pending; verified absent”):
   superseded** — `KYTY_DEFERRED_REPLAY_BUDGET` /
   `_MAX_AGE_FRAMES` present *(verified, `Settings.cpp:56,58`)*;
   settings count 214→216 *(brief)*. REPLAY-2 (§18.1 “in flight”) is
   succeeded by REPLAY-3 widening for DEFER2 M4 *(brief)*.
10. **Host counts (§18.3): partially superseded** — adapter 46→55,
    settings 214→216, templateWiring 89 new row; production 101/114,
    renderGraph 70, freshness 26/26 unchanged (§19.3). All *(brief)*,
    none re-run here.
11. **POLARIS nit (§18.4 “outstanding”): superseded** — fixed
    *(brief)*; only the 21:59:07 mtime is verified here.
12. **Gate order (§18.5: flips step 8 → DEFER-REPLAY validation
    step 9): superseded** by §19.5 (6792 → DEFER2-FIX validation →
    flips → 900 s; replay execution env-off until DEFER2-FIX lands).
13. **Diffstat churn (§18.6.10, recurs):** §18 snapshot 75 porcelain /
    67 files 12314/646 (21:54) → §19 snapshot **79 / 71 files
    13823/706 (22:01:44)**, with mtimes seconds before snapshot —
    counts are a moving target until editors land (§19.4).
14. **New, no §18 counterpart:** DEFER2-REVIEW blocker/major set and
    VIS §7 wrong-buffer finding (§19.1/§19.2) postdate §18.
15. **Carried, NOT superseded**: 6791 FPS discrepancy (§18.6.11);
    fb3c device-side corruption + frozen scene; 900 s gate +
    gameplay/G1 still NOT achieved (actual 3D ≈0.2 FPS).

## 20. Wave-5 checkpoint — post-§19, runs 6792–6794 (2026-12-10, HEAD `68d8b32f34`)

Append-only checkpoint. DOCS ONLY: no code, build, or game/GPU run by
this sync. Snapshot verified in-tree at **2026-12-10T23:25+01:00**:
`git log --oneline -8` HEAD = **`68d8b32f34`** on
`experimental/engine-native-backend`; `git status` clean except
`3rdparty/jxrlib` + `3rdparty/tracy` submodule pointer entries
(0-line diffs per §17.1 convention). Items from workstream briefs are
marked *(brief)* and were NOT re-run/re-verified here unless marked
*(verified)*. Seed state in §20.5 was checked directly at write time.

### 20.1 Commits since §19 + build chain

Verified `git log --oneline -8` (newest first) and `git show --stat`:

| Commit | Subject (verified) | Scope note |
|---|---|---|
| `3140da39a8` | defer: B3 readiness rework + latch invalidation completion + deferred-download guard | 4 files, +275/−16 *(verified stat)* |
| `a204f761f0` | shim/guest_gpu: token counters first-mint emission + watchdog snapshot export | 3 files, +109/−63 *(verified stat)* |
| `31546ed751` | bufferCache: deferred-context download guards completion + pending-writes lock domain | 3 files, +390/−40 *(verified stat)* |
| `3c0eef53ff` | bufferCache: peek-collect completeness + pending-writes lock domain completion | 2 files, +101/−19 *(verified stat)* |
| `68d8b32f34` | token: scan-pop matching consume + first-mint emission + record-all mint | 3 files, +265/−38 *(verified stat)*; brief also attributes a candidate-cap change to this commit — cap is not named in the verified subject, treat as *(brief)* |

Builds *(brief; no build was run by this sync)*: `wave3-build3`
**rc=1** (`-fno-exceptions` vs try/catch + private-access error + 2
`renderCompute` errors); builds **4/6/7/8/9** chained fixes to **rc=0**.
PRX shas *(brief)*: `ed660951` (runs 6792/6793) → `7e267ed2` →
`d67d830d` → `6fc703f4`. **Build9 / final PRX state is pending at
write time per the brief — its rc=0 and PRX sha are unverified here**
(see §20.8.2); do not cite `6fc703f4` as deployed until the artifact
is checked.

### 20.2 Run findings 6792–6794 *(brief unless noted)*

- **6792** (PRX `ed660951`): host assert crash root-caused to the
  deferred shadow-compare `DownloadMemorySync`. Token mint=0
  root-caused to a **stale Dec-9 `libSceAgc.prx` in the runtime** —
  the deploy step now copies **ALL PRXs**, not a subset.
- **6793** (PRX `ed660951`): watchdog-stub SIGSEGV; defer producer
  replay executed **6 / confirmed 3 / 0 validation drops**; VIS
  **no-plausible-layout**; label waits complete through **c45**.
- **6794**: mint works — CP registry `minted=4096 stamped=893`,
  head-of-line blocked `matched=0` (scan-pop implemented **after**
  6794, in `68d8b32f34`); watchdog snapshot `valid=0` pre-export-fix
  (`a204f761f0`); defer captures saturate the **512-range cap**;
  termination watchdog-stub SIGSEGV at frame **~3138**.

### 20.3 Review ledger additions since §19 *(brief)*

| Review | Outcome |
|---|---|
| TOKEN-CHAIN-REVIEW | 2 BLOCKERs: stale-head → **K=16 drop landed**; RA contradiction **OPEN** — but 6794 suppress summaries show `stamped=893`, so the RA conjunct appears satisfiable in practice. Note carefully: empirical evidence weakens the contradiction premise; it does **not** by itself close the blocker (formal re-review / 6795 `matched>0` still required, §20.6) |
| TOKEN-GROUP-REVIEW | **BLOCKER-1** (dims domain) — fixed by SCANPOP raw-dims (`68d8b32f34`) |
| DEFER2-FIX-REVIEW | B3 MAJORs → DEFER2-FIX2; **producer-only replay cleared to enable** (consumer execution still env-off pending validation, §20.6) |
| DEFER3-FIX-REVIEW | B1 latch stale-confirm → FIX2 invalidation; **MAJOR-1/2 closed by FIX2 review PASS** |
| BUFFER-GUARD chain | Conditional pass → GUARD2/3/4 + PENDING-LOCK/2/3/4 (`31546ed751`, `3c0eef53ff`) |
| LIFETIME reviews | **All PASS** (supersedes §19.1 “FIX-3 review in flight”) |
| PM4-D2-REVIEW | **Approve**; sampled-undercount documented (D2 caveat stands alongside D1/D3, §18.2) |

### 20.4 Test ledger *(brief)*

- **In-tree ctest: 13/13 pass** *(brief — the cited CTEST-INVENTORY
  artifact was not located in-tree by this sync; per-suite counts are
  therefore unverified here and deliberately not fabricated)*.
- Settings checker: **216 registered, exit 0** *(brief; count carried
  from §19.3, unchanged)*.
- No test was re-run by this docs-only sync.

### 20.5 Seed state — verified at write time

- `seed-base-10/PPSA38500_01.002.001.kpm`: **6487 newline-terminated
  lines** (3,647,294 bytes), mtime **2026-12-10 22:01:31 +01:00**
  *(verified by direct count/stat in this sync)*; `.code` mtime
  22:01:28; seed dir mtime 22:22:05, `linked-v1/` subdir touched
  22:31 (content unverified here).
- 6791 was merged + swapped manually after the wrapper-kill
  *(brief; §19.4 provenance stands)*.
- **6793 auto-merge outcome: no kpm change observed** — the kpm
  line count (6487) and mtime (22:01:31) at write time (23:25) show
  no post-6791-swap merge persisted into `seed-base-10`. This is an
  inference from count+mtime *(verified)*, not proof of whether a
  merge was attempted/quarantined; mark 6793 auto-merge **unverified**
  beyond this observation.

### 20.6 Blockers / open items

1. **Token `matched>0` pending run 6795** — scan-pop (`68d8b32f34`)
   has not yet had its first run; 6794 `matched=0` was head-of-line
   blocking pre-scan-pop. TOKEN BLOCKER-2 (RA) formally OPEN (§20.3).
2. **VIS layout** — no plausible layout in 6793/6794 regimes;
   `fb3c` dispatch absent in 6794. VIS replacement remains
   fail-closed (§19.2 stands).
3. **DEFER consumer execution** — env off; latch fixes landed
   (`3140da39a8`, DEFER3-FIX2), but runtime validation is pending
   **producer-only first** (cleared per DEFER2-FIX-REVIEW, §20.3);
   consumer enable requires that validation, not code presence.
4. **Frozen scene H-E** — label waits complete, then stall
   downstream; watchdog snapshot validity pending export-fix
   verification in 6795 (`valid=0` in 6794 was pre-`a204f761f0`).
5. **G1 not met** — actual 3D ≈0.2 FPS; 900 s gate not achieved
   (§0/§19.6.15 unchanged).

### 20.7 Ordered next gates

build9 → redeploy-all (ALL PRXs, §20.2) → **6795** (token chain
`matched>0` + producer replay + watchdog `valid` check) → flips per
evidence (**prefix first**, each on clean shadow + counters moving,
SHADOW+REPLACE together per D3 §18.6.8) → 900 s gate per
`GATE_900S.md` → four-toolchain + two reviews → G1 assessment
unchanged.

### 20.8 Contradictions / superseded §19 claims

1. **§19.4 “nothing committed; build NOT run; 79 dirty files”:
   superseded** — HEAD is now `68d8b32f34`, tree clean except
   submodule pointers *(verified)*; builds ran (§20.1).
2. **Build9 rc/PRX ambiguity (new, flagged not resolved)**: brief
   states the build4/6/7/8/9 chain reached rc=0 *and* that build9 is
   pending at write time. Recorded as: rc=0 verified-by-brief through
   build8; **build9 + PRX `6fc703f4` unverified/pending** until
   artifacts are checked (§20.1).
3. **TOKEN BLOCKER-2 (§19.1 “unresolved by design; 6792
   discriminates”): updated, not closed** — 6792 mint=0 was a stale
   PRX deploy defect, not RA evidence; 6794 `stamped=893` shows the
   RA conjunct satisfiable in practice (§20.3). Blocker stays OPEN
   pending formal re-review + 6795.
4. **DEFER2 (§19.1/§19.5 “FIX queued; replay env-off until it
   lands”): superseded in part** — DEFER2-FIX2 exists and
   producer-only replay is cleared to enable *(brief)*; consumer
   execution remains env-off pending runtime validation (§20.6.3).
5. **LIFETIME (§19.1 “FIX-3 review in flight, not closed”):
   superseded** — all LIFETIME reviews PASS *(brief, §20.3)*.
6. **Gate order (§19.5 build→…→6792→DEFER2-FIX validation→flips):
   superseded** by §20.7 (build9→redeploy-all→6795→flips prefix
   first→900 s).
7. **Seed (§19.4 “manual6791 merge running”): superseded** —
   merged+swapped; kpm verified 6487 lines @22:01:31; 6793
   auto-merge left no kpm trace (§20.5).
8. **Test ledger (§19.3 “ctest still pending”): superseded in
   part** — 13/13 ctest PASS per brief, but CTEST-INVENTORY counts
   unverified here (§20.4). Settings 216/exit 0 unchanged.
9. **VIS (§19.2 “VIS-REWORK in flight”): updated** — 6793/6794 show
   no plausible layout and no `fb3c` dispatch in 6794; fail-closed
   stands (§20.6.2).
10. **Candidate cap attribution**: brief attributes a candidate cap
    to `68d8b32f34`; verified subject/stat do not name it *(brief
    only, §20.1)* — confirm from diff/artifact before citing as landed.
11. **Carried, NOT superseded**: 6791 FPS discrepancy (§19.6.15);
    fb3c device-side corruption class + frozen scene; 900 s gate +
    gameplay/G1 still NOT achieved.


## 21. Systematic decompilation / RE workstream (2026-12-11)

A dedicated reverse-engineering workstream now runs alongside wave
integration, converting guest-code ground truth into correctness fixes
and genuine L3 implementations. It is implementation-coupled: every
finding lands as code, env-gated instrumentation, or a
rejected-with-evidence entry in the same wave. No research-only output.

### Tooling and storage
- Ghidra Headless (primary decompilation/structure recovery/call-graph
  batch analysis), radare2 (fast xref/instruction/signature sweeps),
  Capstone (scripted fingerprinting), GDB (runtime verification: the
  relinked executable runs guest CPU code natively, so guest functions
  are inspected directly where mappings permit — pattern-verified
  breakpoint sites, load-base deltas — combined with host-side
  instrumentation).
- All proprietary artifacts (flat images, Ghidra projects, decompiled
  pseudocode, RE database, gdb plans) live in persistent private
  storage outside the public repository. Public commits contain only
  independently implemented compatibility code and publication-safe
  behavioral documentation.
- Persistent private RE database: function identities, masked
  signatures, call-graph neighborhoods, inferred structures, argument
  contracts, confidence levels, verification tiers (static ->
  decompiled -> runtime-corroborated -> instrumented), and links to
  implementing commits. Seeded from PLT maps and prior trace
  attribution; RE1/RE4 findings merged idempotently.

### Version-aware identification
Functions are identified by normalized masked signatures plus
call-graph relationships and constants, never by hardcoded return
addresses alone (addresses are build-scoped hints). This is a direct
lesson of the stale-RA stamp failure (TOKEN-FIX7): two translator
generations coexist in the image, and a 24-byte prologue is shared
between different routines, so fingerprints must be masked and
neighborhood-aware. Per-VA dump<->runtime equivalence is verified by
pattern match before any address is trusted.

### Work packages (parallel, disjoint ownership; main integrates)
- RE0 tooling/images/database/GDB helpers. Complete; main-exe Ghidra
  analysis runs serialized against GPU runs.
- RE1 frame scheduling + completion signaling: reconstructed the
  RELEASE_MEM/WAIT_REG_MEM label chain (slots stride 0x40, seven
  compute pipes); stalls are producer-losing races (slot sits at
  ref-1; drifting ref per run), plus a verified host defect
  (execution-sequence releases without backing-value verification).
  Landed as LABEL-FIX1/2 (value-verified release + per-ref trace).
- RE4 enclosing routines (prefix-scan/visibility/argsgen): located
  both translator generations with masked fingerprints; contracts
  corroborate native modules and the VIS ident correction.
- FB3C-ARGS provenance: the fatal 6798 dispatch released by
  range-set drift onto an unwritten allocation interior (coherent
  segment-directory contents, no logged producer write).
- FB3C-P1/P2/P3 freshness-positive dep release for
  indirect-threads dispatches: execution-proven write-tick domain
  (bitmap-drain + fence-proven registrations only; bind-time stamps
  cannot manufacture evidence), gate-range snapshot, and a
  replay-confirmed arm with retained-record guards mirroring the
  replay pass.
- RE2 watchdog/abort callers, RE3 GPU job scheduling/deps, RE5
  AGC/descriptor/geometry/render-pass ground truth, RE6 settings /
  resolution / expensive-feature reductions for RX 580 follow in
  wave order.

### RE gates
- RE-G1 database seeded + fingerprints recorded (done).
- RE-G2 signaling chain identified + instrumented (6799 trace run).
- RE-G3 first decompile-driven correctness fix validated live
  (freshness-positive release / label verification).
- RE-G4 enclosing-routine contracts complete for all targeted L3
  modules (argsgen draw-slot writer remains runtime-watchpoint-only).

### Standing rules
- No decompiled code, dump contents, or session VAs in public commits;
  behavioral contracts and independently written code only.
- Runtime verification (GDB + host instrumentation) outranks static
  inference; disagreements are recorded as findings.
- RE findings that touch shared infrastructure (bufferCache ticks,
  dep-block gates) go through the same review + A/B env discipline as
  all other waves. Existing safeguards (evidence gates, sanity-skip
  over clamp, ring-timeout stop rule) remain in force.

## 22. Accelerated L3/L4 transition (2026-12-11, user directive)

Effort allocation: ~70% L3 engine-level HLE implementation/runtime
integration, ~20% L4 partial static graphics reconstruction
feasibility, ~5% supporting L2 GPU-operation HLE, ~5% essential
L1/shared correctness+stability. GTA VI sole target; RX 580
Polaris/GFX8 + RADV primary.

### L3 immediate implementation rules
- Activate EXISTING modules (prefix-scan, visibility, argsgen,
  meshlet, render-graph) rather than adding standalone prototypes.
- Intercept complete engine functions and interconnected rendering
  subsystems before PM4 generation; contracts via targeted Ghidra
  decompilation + runtime GDB verification + private dumps.
- Persistent native GPU resources and explicit native-pass
  dependencies; progressively eliminate guest BDA and sparse-mirror
  intermediates.
- Original-renderer stability and the 900 s gate are NOT
  prerequisites for module integration. Modules validate through
  focused differential and runtime tests independently
  (e.g. PREFIX-DIFF-TEST serial/fuzz oracle vs native simulation).

### L4 experimental workstream (isolated, reversible)
Prototype in the existing relinker + RE database: version-aware
static identification (fingerprints, never bare RAs), relink-time
redirection to independently implemented native functions,
generated ABI-compatible entry points/replacement tables, direct
native module invocation without hash recognition/token matching/
PM4 generation, graphics resource structure reconstruction,
interconnected function-group replacement, static shader/pipeline
specialization, native initialization of selected subsystems.
Start with one small well-understood function with a fully proven
calling convention, side effects, synchronization and output
contract; reuse L3 implementations. Env-gated, default OFF.
L5 / full engine reconstruction out of scope.

### Tracked architectural metrics
native engine functions executed; statically redirected calls;
PM4 packets eliminated (native_pct); guest-memory dependencies
removed; native render-pass coverage; measured GPU execution time.
Reported honestly per run; no fabrication.

## 23. OSS reference program (2026-12-11)

Targeted architectural references are investigated in parallel with the
L3/L4 workstreams; each investigation must return a concrete prototype
or seam-specific integration proposal, not a research-only report.

Priority references: UnleashedRecomp (title-specific native graphics
architecture), E9Patch (static relink-time function replacement for L4),
XenosRecomp (AOT shader workflow), Frida-gum (native interception for
contract validation). Supporting: revng (structure/ABI recovery),
Mesa RADV hang-debugging docs + RenderDoc + RGA (Polaris hang
attribution), niagara/meshoptimizer/GPUPrefixSums/ParallelSort (native
visibility, indirect generation, geometry, scan/sort algorithms),
shadPS4 + VMA (GPU infrastructure), XenonRecomp, Zelda64Recomp,
N64ModernRuntime, e9syscall.

License policy: exact license and pinned revision audited per project.
GPL-incompatible code is architectural reference only; no copied code.
Reuse only where the license is compatible with this project's
GPL-2.0 family, and only after audit. No redundant frameworks and no
second renderer: every adopted technique integrates into the existing
native_backend / relinker architecture.

### 22.1 A1/A2 milestones (priority shift, 2026-12-11)
A1: resolve the prefix-scan comparison artifact by controlled,
synchronized differential validation -- capture real A/B_pre/B_scan
inputs and native outputs synchronously (KYTY_PREFIXSCAN_CAPTURE),
replay them through an INDEPENDENT reference implementation, and
classify each captured record (native-correct / ordering-artifact /
native-wrong). The unreliable in-game shadow path is not the sole
evidence source.
A2: activate the existing native prefix-scan in actual game execution
and demonstrate replaced guest dispatches with measurable counters
(native_dispatch / PM4-elimination delta, [prefixscan-replace]
replaced>0). Guardrails stay: prestatus per-shape gate, count/geometry
validation, per-tick suppression, env-gated and reversible.
Sampling note: default shadow sampling is every 64th dispatch, so
evidence accumulates ~1 sample/run; validation runs may use an
env-controlled sampling stride (default 64 unchanged) to reach the
evidence threshold within one or two runs.

## 24. Development-acceleration milestone (2026-12-12, user directive)

Before expanding the native backend further, shorten the
build–debug–validate loop and convert existing modules into working
implementations. Architecture, checkpoints and L1–L4 design are preserved;
the 70% L3 / 20% L4 direction stands (§22). Procedures:
[DEVELOPMENT_WORKFLOW.md](DEVELOPMENT_WORKFLOW.md). Live status:
[CURRENT_STATE.md](CURRENT_STATE.md). Decisions: [DECISIONS.md](DECISIONS.md).

1. **Build/deploy acceleration:** remove the ~413-PRX link + ~413 NID-patch
   fan-out for small changes (dependency-precise incremental builds; dev
   fast path vs optimized production path); preserve ThinLTO, PGO, the
   Ubuntu/noble environment and all four production toolchains;
   transactional, hash-verified deployment that automatically prevents
   stale artifacts; clean-vs-incremental times measured before/after
   ([BUILD_ACCEL.md](BUILD_ACCEL.md), [RUN_LEDGER.md](RUN_LEDGER.md)).
2. **Isolated reproduction:** extend existing capture/replay and
   differential infrastructure (no redundant framework) into persistent
   fixtures for native/L4 calls, single dispatches, producer/consumer
   sequences, stale indirect args/resource generations, eviction/sync,
   pipeline compile/lookup, and label completion ordering. Every
   reproducible defect gets an isolated regression before another long
   game run where technically possible.
3. **Native activation:** separate evidence collection from runtime
   activation with persistent validation records bound to executable
   identity, implementation revision, input shape and device config;
   eliminate contradictory sampling/replacement conditions (PREFIX-ACT3
   pattern); test activation transitions independently. A2 completes by
   activating independently validated prefix-scan shapes (unvalidated
   branches stay on guest fallback). A3/A4 complete via matched L4-on/off
   tests, ABI/output-equivalence verification and repeatable execution —
   invocation counters alone are not correctness proof.
4. **Dependency/completion contract:** consolidate freshness/taint/dep
   mechanisms into one documented generation-aware producer/consumer
   contract shared by direct, indirect, thin, deferred and native paths:
   correct resource versions and genuine producer completion required
   (not writer recency); unavailable pipelines defer correctly — never
   skip essential ops or fabricate guest completion; proven replay/thin
   bypasses eliminated; guest synchronization semantics preserved;
   incremental refactor with regressions, no whole-renderer rewrite
   ([DEPENDENCY_CONTRACT.md](DEPENDENCY_CONTRACT.md)).
5. **Evidence/workflow automation:** persistent machine-readable run
   ledger (hashes, identity, config, cache fingerprint, counters,
   verdicts, phase timings); automatic preflight of revisions, artifacts,
   configs and env forwarding; batched experiments with controlled A/B
   for attribution; duplicate counters consolidated and superseded
   diagnostics retired after validated replacement; one authoritative
   current-state document (this plan + CURRENT_STATE.md).
6. **Subagent organization:** maximum productive concurrency without
   model/provider restrictions; unique disjoint ownership per assignment;
   immediate reassignment; offline work continues during serialized GPU
   tests; one GPU workload at a time; desktop stability is a hard bound.

**Acceptance:** measured incremental build/deploy improvement; stale
deployment automatically prevented; ≥3 blocker classes with reusable
isolated fixtures; activation-state logic independently tested; A2
demonstrated by actual guest-dispatch replacement; A3/A4 reproducible,
correctly attributed with matched controls; workflow and this plan
updated and verified. The milestone is not complete on reports alone.

## 25. Multi-language architecture and execution rules (2026-12-15, user directive)

This section fixes the project's language responsibilities and the next
implementation priorities. It does not change any runtime behaviour by
itself and does not supersede §§0-24 except where stated. Live status:
[CURRENT_STATE.md](CURRENT_STATE.md); decisions: [DECISIONS.md](DECISIONS.md);
procedures: [DEVELOPMENT_WORKFLOW.md](DEVELOPMENT_WORKFLOW.md).

### 25.1 Language responsibilities

| Language | Responsibility |
|---|---|
| C++ | Primary L1-L4 runtime: Vulkan renderer, shader recompiler, render graph, resource management, synchronization, scheduling, relinker, ABI handling |
| GLSL/SPIR-V | Native GPU kernels and graphics passes; RX 580 Polaris/GFX8 Wave64, Mesa RADV; compiled offline and embedded |
| Assembly + generated C++ wrappers | L4 redirection, guest-ABI interoperability, trampolines, register preservation, variadic handling |
| Rust | Existing launcher, package tooling, shader catalog, offline analysis preserved; runtime adoption only on independently demonstrated benefit |
| Python | Reverse engineering, code generation, differential testing, automation, benchmarking |
| Java | Ghidra-specific extensions where necessary |
| TLA+/PlusCal | Formal models of resource generations, producer-consumer dependencies, deferred execution, synchronization, completion signalling; counterexamples become executable production regression tests |
| JSON/YAML | Typed, versioned engine-function contracts generating ABI wrappers, registration records, resource declarations, shader bindings, activation records and validation fixtures, reusing the RE database and production interfaces |

No C#, Zig, Slang, ISPC or other runtime/language is introduced without a
concrete bottleneck and a comparative evaluation.

### 25.2 Classification rule

Replacement that occurs after PM4 generation/decoding (inside the
executor) is L2. Genuine L3 intercepts the enclosing engine routine
before AGC/PM4 generation. L4 is relink-time static redirection
(pre-PM4). Descriptions and claims must follow this rule.

### 25.3 Immediate implementation priorities

1. **Activate existing native implementations:** correct
   `ActivationRecord` against ACT4, persist independently validated
   evidence across runs, wire it into production, and eliminate
   duplicated prefix-scan/visibility/args-generation activation logic.
   Achieve actual native replacement, not more shadow-only code.
2. **Consolidate execution architecture:** one authoritative
   generation-aware dependency and completion contract across direct,
   indirect, thin, deferred, native and fallback paths; eliminate
   essential-operation skipping, stale-data execution and fabricated
   completion.
3. **Modularize the renderer:** incrementally extract activation,
   dependency validation, native dispatch and deferred execution from
   `renderCompute.cpp`; consolidate overlapping ownership, resource
   bookkeeping and PM4 traversal without adding managers.
4. **Advance genuine L3/L4 interception:** complete the matched L4
   control matrix, resolve outstanding ABI defects, resume targeted RE,
   merge outstanding RE findings, and introduce contract-driven function
   replacement before PM4 generation.
5. **Eliminate development bottlenecks:** extend isolated capture/replay
   and regression fixtures, preserve fast incremental builds and
   transactional deployment, improve pipeline precooking, repair evidence
   accounting, prevent repeated nondeterministic runs that add no
   information, and address storage pressure safely before further long
   runs.

### 25.4 Execution rules

- Keep the 70% L3 / 20% L4 / 5% L2 / 5% L1-shared allocation, with GTA VI
  the sole compatibility target (as in §22).
- Maximize productive subagent concurrency without model/provider
  restrictions, recycle slots continuously, enforce disjoint ownership.
- Preserve: frozen renderer as reference/fallback, the optimized build
  environment, four-toolchain portability, offline-only Windows
  validation, licensing compliance, desktop stability, and private
  proprietary evidence.
- Maintain one authoritative roadmap and persistent checkpoints; reuse
  verified work; retire superseded mechanisms; avoid research-only or
  prototype-only cycles.
- Measure progress through actual native execution, eliminated
  translation work, correct advancing scene frames, input
  responsiveness and actual rendered FPS; continue toward stable
  player-controlled gameplay at >=3 actual FPS for 900 s with smaller
  independently verifiable milestones along the way. Architectural
  refactoring or language experimentation is never a substitute for
  gameplay progress.
