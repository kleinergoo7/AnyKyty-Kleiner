# AnyKyty — Experimental RAGE-native graphics backend (authoritative master plan)

**Status:** approved and active
**Date:** 2026-12-09
**Branch:** `experimental/native-backend-backend`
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

