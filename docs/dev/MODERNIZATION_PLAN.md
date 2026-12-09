> **Superseded (2026-12-09).** This roadmap is frozen as reference. The
> authoritative development plan is now `docs/dev/RAGE_NATIVE_BACKEND_PLAN.md`
> on branch `experimental/rage-native-backend`. Frozen copy:
> `docs/dev/frozen/MODERNIZATION_PLAN_v3.1.md` at checkpoint
> `559b861423` / tag `checkpoint/original-renderer-frozen-2026-12-09`.

# AnyKyty modernization plan — Phase 0–8

**Status:** approved and active  
**Date:** 2026-12-08  
**Baseline:** `anykyty-v0.3.0` at `9485e885735c268ec39d8b0cc016302311d556a2` (PR #2, open, mergeable)  
**Implementation branch:** `modernization/m3-m4`  
**Scope:** complete Phase 0–8 only. **Do not begin M5 or M6.**


> **Performance claim correction (2026-12-09).** The 15–30 FPS figures in this
> plan and in the performance baseline are **loading-screen, presentation and
> early-frame throughput**. They are **not gameplay FPS**. The reachable 3D
> scene renders at approximately **0.2 actual rendered FPS**, and
> player-controlled gameplay has not been demonstrated. No section may present
> loading-screen or presentation cadence as gameplay performance. Gameplay
> acceptance is frames of player-controlled 3D scene per second, measured with
> input evidence, screenshots and a frame profile.

This is the authoritative roadmap for the modernization work. Update it after every
implementation batch, including the progress checklist, checkpoint table and
revision history.

## Revision history

| Revision | Date | Change |
|---|---|---|
| 1.0 | 2026-12-08 | Initial approved Phase 0–8 plan. Windows validation restricted to offline compilation/static checks; native runtime testing Linux-only. |
| 1.1 | 2026-12-08 | Plan saved as the authoritative roadmap; progress checklist and checkpoint table added. |
| 1.2 | 2026-12-08 | Phase 0 documentation and milestone index completed. Four-toolchain matrix scaffold added; full win-gcc runtime configure blocked by the Fedora MinGW SEH/System-V check and will be validated through component/static builds. |
| 1.4 | 2026-12-08 | Phase 0–4/7 batches committed: M2 capture b3377fea9c, ABI ab746e02dd, videoout 76facb6858; documentation 20abef19f5, 5c0fa12c28, e32c21432d, 8e58166276, cd5dcf48b0. M4a remains blocked; M4b unit/infrastructure verified. |
| 1.5 | 2026-12-08 | Phase 8 execution plan: complete Windows GCC with priority on a maintainable non-LTO build; branch-exact Linux runtime packaging via the existing launcher/relinker/FPKG paths; semantic runaway-loop work; real loading/start-menu/window/compositor validation; M3 host validation; final four-build/regression/FPS/reviews. |
| 1.6 | 2026-12-08 | Windows GCC non-LTO full build passes; branch-exact Linux runtime staged/deployed; EXECZ helper-lane fix plus a direct regression; mirror probe headroom fixed; host M3 9/13; real windowed runtime screenshots captured. The async-off 15-minute M1 attempt failed at 480 s with an amdgpu ring timeout after compiling `0d33b277`. |
| 1.7 | 2026-12-08 | Review fixes: recorded the 480 s ring timeout and the failed M1 gate, added direct EXECZ/EXECNZ `EmitConditionRef` regressions, diagnosed the `mirror_windows` capacity fixture, made `matrix.sh win-gcc` reproduce the non-LTO build, corrected per-build revisions and the stale status statements, and recorded the post-fix M3 log. |
| 1.8 | 2026-12-08 | Revised Phase 8 execution order: M4b pipeline infrastructure first; then M4a loop semantics/GPU-timeout work; then M3 mirror validation; then graphical correctness; then M1 with fresh configuration-matched caches; then the final four-toolchain/regression/review gate. M5 and M6 remain out of scope. |
| 1.9 | 2026-12-08 | M4b demand/recipe and persistent-binary/cache work landed; M4a guard diagnostics and bounded-loop ISA/count-producer analysis landed; M3 host 13/13 closed; guarded FSR window upscale landed and the VideoOut group hypothesis was ruled out; M1 remains blocked by the unguarded device loss/producer-capture gap; final four-build and review gate started. |
| 1.10 | 2026-12-08 | Final one-revision build pass at `fe0dfcc96e1b`: Linux Clang, Linux GCC and win-gcc are full 413-PRX builds; win-llvm is a DLL/host build with 18 PRX (6 PE static incl. the rebuilt `kyty_gpu.prx`), not the 413 guest set. Regressions 34/34 and M3 13/13 (11 pass, 2 skips); M1 and the graphics FSR proof remain open. |
| 2.0 | 2026-12-08 | Capture-first Phase 8 order: targeted/out-of-band capture and producer-consumer tracking first; then shader count-producer/cost/synchronization analysis; then M4b demand-handoff robustness; then graphics loading-path/FSR capture and source fix; then full Windows LLVM-MinGW guest-library build; then fresh-cache unguarded M1 and the final same-revision four-build/regression/review gate. M3 remains closed; M5/M6 out of scope. |
| 2.1 | 2026-12-09 | Capture-first implementation at `aab62aaa24`: targeted ranges/out-of-band triggers/producer-consumer/front-end records, periodic and pure-sampler snapshots; M4b demand liveness+vanished-job test; per-frame FSR window lifecycle; four full 413-PRX builds at one revision (Linux Clang/GCC, win-gcc, win-llvm full guest). Fresh unguarded M1 still fails at 588 s with a ring timeout; count-image bytes remain GPU-local/uncaptured. |
| 2.2 | 2026-12-09 | Post-review execution: renderer-owned async GPU readback first, then count-image/sharder correctness and loading/FSR capture, pipeline reliability (`StartupJobsYieldToTheTitle`, warm-store RADV SIGSEGV), fresh unguarded 900 s M1, four-build/regression/review final gate. Preserve `aab62aaa24`; no M5/M6. |
| 2.3 | 2026-12-09 | Safe checkpoint after post-review execution: renderer-owned GPU readback, runtime count-word proof and producer-range validation, loading diagnostics, startup-yield/SIGSEGV fixes, 907 s M1 with no device loss but blocked FPS from fresh-cache recipe loss; manifest/binary seed WIP preserved separately. No final four-build/review at this checkpoint; no M5/M6. |
| 3.0 | 2026-12-09 | Performance/gameplay pivot: target 3-5 actual rendered FPS. Priority order is pipeline infrastructure (seed/recipe/binary/async/demand), gameplay progression (unknown PM4, 193 s loss), rendering correctness (count image, loading art), measured profiling, GPU optimization, reversible graphics reductions, profiling-driven M5 memory work, isolated M6 Rust prototypes, then four-build/regression/two-review final gate. Cold 666 s compilation evidence is preserved as valid cold-cache data; benchmark states are cold/warm/steady-state. |
| 3.1 | 2026-12-09 | Performance-claim correction and mirror checkpoint: 15-30 FPS is loading/presentation/early-frame throughput, not gameplay; reachable 3D scene is ~0.2 actual FPS. Mirror repack livelock fixed (input38: no mirror refusal, ring at ~240 s). Original renderer frozen after this checkpoint; RAGE-native backend becomes primary. |

| 1.3 | 2026-12-08 | Phase 5 inventory: Linux GCC and both Windows relinker components build; Windows PE static checks pass. Linux Clang must build in the Ubuntu noble rootfs (host Fedora clang lacks libc++ headers). M4a first batch reverted: upstream has no common ancestor and its diff removes local features; targeted model port required. |

## 1. Goal and constraints

### Goal

Continue AnyKyty development from the verified v0.3.0 baseline through Phase 0–8:
correct the milestone record, complete essential M2 acceptance, integrate the
modern shader model (M4a), complete M3 validation, consolidate the System V
variadic ABI, establish exactly four compiler toolchains, integrate M4b precook
and pipeline binaries, fix loading/sizing rendering defects, and finish with
four-toolchain builds, regression tests, controlled runtime validation, honest
FPS reporting and two independent reviews.

### Hard constraints

- Preserve `pristine`, the M1 checkpoint and existing release functionality.
- Preserve direct FPKG streaming, the launcher, existing Rust tooling, the
  ImGui overlay, optimized build infrastructure, licensing boundaries and
  desktop stability.
- Do not modify the host system.
- Do not introduce Rust into runtime components.
- No arbitrary loop caps, skipped dispatches or fabricated results as
  correctness fixes.
- No Windows execution through Wine, Proton, Winelib, virtual machines or any
  compatibility layer.
- Windows validation is **compilation-verified and statically validated only**.
- Native runtime tests are **Linux-only** in this plan. Native Windows runtime
  validation is deferred to future manual testing.
- Private game-derived captures, screenshots, logs and caches stay outside Git.
- Stop after Phase 8. Do not start M5 or M6.

## 2. Baseline and preservation points

| Ref | Commit | Purpose |
|---|---|---|
| `anykyty-v0.3.0` / `origin/anykyty-v0.3.0` | `9485e88573` | Verified v0.3.0 starting point and open PR #2 |
| `origin/m2-capture-replay` | `37ab98e2d8` | Pushed M2 plus Windows quickstart |
| `origin/m1-correctness` / `m1-checkpoint-7724b45f6a` | `7724b45f6a` | M1 checkpoint |
| `origin/pristine` | `c3527df7f6` | Pre-M1 baseline |
| `main` | `658856322a` | Independent line |

Checkpoint tags and published refs are immutable. The work happens on
`modernization/m3-m4` with per-subsystem worktrees/branches merged only after
their gates pass.

## 3. Dependencies and prerequisites

| Dependency | Requirement | State |
|---|---|---|
| Upstream modern shader model | `simnJS/AnyPS5` `AnyKyty` source, pinned commit/vendor tarball | Fetched at `e5477b82bfc7`; controlled donor IR port merged (`ab6e13b`, merge `9e03a0e`); donor has no runaway-loop model |
| LLVM-MinGW | Pinned UCRT toolchain under `LLVM_MINGW_ROOT` | Not present in the host PATH; build userspace must provide or block |
| GCC MinGW-w64 | `x86_64-w64-mingw32-g++`, GNU ld, binutils | Present on the host |
| Linux Clang/LLD/libc++ | Existing production toolchain | Present |
| Linux GCC/GNU ld/libstdc++ | Portability toolchain | Present |
| Linux runtime hardware | RX 580 / RADV Polaris reference | Available |
| NVIDIA/Intel runtime hardware | Feature-gated paths | Not assumed; label unvalidated without hardware |
| Windows runtime | **Not required** | Deferred; no Wine/VM/Winelib execution |
| Licensing | GPL-2.0-only compatibility; KI-21/KI-22 remain blockers | Preserve notices; no GPL-3/MPL/Apache linkage additions |
| Private evidence | Live captures and screenshots outside Git | Required |

## 4. Milestone map

| Milestone | Intended outcome |
|---|---|
| M1 | APR, shader correctness, synchronization, regression testing |
| M1a (this plan) | Record M1’s three fixes as implemented and unit-verified; runtime acceptance outstanding |
| M2 | GPU capture/replay and shader differential testing |
| M4a | Modern upstream shader execution model and runaway-loop correctness |
| M3 | Polaris/GFX8 validation: Wave32/Wave64, EXEC, LDS, atomics, barriers, descriptors, DCC, sparse/PRT, pipeline compatibility |
| Phase 4 | System V variadic ABI consolidation |
| Phase 5 | Four-toolchain portability |
| M4b | Precooking, asynchronous compilation, persistent pipeline binaries |
| Phase 7 | Loading corruption, start-menu sizing, window/viewport/aspect/swapchain/resolution |
| Phase 8 | Final builds, regression tests, runtime validation, FPS, two independent reviews |

M4a is inserted as the dependency that unblocks the M1 runtime gate. The M4b
phase number and M3 order are intentionally dependency-aware, not a restatement
of the earlier proposal order.

The Phase 8 execution order is **M4b → M4a → M3 → graphical correctness → M1
runtime acceptance → final validation**. This order overrides the older
dependency wording; phase numbers in the checklist are retained, but work is not
started in numeric order. M4b comes first because the observed startup
`generic-not-prepared:no-recipe` stalls and unbounded pipeline preparation
block a meaningful M1 run more directly than the remaining pixel-loop work.

## 5. Subsystem ownership

| Owner | Scope |
|---|---|
| `milestone-scribe` | `docs/dev/MILESTONES.md`, this plan, M1/M2 status, test counts, provenance, dated evidence |
| `repo-baseline` | Baseline verification, branches, checkpoint tags, private-data audit |
| `m2-capture-format` | `FrameCapture`/`FrameRecorder`: sparse-bind, device identity, indirect inputs |
| `m2-remap-memory` | Guest remap detection, snapshots/deltas, stale-memory prevention |
| `m2-replay-determinism` | Replay strictness, reference outputs, capture filter, differential |
| `m2-evidence` | M2 tests, private capture evidence, CI wiring |
| `m4a-vendor` | Upstream vendor/pin and conflict map |
| `m4a-shader-frontend` | Shader frontend/IR/SPIR-V and target profile |
| `m4a-runtime-state` | Runtime descriptors, resource plan, wave/float state |
| `m4a-loop-safety` | Uniform guards, empty-walk bounds, pointer/range validation, cycle detection |
| `m3-wave-exec` | Wave32/64, EXEC, WQM, subgroup, descriptors |
| `m3-lds-atomics` | LDS, atomics, barriers, divergence, last-lane |
| `m3-dcc-sparse` | DCC, sparse/PRT, host imports, mirror validation |
| `m3-pipeline` | GPL/monolithic fallback, pipeline binaries, dynamic offsets |
| `abi-sysv` | System V variadic ABI, register capture, shared C++ handling, generated LLVM-MinGW wrappers |
| `toolchain-linux` | Linux Clang and GCC matrices |
| `toolchain-windows` | LLVM-MinGW and GCC MinGW-w64 compilation/static matrices |
| `m4b-precook` | Precook, async compilation, pipeline binaries, cache invalidation |
| `window-sizing` | Independent window dimensions, viewport, aspect, swapchain extent |
| `render-presentation` | Loading corruption, presentation, internal/output resolution |
| `runtime-qa` | Linux runtime validation, FPS measurement, evidence |
| `review-a` | Independent correctness/runtime/shader review |
| `review-b` | Independent ABI/toolchain/packaging/licensing review |

Merge-hotspot rule: one owner per hotspot per batch. No concurrent edits to
`FrameCapture`, `guestMirror`, shader recompiler, pipeline/precook,
`KytyShim/tests/CMakeLists.txt`, `DisplayWindow`, or CMake toolchains.

## 6. Phase 0 — Baseline, M1 record and documentation repair

**Owners:** `repo-baseline`, `milestone-scribe`

### Tasks

- Verify the v0.3.0 baseline and preserve refs.
- Record M1’s three fixes:
  - `bd2fbb8e58` APR compact write-address completion;
  - `c0828d3a7f` cached-read-view mirror refresh;
  - `75bba53518` quad live-lane correctness.
- Mark them **implemented + unit-verified**, runtime acceptance outstanding.
- Correct the M2 test count: 6 capture/replay + 17 shader/recompiler in the M2
  log; 11 APR tests are separate. Combined distinct coverage is 11 APR + 6
  capture/replay + 17 shader/recompiler.
- Record upstream provenance accurately: the three adapted commits are locally
  traceable; the other upstream hashes are not present in local history and
  require donor-ref verification.
- Create `docs/dev/MILESTONES.md` as the single authoritative index.
- Correct stale `docs/STATUS.md`, `docs/KNOWN_ISSUES.md`, `gta6/KNOWN_ISSUES.md`,
  and `gta6/VERIFICATION.md` wording, especially KI-23 and the 413 s clean-run
  failure.
- Add dated notes to M1/M2 research documents.

### Acceptance

- Documentation diff only; no code behavior change.
- Test counts and evidence links match committed files.
- Implemented / unit-verified / runtime-validated states are explicit.
- M4a dependency and M1 scope decision are recorded.

## 7. Phase 1 — Essential M2 acceptance

**Owners:** `m2-capture-format`, `m2-remap-memory`, `m2-replay-determinism`, `m2-evidence`

### Tasks

- Emit real `SparseBind` records from the guest-mirror binder: resource kind
  (guest range for that seam), address range, page size, binding/backing id,
  run offset, queue family, bind/unbind, with `RendererObserved` set.
- Write accurate device identity in `capture.json`: vendor/device IDs, driver
  version/ID, pipeline-cache UUID, capability descriptor.
- Make memory capture remap-safe: group-tag Range/snapshot chunks, snapshot
  after a real range change, write the boundary only after a successful
  snapshot, and never replay stale memory silently. Strict replay restores
  every increasing group-tagged boundary and clears each group's extents;
  untagged, duplicate, non-increasing and multi-boundary-untagged captures are
  refused.
- Capture indirect dispatch/draw inputs and their replay state (indexed draw
  arguments are five dwords).
- Complete deterministic same-device replay and reference-output comparison,
  including manifest-hash enforcement.
- Add explicit reference-output fields/paths; keep synthetic and real-frame
  comparison paths distinct.
- Add unit tests: sparse-bind round-trip, device identity, remap boundary,
  indirect inputs, reference comparison, v1/v2/v3/v4 compatibility.
- Keep GFXReconstruct/RenderDoc optional, never a blocker.
- Keep live captures private.

### Acceptance

- Unit/host round-trip passes.
- A remap is recorded with a group-tagged Range/snapshot and an explicit
  boundary; strict replay restores every increasing tagged boundary group and
  clears each group's extents so zero pages do not retain stale bytes. The
  synthetic two-boundary `kyty_shim_remap_replay` gate passes.
  `memory_complete:false`, untagged/duplicate/non-increasing boundaries and
  untagged multi-remap captures are refused. A live title remap remains
  outstanding.
- Strict replay is deterministic and reference-output comparison detects a
  changed output or a missing/mismatched manifest reference.
- No stale-memory replay; private-data audit clean.
- The committed evidence accurately describes what is synthetic and what is
  live.

## 8. Phase 2 — M4a modern shader model and runaway-loop correctness

**Owners:** `m4a-vendor`, `m4a-shader-frontend`, `m4a-runtime-state`, `m4a-loop-safety`

### Tasks

- Vendor/pin the modern upstream AnyKyty shader model (`AnyKyty` `e5477b82bfc7`
  or a user-provided equivalent). Record the exact donor revision.
- Port the model in a controlled branch; preserve the old path only as a
  temporary differential fallback.
- Implement correct uniform guards, empty-walk bounds, pointer/range validation
  and cycle detection.
- Do not use arbitrary per-lane caps, skipped dispatches, truncated results or
  fabricated output as correctness fixes.
- Use M2 differential and reference comparisons for every change.
- Reattempt the M1 runtime acceptance gate: 15-minute run, no guest watchdog or
  ring reset, no truncated-compute SIGSEGV, no unrelated MCE.

### Acceptance

- Shader unit tests and M2 differential pass.
- M1 runtime gate passes, or the exact residual failure is recorded honestly.
- No semantic truncation or skipped work is presented as a fix.
- Shader-store stamp is recorded; caches built before the freeze are invalid.

## 9. Phase 3 — M3 independent validation

**Owners:** `m3-wave-exec`, `m3-lds-atomics`, `m3-dcc-sparse`, `m3-pipeline`

### Tasks

- Wave32/Wave64, EXEC, WQM, subgroup and descriptor validation on RX 580/RADV.
- Live `KYTY_WAVE_SPLIT_CHECK` A/B where applicable.
- LDS, atomics, barriers, divergence, last-lane and descriptor-table cases.
- DCC A/B: baseline vs `RADV_DEBUG=nodcc`, mipmapped zero-allocated images,
  aliased/migrated resources, SDMA copies.
- Sparse/PRT stress: ≤4 GiB buffers, 64K binds, unbound SMEM behavior, parallel
  jobs, dmesg VM faults, another Vulkan app.
- Monolithic/GPL fallback, pipeline-binary reload, dynamic offsets.
- Preserve capability-gated AMD/NVIDIA/Intel support. Label unavailable
  hardware paths as unvalidated; do not infer cross-vendor runtime results.

### Acceptance

- Per-item A/B evidence recorded.
- No new GPU resets/VM faults/device losses.
- Cross-vendor claims match available hardware evidence.
- M3 status table completed.

## 10. Phase 4 — System V variadic ABI consolidation

**Owner:** `abi-sysv`

### Tasks

- Audit the existing variadic ABI and preserve adequate mechanisms.
- Minimal assembly register capture for the System V variadic path.
- Shared C++ argument classification/handling used by native and generated
  wrappers.
- Generated guest-entry wrappers for LLVM-MinGW.
- Native ABI regression tests on Linux.
- Compile Windows ABI regression tests; **do not execute them**.
- Windows static checks: generated assembly, calling-convention classification,
  PE imports/exports, runtime dependencies, unwind metadata, LTO compatibility.

### Acceptance

- Linux ABI runtime tests pass.
- Windows ABI tests compile and pass assembly/PE/unwind/static validation.
- No Windows execution under any compatibility layer.

## 11. Phase 5 — Four-toolchain portability

**Owners:** `toolchain-linux`, `toolchain-windows`, `build-matrix`

### Exact four configurations

1. Linux x86-64: Clang/LLD/libc++ — production, native tests.
2. Linux x86-64: GCC/GNU ld/libstdc++ — portability, native tests.
3. Windows x86-64: LLVM-MinGW/LLD/libc++ — compilation-verified/static only.
4. Windows x86-64: GCC MinGW-w64/GNU ld/libstdc++ — compilation-verified/static only.

### Requirements

- Release, O3, `x86-64-v3`, generic tuning.
- Compiler-appropriate LTO.
- Separate debug symbols.
- Preserve PGO infrastructure.
- LLVM remains the production toolchain; GCC is portability validation.
- Windows validation: compilation, linking, PE imports/exports, runtime
  dependency closure, generated assembly, System V calling conventions, unwind
  metadata, LTO compatibility, packaging.
- Compile Windows ABI regression tests; do not execute them.
- Do not modify the host; use the existing Ubuntu build userspace or report a
  missing-toolchain blocker.

### Acceptance

- Four builds produced.
- Linux builds pass native tests.
- Windows builds pass compilation/static gates only.
- No Linux/Windows regression; cache/stamp compatibility documented.

## 12. Phase 6 — M4b precook, async compilation and pipeline binaries

**Owner:** `m4b-precook`

### Tasks

- Integrate modern precooking after the shader model and toolchain stamps are
  frozen.
- Use `tools/precache`, `tools/graphics-precache`, `cache_store.py`,
  `kyty_precache`, `kyty_precook_audit.py`, `startup_gate.py`.
- Implement/invalidate device-compatible persistent pipeline binaries.
- Verify zero compilation after guest entry; measure cold/warm startup.
- Preserve async-compilation fallback.
- Invalidate all incompatible caches.

### Acceptance

- Zero-compile audit passes (`KYTY_PIPELINE_COMPILE_AUDIT=1`,
  `KYTY_SHADER_VARIANT_LOG=1`, `--require-zero`).
- Cache invalidation tests pass.
- Essential shader execution remains correct under M1/M2/M4a tests.
- No stale cache is loaded silently.

## 13. Phase 7 — Window, viewport and loading-corruption fixes

**Owners:** `window-sizing` (early), `render-presentation` (later)

### Tasks

- Fix independent window-sizing bugs early when they obstruct testing.
- Start-menu sizing and window dimensions.
- Viewport, aspect ratio and letterbox/crop behavior.
- Swapchain extent/format/transform and resize handling.
- Internal/output resolution propagation and scaling.
- Resolve graphical corruption during loading; capture before/after evidence.
- Preserve desktop stability and windowed behavior.

### Acceptance

- Window geometry/size and viewport/aspect tests pass.
- No swapchain/device-loss regression.
- Loading screenshots/evidence show the corrected behavior.
- Remaining corruption tied to M4a/M4b is documented, not hidden.

## 14. Phase 8 — Final validation and independent reviews

**Owners:** `runtime-qa`, `review-a`, `review-b`, `milestone-scribe`

### Tasks

- Four-toolchain final builds.
- Full regression tests; Linux native runtime validation.
- Controlled runtime validation with rendered-FPS vs presentation-FPS separated.
- Windows artifacts: compilation-verified and statically validated only.
- Private evidence captured outside Git; text evidence committed.
- Two independent comprehensive reviews with disjoint focus:
  - correctness/runtime/shader/model;
  - ABI/toolchains/packaging/licensing.
- Update this plan and `docs/dev/MILESTONES.md`; final checkpoint.

### Acceptance

- Four builds and their test/static gates recorded.
- Linux runtime validation and honest FPS measurement recorded.
- Windows runtime explicitly deferred; no execution claim.
- Both reviews completed; findings resolved or recorded as blockers.
- No M5/M6 work started.

## 15. Checkpoints and push policy

Every verified batch is committed and pushed to `modernization/m3-m4` (or a
verified per-subsystem branch merged into it). Checkpoints:

| Checkpoint | Scope | State |
|---|---|---|
| `modernization-baseline` | Baseline verification and Phase 0 docs | Complete (`112f2c2`, `7ca2c6a`, `b1ea427`) |
| `m2-acceptance` | Phase 1 capture/replay acceptance | Host gate complete (`b3377fe`, `5b08aede`; evidence `20abef1`, `M2_VALIDATION.md`); live title frame and live remap replay pending M4a |
| `window-sizing` | Early Phase 7 independent sizing fixes | Code/unit verified (`76facb6`, `5b08aede`); runtime pending |
| `abi-sysv` | Phase 4 ABI consolidation | Complete native/static (`ab746e0`, `5b08aede`; `scripts/ci/windows-abi-static.sh`) |
| `capture-infra` | Phase 8 capture enablement | Implemented: ranges, timer/present/submit triggers, producer/consumer and front-end records, durable periodic and pure-sampler snapshots (`aab62aaa24`). GPU-local images remain unreadable by host backing; residual documented |
| `m4a-shader` | Phase 2 modern shader model and loop correctness | Runtime diagnostic proved stale `0xffff0000` (bound 65535); producer-range validation skips invalid data, valid loops unchanged. M1 now runs 907 s with no device loss, but ~666 s of compute-sync pipeline stalls leave ~0 FPS per acceptance |
| `m3-validation` | Phase 3 independent validation | **Closed on host: 11 passed / 2 hardware skips / 0 failed**; both mirror tests pass |
| `toolchains` | Phase 5 four-toolchain matrix | `aab62aaa24`: **four full 413/413 PRX sets** (Linux Clang, Linux GCC, win-gcc, win-llvm full guest); 827 COFF static checks each, 0 failed. Outer ThinLTO/PGO preserved; Kyty subproject ThinLTO is OFF only because LLD cannot pre-link COFF with `lld -r` |
| `m4b-precook` | Phase 6 precook/pipeline binaries | Demand/recipe/store isolation/persistent binaries landed; warm run restored 905 pipelines/0 manifest builds but hit a RADV SIGSEGV at ~200 s; **demand handoff/vanished-job liveness tests pending** |
| `window-presentation` | Phase 7 loading/presentation fixes | Guarded FSR/VideoOut tests landed; **loading-path/FSR capture and source fix pending**; no stretch |
| `final-validation` | Phase 8 builds/tests/runtime/reviews | Safe checkpoint `d31b2fc9ee`: readback/count/loading verified, M1 907 s no device loss but 666 s foreground compile stalls (fresh-cache recipe loss); loading-art source and final four-build/reviews pending |

Checkpoint rules:

- Push only after the batch gate.
- Do not force-push published v0.3.0/M1/M2 refs.
- Keep the plan updated in the same checkpoint.
- No private game data in Git.

## 16. Progress checklist

- [x] Phase 0 — baseline verified, M1 record corrected, docs/milestone index updated
- [~] Phase 1 — M2 sparse-bind, device identity, group-tagged remap snapshots, multi-boundary strict replay, indirect inputs and enforced reference comparisons implemented; host 2-frame strict replay, differential and synthetic two-boundary remap replay pass; live title frame and live remap pending M4a
- [~] Phase 2 — bounded 16-bit guest-count loops identified; count-image producer/cost/synchronization capture and semantic decision pending
- [x] Phase 3 — M3 host validation: 11 passed / 2 hardware skips / 0 failed; mirror capacity/relocation fixed
- [x] Phase 4 — System V ABI consolidated; native Linux tests pass; `windows-abi-static.sh` compiles both Windows ABIs and checks static/assembly/unwind/PE metadata (no execution)
- [x] Phase 5 — `aab62aaa24`: four full 413/413 PRX sets (Linux Clang, Linux GCC, win-gcc, win-llvm full guest); 827 Windows COFF static checks each, 0 failed; ThinLTO/Kyty PGO preserved; debug-symbol packaging pending
- [~] Phase 6 — M4b demand/recipe/store/persistence landed; demand-handoff/vanished-job/queue liveness and warm-run SIGSEGV test pending
- [~] Phase 7 — loading path/FSR registers uncaptured; guarded FSR window and VideoOut group tests landed; quarter-screen source fix and stale-FSR lifecycle pending
- [~] Phase 8 — capture-first execution: targeted capture, shader producer decision, M4b liveness, graphics source fix, full win-llvm guest build, fresh unguarded M1, four-build/regression/two-review gate
- [ ] Post-Phase 8 — stop; do not begin M5 or M6

## 16a. Batch log

### 2026-12-08 — baseline, docs and toolchain inventory

- `modernization/m3-m4` created from `9485e88573`; plan and Phase 0 docs pushed.
- M1/M2 status corrected; `docs/dev/MILESTONES.md` is the authoritative index.
- Four-toolchain matrix scaffold added (`scripts/ci/matrix.sh`, `docs/dev/TOOLCHAINS.md`).
- Linux GCC relinker built: `<data-disk>/anykyty-builds/linux-gcc/core/relinker/relinker`.
- LLVM-MinGW relinker built: `<data-disk>/anykyty-builds/win-llvm/core/relinker/relinker.exe`;
  PE imports/exports static checks pass. Imports `libc++.dll` and UCRT API sets.
- GCC MinGW-w64 relinker built with `ANYPS5_RELINKER_ONLY=ON`:
  `<data-disk>/anykyty-builds/win-gcc-relinker/core/relinker/relinker.exe`;
  PE imports/exports static checks pass. Imports `KERNEL32.dll`, `msvcrt.dll`,
  `libwinpthread-1.dll`.
- Full `win-gcc` guest-library configure is blocked by the Fedora MinGW
  `[[gnu::sysv_abi]]`/SEH assembler check; GCC remains a component/static
  portability toolchain in this environment, not a full guest-runtime claim.
- Linux Clang host configure cannot find libc++ headers; the production
  `linux-clang` build must run inside the Ubuntu noble rootfs (where Clang
  20.1.2 and `/usr/include/c++/v1` are present).
- M4a donor fetched at `e5477b82bfc7`; no common ancestor. The upstream diff is
  bidirectional and would delete local mesh-fallback, wave32, segmented-mirror
  and descriptor hardening. A wholesale apply was rejected. The first
  debug-loop-knob removal batch was reverted to preserve existing diagnostic
  behavior; M4a remains blocked on a targeted modern-model port.

### 2026-12-08 — review fixes (capture format 4, remap groups, matrix evidence)

- Source revision `5b08aede`: `capture: make remap snapshots and indirect inputs safe; videoout: match native resolution metadata`.
- Calls format bumped to **4**; v3 remains readable but its `values[26..28]` are not interpreted as indirect fields.
- Snapshot chunks are group-tagged; replay restores one group, refuses `memory_complete:false` and more than one non-strict remap, and strict replay still refuses any remap.
- Sparse-bind hook queued off the binder thread; guest-mirror records carry resource/binding id and offset.
- Indirect draw source range and five-dword indexed form; reference hashes parsed and enforced; unequal/missing references fail.
- `scripts/ci/windows-abi-static.sh` and `matrix.sh abi-static` provide reproducible Windows ABI compile/static evidence.
- Four relinker components rebuilt at `5b08aede`; hashes and the Linux GCC DWARF explanation are in `docs/dev/TOOLCHAIN_EVIDENCE.md`.
- M3 baseline rerun with an explicit 13-test list: 8 passed, 2 chroot mirror failures, 3 skipped.
- Full validation results: `docs/dev/REGRESSION_EVIDENCE.md`.

## 16b. Current batch state

- Phase 0: complete; `docs/dev/MILESTONES.md` and the corrected status docs are the current record.
- Phase 1: M2 sparse-bind, device identity, group-tagged remap snapshots, indirect inputs and enforced reference outputs are implemented (format 4). Host `kyty_shim_frame_capture_round_trip` passes with 2/2 frames pixel-identical on Mesa 26.2.8; the differential, capture-record and synthetic two-boundary strict replay gates pass. Live GTA capture and a live remap remain blocked/outstanding (`docs/dev/M2_VALIDATION.md`).
- Phase 2: M4a guard diagnostics and ISA analysis show the known pixel loops are bounded guest-count loops, not an EXEC/WQM mask bug; the producer clamps both 16-bit halves of the z=0 plane range to <=11. Targeted capture and a pure sampler are implemented, but the count image is GPU-local: host backing reads zero, renderer readback is illegal on GPU/CP and faults from a helper thread, and external `/proc` reads are blocked by Yama. The fresh unguarded M1 run failed at 588 s. The BLAS `offset:108` claim is withdrawn (`docs/dev/M4A_LOOP_SEMANTICS.md`).
- Phase 4: System V ABI consolidation implemented and native-unit-verified; `scripts/ci/windows-abi-static.sh` compiles both Windows ABIs and checks static/assembly/unwind/PE metadata, without execution.
- Phase 5: the one-revision build pass at `aab62aaa24` produced **four full 413/413 PRX sets**: Linux Clang, Linux GCC, win-gcc non-LTO and win-llvm full guest (`ANYPS5_KYTY_DLL=OFF`). Each Windows tree passes 827 COFF static checks / 0 failures. Outer ThinLTO and Kyty PGO are preserved; Kyty subproject ThinLTO is OFF only because LLD cannot pre-link COFF with `lld -r`. Separate debug-symbol packaging remains outstanding (`docs/dev/TOOLCHAIN_EVIDENCE.md`, `docs/dev/WIN_GCC_EVIDENCE.md`).
- Phase 7: window sizing/aspect is verified; the loading art is a deliberately half-resolution frontend (1920x1080 texture drawn as a 960x540 quad into a 1920x1080 target). A guarded PS5 FSR window upscale is implemented and tested; the VideoOut per-group extent hypothesis is disproven by audit and a regression test. The remaining proof gap is the out-of-band loading command buffer/FSR trace (`docs/dev/RUNTIME_DEPLOYMENT.md`).
- Phase 3: M3 is closed on the host: the corrected capacity/relocation fixture gives **11 passed, 2 hardware skips, 0 failed**; `mirror_windows`, `_checked` and the segmented-mirror sparse import pass; `PageManager`'s fatal assertion is restored unchanged (`docs/dev/M3_HOST_VALIDATION.md`).
- Phase 6: M4b demand promotion, recipe/manifest serving, translation-option store isolation and driver-cache persistence landed. A warm run restores 1632 modules/905 pipelines and 0 manifest builds, but it ended with a RADV driver-thread SIGSEGV at ~200 s; the 0-compile claim is manifest-only. The cold/abrupt-kill `.unclean` issue is a harness save-grace problem, now mitigated by a 180 s kill-after.
- Phase 8 final build/runtime matrix: the one-revision gate is `aab62aaa24` (four full 413/413 guest builds); regressions are 32/32 and M3 11/2/0. M1 remains **failed** (fresh unguarded run: 588 s ring timeout), and the count-image/graphics loading proof remains blocked by GPU-local readback. No pass is claimed.

## 16c. Regression evidence

`docs/dev/REGRESSION_EVIDENCE.md` records the final 2026-12-09 gates: Linux Clang 32/32, M3 11 pass / 2 skips / 0 fail, targeted capture/M4b/graphics 9/9, and the fresh M1 failure at 588 s. It is partial final validation, not Phase 8 completion.

## 17. Evidence and status language

Every milestone/batch report must distinguish:

- **Implemented** — code/config present.
- **Unit-verified** — host/unit tests pass.
- **Compilation-verified** — Windows build/generated artifacts pass offline
  compilation/assembly/PE/unwind/static checks; no execution.
- **Runtime-validated** — Linux native run with hardware, driver, settings,
  duration and logs.
- **Unvalidated** — no evidence; state explicitly.

Never present a compilation or static check as runtime validation. Never
present presentation FPS as rendered FPS.

## 19. Phase 8 execution plan — revised 2026-12-08

**Checkpoint:** `3f29afbcc3`. **Goal:** finish the remaining M1–M4/Phase 8 work
without starting M5/M6. Windows remains strictly offline compilation/static
validation. Private captures, screenshots, logs and caches stay outside Git and
in persistent storage (`<data-disk>/anykyty-test`, `<data-disk>/anykyty-builds`), not
`/tmp`.

### Ordered workstreams

| Order | Stream | Owner | Deliverable | Gate |
|---|---|---|---|---|
| 1 | `m4b-pipeline` | M4b subagent + review | Precooking, persistent pipeline binaries, asynchronous compilation, recipe discovery, demand-queue forward progress. Instrument and eliminate avoidable `generic-not-prepared:no-recipe`, `no-candidate`, `rebind no-candidate` and `Pipeline stall: 1 pipelines left` runtime compilation. | Precook/persistent-binary audit; no avoidable compile stall in a controlled run; no desktop/GPU reset |
| 2 | `m4a-loop` | M4a subagent + review | Pixel-loop semantics and the GPU timeout via M2 capture/replay and differential testing. Do not assume the last compiled shader caused the hang. Fix guard diagnostic reporting and isolate guarded variants with distinct cache fingerprints. | Replay/differential evidence; repeated runtime with fresh configuration-matched caches; ring timeout resolved or exact semantic residual recorded |
| 3 | `m3-mirror` | M3 subagent + review | Correct the pinned-window `CheckCapacity` fixture and investigate the `PageManager` teardown abort. Do not weaken assertions to pass tests. | Full 13-test host M3 rerun; mirror tests pass on the corrected invariant, or a hardware exception is proven |
| 4 | `graphics-viewport` | presentation subagent + main | Trace why the loading artwork occupies `960x540` in the upper-left of the `1920x1080` guest surface: guest viewport, scissor, render-target dimensions, shader coordinates, resolution constants, video/overlay paths. Fix the cause, not the final stretch. | Branch-exact Linux screenshots show full-surface loading/start composition at `1116x628` and `1280x720`; no aspect/viewport regression |
| 5 | `m1-runtime` | runtime subagent + main | Controlled async-off runtime validation using fresh, configuration-matched shader and pipeline caches after the M4a/M4b fixes. | 15-minute run with no ring reset/device loss; screenshots; rendered FPS measured separately from presentation cadence |
| 6 | `final-gates` | reviewers A/B | Rebuild all four toolchains from the same final revision, run the regression suites and repeat both independent comprehensive reviews. | Both reviews approve or only genuinely unavoidable blockers remain |

### Execution order

1. Land the M4b pipeline-infrastructure work and its evidence first. Do not
   start M4a runtime experiments on a cache polluted by the pixel-guard
   diagnostic.
2. Use distinct shader/pipeline cache fingerprints for guarded and unguarded
   configurations (`KYTY_SHADER_CACHE_STAMP` or a real translation-option hash);
   clear or isolate the existing cache before the M1 rerun.
3. Continue M4a with M2 capture/replay and differential testing. Treat
   `KYTY_GUARD_PIXEL_LOOPS`/`KYTY_DEBUG_LOOP_ITERATIONS` as diagnostics only;
   arbitrary loop caps are not correctness fixes. Fix the guard mark stage/limit
   reporting and the false `KYTY_GUARD_PIXEL_LOOPS is set but not read` warning.
4. Fix the M3 pinned-window capacity fixture and the PageManager teardown abort;
   keep the assertions that distinguish a real mirror-retention defect from
   legitimate eviction.
5. Trace the half-size loading artwork through guest viewport/scissor,
   render-target dimensions, shader coordinates, video/overlay and resolution
   constants. Do not stretch the final image.
6. Run M1 with fresh, configuration-matched caches. If the ring timeout recurs,
   record the exact capture/draw/dispatch and semantic residual; do not stop at a
   single failed run.
7. Rebuild Linux Clang, Linux GCC, win-llvm and win-gcc non-LTO from the same
   final revision. Preserve production LLVM ThinLTO; state the actual PGO profile
   (the current caches are empty) rather than claiming PGO. Then run the
   regression suites and both independent reviews.

### Parallelization and file ownership

- `m4b-pipeline`: pipeline cache/store/recipe/async source and tests only.
- `m4a-loop`: shader frontend/IR/SPIR-V, loop guard and M2 replay tests only.
- `m3-mirror`: `MirrorWindows.cpp`/`guestMirror`/page-manager tests only.
- `graphics-viewport`: presentation/swapchain/videoout/draw-path source only.
- `m1-runtime` and `final-gates`: no product source; run staged artifacts and
  evidence capture.

Subagents must not edit the same files. The coordinating process owns commits,
the plan, cross-document evidence and final staging.

### Evidence requirements

- Persistent logs, screenshots and captures under `<data-disk>/anykyty-test` (or
  another persistent `<data-disk>` path), never `/tmp`.
- Every runtime claim records date, revision, build tree, window size, guest
  output size, cache stamp, async setting, `KYTY_GUARD_PIXEL_LOOPS` state,
  duration, exit code, ring/device-loss state and evidence path.
- Windows remains compilation/static only; no Wine/Proton/Winelib/VM execution.
- No M5/M6 work.


## 20. Capture-first execution plan — 2026-12-08

Checkpoint `3a665af47a`; build revision `fe0dfcc96e1b`. M3 is closed (11
passed / 2 hardware skips / 0 failed). M1 is failed (unguarded 203 s device
loss; guarded 603 s with seven 16,384 pixel caps and a stall). Graphics is
unproven (1920x1080 art texture drawn as a 960x540 quad; FSR window guarded and
inert unless the title writes `PA_SC_FSR_ENABLE`; loading path out-of-band).

### Order

1. **capture-infra** — targeted guest-range capture, out-of-band loading trigger,
   producer/consumer tracking, front-end command-buffer recording. Reuse
   `FrameRecorder`/`FrameCaptureHook`/`FrameCaptureWriter`; no second capture
   system. Add `APS5_FRAME_CAPTURE_RANGES` (`addr+size;...`) and a
   present/draw/time trigger. Initial ranges: `0xfbd7e10000+0x100000`,
   `0xfbd7f00000+0x20000`, `0xfbd7f10000+0x20000`, `0xfbd7f20000+0x20000`,
   `0x106c1ff000+0x180000`, `0x106c180000+0x40000`.
2. **shader-count** — read the 3D R32_UINT count image/producer for `4b11`,
   `3506`, `02de`/`0d33`; evaluate
   `((count-1)<<5)+(active_s44<<9)+160` against the record buffer; decide
   malformed data vs cost vs synchronization; fix semantics, no permanent cap.
3. **m4b-liveness** — integration-test demanded large-compute handoff, add
   vanished-job recovery/fallback and queue forward-progress/cancellation
   coverage; scope the warm claim to 0 manifest builds and record the RADV
   SIGSEGV.
4. **graphics-loading** — capture the loading draw/command buffer,
   viewport/scissor/resolution constants and FSR writes; fix the quarter-screen
   source; consume/reset FSR per frame or on target change; no unconditional
   upscale.
5. **win-llvm-full** — full Windows LLVM-MinGW guest-library build (413 PRX),
   not the DLL/host subset; preserve ThinLTO and the recorded Kyty PGO profile;
   offline compile/static only.
6. **final-gates** — fresh configuration-matched caches; unguarded 15-minute M1;
   same-revision Linux Clang, Linux GCC, full win-llvm, win-gcc; regressions;
   two independent reviews.

### Ownership

- `capture-infra`: capture recorder/hook/writer/tests.
- `shader-count`: shader frontend/IR/SPIR-V + capture data.
- `m4b-liveness`: `pipelineCache`/`pipelineManifest`/startup queue.
- `graphics-loading`: guest GPU/presentation/VideoOut/FSR state.
- `win-llvm-full`: build configuration only.
- `final-gates`: runtime, staging, reviews; no product source.

Subagents must not edit the same files. Builds/runtime are serialized with the
persistent build lock; evidence stays under `<data-disk>/anykyty-test/phase8-20261208/`.
No M5/M6. Windows validation remains offline-only.


## 21. Post-review execution — GPU readback first (2026-12-09)

Baseline: source checkpoint `aab62aaa24`, docs tip `c7940eb3db`. Both final
reviews approved the evidence, but M1 and the count-image/loading proof remain
blocked because watched images are GPU-local and every available host readback
path is illegal or blocked.

Order:

1. **readback** — renderer-owned asynchronous staging readback on the GPU
   thread: image/buffer copy, tiling/subresources/layout transitions, timeline
   fence/deferred lifetime, bounded host-visible pool. No `HoldSubmissions`, no
   blocking of the GPU recording thread, no helper-thread Vulkan access.
2. **shader-count** — capture the actual count image/producer resources; explain
   how a mathematically <=12-iteration loop reaches 16,384; fix semantics or
   synchronization, never a permanent cap.
3. **graphics-loading** — capture the loading draw, viewport/scissor,
   resolution constants, render-target extent and FSR writes; fix quarter-screen
   at source; no unconditional stretch.
4. **pipeline-reliability** — resolve `StartupJobsYieldToTheTitle`; investigate
   the warm-store RADV SIGSEGV; distinguish manifest restoration from actual
   elimination of runtime driver compilation.
5. **M1** — fresh configuration-matched caches, unguarded 900 s, no ring reset;
   screenshots, rendered FPS, desktop stability.
6. **final** — four builds at one revision, Linux regressions, offline Windows
   static validation, both reviews.

Parallel waves: readback + pipeline-reliability start first; shader/graphics
static preparation in parallel; captures and fixes after readback; M1 after
fixes; four-build/review last. Disjoint file ownership; builds/runtime serialized
with the persistent lock; evidence under
`<data-disk>/anykyty-test/phase8-20261208/`. No M5/M6.


## 22. Safe checkpoint — 2026-12-09

Repository state:

- Docs/checkpoint commits: `581f01932d` (verified readback/count/loading),
  `d31b2fc9ee` (pipeline startup/SIGSEGV fixes + WIP manifest/binary seed),
  docs tip after this section.
- Tested Linux PRX: `0bf918b9…`, built from the pre-seed tree; it does not
  contain the WIP manifest/binary seed.
- Working tree: clean except the documented `3rdparty/jxrlib` and
  `3rdparty/tracy` submodule dirt.
- WIP preserved: `<data-disk>/anykyty-test/phase8-20261208/unfinished/ws4-compute-sync/`
  (full diff, untracked archive, pipeline sources, REPORT-compute-sync.md, logs).

Completed and verified:

- Renderer-owned asynchronous staging readback (image/buffer, tiled 3D,
  subresources, partial footprints, bounded pool, no `HoldSubmissions`).
- Count-loop root cause: stale/misread `0xffff0000` (`high16=65535`) passes the
  guest's `0xffffffff`-only sentinel check. Producer-range validation
  (`bound/start <= 11`) skips invalid data; valid loops unchanged. Diagnostic
  run: raw INVALID logged, zero 65,535 guard hits.
- Fresh 900 s M1: 907 s, no ring reset/device loss, 30 valid screenshots.
- Startup-yield admission and warm-store mesh-fallback SIGSEGV fixes; pipeline
  tests green; driver-compile counters separate foreground from manifest/async.
- 9/9 targeted tests; loading raw diagnostics prove full-size target/viewport
  and FSR disabled.

Outstanding blockers / dependencies:

1. **M1 rendering/FPS acceptance is not met.** The 907 s run spent 666 s in
   `compute-sync` foreground compilation and reached ~0 FPS at the end. WS4
   found the harness cause: `final/run_m1_fresh.sh` deletes `.kpm`/`.code`, so
   the run was not configuration-matched. The manifest/binary seed is WIP:
   cold vs seeded 60 s runs moved 14 foreground compiles to 1, and both-seed
   runs showed 0 foreground compiles through 118-180 s, but the full gate did
   not complete. Manifest-only stalled again after 180 s with 564+ pipelines
   left; the 1920x1080 both-seed run aborted at 123 s on an unrelated unknown
   PM4 packet; the 1280x720 both-seed run device-lost at 193 s. Binary seeding
   is experimental and not safe for the acceptance gate. The next M1 must
   preserve configuration-matched recipes/code and rerun 900 s.
2. **Loading-art source unresolved.** Live draw states are full-size
   1920x1080, viewport/scissor full, FSR disabled; the quarter-screen is not a
   half target/viewport. The skipped rect-list draw's enriched texture/rect
   state is still uncaptured.
3. **Warm-store SIGSEGV** has a verified source fix and negative-control test,
   but a full warm-store title run was not completed.
4. **Final one-revision four-build gate, Linux regressions, offline Windows
   static checks and both independent reviews are pending** for the final
   committed source.

No emulator, build, test or background job remains running. No M5/M6.


## 23. Master plan v3.0 — stable gameplay at 3-5 actual FPS (2026-12-09)

> Historical FPS numbers in this section (including 21–30, 28.x and 15–25) are
> loading/presentation/early-frame throughput. They are **not** 3D gameplay
> FPS. The reachable 3D scene is approximately 0.2 actual rendered FPS.

### Measurement baseline (2026-12-09)

### Measured profiling outcome and active optimization

### Count-image source status

### Loading-art source status

### Loading-art pixel proof (2026-12-09)

Direct 0x870000 readback of display `0x1055c20000` and composition
`0x10564a0000` at frames 301/300, decoded as Gen5 render-target
`k8_8_8_8UNorm`/tile 27/2D:

- full 1920x1080 nonblack fraction 0.24395 (518,400/2,073,600)
- top-left 960x540 nonblack 1.0; top-right/bottom-left/bottom-right 0.0

The guest texture itself contains the loading art only in the top-left
960x540; the rest is black. Later composition/display draws are full 1920x1080
1:1 with a full source descriptor and FSR disabled. There is no emulator
geometry defect and no later full-surface upscale in the captured stream. The
missing stage is a platform/frontend scaling or display pass the title expects
or never issues in this state. No stretch was added; this remains a
correctness/visual residual separate from gameplay FPS.


The frame-2 loading path is decoded: two rect-list draws plus a 4-heap
composition, target 1920x1080, viewport/scissor full, rect 0,0..1920,1080,
source texture descriptor 1920x1080, FSR disabled, `rect_skip=no`. No 960x540
target/viewport/scissor/texture descriptor appears. The quarter-screen is
therefore either already inside the 1920x1080 guest frontend texture or added by
a later composition/display pass; it is not a half target, rect expansion bug,
or small-texture stretch. Pixel proof is blocked only by CaptureReadback's
4 MiB slot (`0x870000` target too large); a subresource/downscale or bounded
larger slot is being added. No geometry/stretch changed.


### Gameplay/PM4 status

### Pipeline seed matrix and ring classification

### E1 host-copy drain result (verified checkpoint `d87c663f8d`)

### Active optimization wave (checkpoint `b1d707cd2f`)

### E1 upload-drain residual removed (checkpoint `5170372a6c`)

### M5 mirror residency result (experimental checkpoint `e33566822a`)

### Late-module preparation result (checkpoint `b3e5de348e`)

### Gameplay benchmark correction (2026-12-09)

### Large-compute foreground stall fixed (checkpoint `24f47fa475`)

### Gameplay blocker: late-scene ring timeout (2026-12-09)

Ring evidence from the 400 s input run: `[kyty-image-heap-rebind]` 682 rebinds /
28,255 away-pending / 26,665 writes per 10 s; `[kyty-write-blocks]` 53,519 guest
write faults per 18 s; `[kyty-resolve]` execute resolution 56.57 ms/frame
(dispatches 47.17 ms), resolve thread 11.30 ms; mirror 2.7 GiB local + 3.1 GiB
spilled; board 5.6/8.0 GiB; local 5.17/8.16 GiB; 3,529 shader modules, 881
pipelines. The ring is on `kytyGpuRecord`. This is resource/dispatch churn, not
pipeline compilation.

### Ring root cause and safeguard activation (2026-12-09)

### Ring fix confirmed; next blocker is a descriptor stage mismatch (2026-12-09)

### Mirror-window repack livelock (2026-12-09)

### Mirror livelock fixed; ring returns at 240 s (input38, 2026-12-09)

`gameplay/input-0x696e70757438` (seed-base-8, M5 early, 300 s target) ran to
240 s with **zero mirror refusals or repack-limit drops**. Loading/presentation
throughput was 16.94 FPS overall / 23.65 FPS after first present (p50 35.6 ms,
p90 65.3 ms), with six late pixel-only graphics compiles. This is **not
gameplay**: the reachable 3D scene remains ~0.2 actual rendered FPS. The run
ended with `amdgpu ring gfx timeout, soft recovered` and a Vulkan device-lost
error at ~240 s. The mirror fix is a verified resource-lifetime improvement, not
a gameplay or performance acceptance. The ring is a separate shared GPU
shader/synchronization/resource-lifetime defect and must not be assumed fixed by
bypassing PM4.


The 240 s diagnostic run (`gameplay/input-0x696e70757437`, seed-base-8) did not
reach the descriptor mismatch: it aborted at ~85 s with
`the GPU requested an unadmitted mirror range 0x1009d50000+0x2c0000`. The
40 GiB mirror had 2,013/2,560 slots used, 0 pinned, 547 free. The range needs
windows `0x1009/0x100a` adjacent, while another range anchors `0x100a` next to
`0x100b/0x100c`. Local reclamation moved the shared `0x100a` back and forth;
after four repacks in 2 s it refused.

First attempt: prefer the higher neighbour in `Relocate` so `0x1009` moves next
to `0x100a` and the other range keeps its adjacency. This broke the existing
admission invariant (`kyty_shim_mirror_admission`: "failed host placement
cancels its admission") and was reverted. The table's placement semantics must
not change.

New fix: at the repack limit, evict and drop only the requested range's own
scattered windows, then place them fresh in a free run. The shared neighbour
stays where the other range anchored it, breaking the cycle without moving it.
Pinned windows are never dropped; the old refusal remains the fallback. Build
and the admission test are running; gameplay verification is pending.


The unconditional count-loop validation removed the late-scene ring. A 240 s
seeded input run (`gameplay/input-0x696e70757435`, seed-base-7, M5 early)
reached a full-screen rendered night-city frame at ~240 s with an empty kernel
log (no ring, no device loss): 3,413 frames/232 s, 14.71 FPS overall / 21.16
after the first frame, p50 35.5 ms. The frame was static across 15 s and the run
ended before the 17.4 s late-compile stall at frame 3411, so this is rendered
scene content, not yet animated player-controlled gameplay.

The next 420 s run (`gameplay/input-0x696e70757436`, seed-base-8) aborted at
~196 s with `condition (!mesh_as_compute && !(pipeline.push_stages &
NativeShaderStage(program.stage))) is true` in `descriptors.cpp:5581`, after an
unserved large compute `0xb504de5b...` (109,119 SPIR-V words) and six late
pixel-only graphics compiles. The window was still showing quarter loading art.
This is a separate renderer/pipeline bug, not the ring. A diagnostic now prints
the program stage, shader hash, push stages, mesh flag and layout at the
mismatch; rebuild is running. The six new binaries are merged into seed-base-8.


Breadcrumbs name the hang: a non-indexed indirect draw with VS
`0x6f9e978243267b71` / PS `0x35062359573ec117` (one of the 16-bit count-loop
shaders) reads a 3D image bound near `0xffff` and runs up to 65,535 iterations
per pixel, crossing the 10 s amdgpu watchdog. Memory is an amplifier, not the
trigger.

Critical flaw found: the producer-range validation added earlier lived inside
the `KYTY_DIAG_COUNT_WORD`-gated diagnostic pass, so **normal gameplay never
validated** and still rang. Fix: the pass now always validates count-shaped U32 loops (image or
subgroup-max bound), while observation marks/logging remain env-gated. The first
narrow `traced_image && dimension==3` condition missed PS 3506 because its bound
is a subgroup-max reduction; it was broadened after a ring reproduced. This is the
temporary safeguard; the stale/misread source remains to be fixed. A guarded
run also exposed a separate guest-mirror window-table refusal (same window
bouncing slots, repack 4x/2 s), in the M3/M5 desk, not the ring cause.



Input-driven seeded runs (seed-base-7, Cross/Return via xdotool, window-targeted
screenshots) reach a shader-compile progress screen and then the quarter loading
art, but never gameplay. The 400 s run with `KYTY_GUEST_MIRROR_EARLY=1` still
hits `amdgpu ring gfx timeout` at ~171 s and the window goes black; frame profile
ends at 177 s. This ring also occurs in no-seed warm runs and with zero late
pipeline compiles. It is the current primary gameplay blocker. A focused
ring/resource investigation is active (GPU breadcrumbs, VMA/image-heap/mirror,
mesh dispatch, last submissions); no 900 s gate until it is resolved.


The black-screen overlay hash `0xa2c2ef49...` is a compute shader; with the
learned binary seed it restores. The reproducible class was a new large compute
shader `0x48c6e552...` (503,783 SPIR-V words, no recipe, authoritative binary
absent): 4.871 s foreground `vkCreateComputePipelines` / `compute-sync`, black
window. Fix: missing compute >50k words is queued on the manifest large-compute
FIFO and the dispatch is skipped with an exact reason; the worker compiles in
background and saves the binary for the next dispatch. Small compute keeps its
short foreground path. Regression
`LateLargeComputeIsQueuedNotCompiledForeground` passes.

Seeded 240 s seed-base-7: 3,716 frames/229.58 s = 16.19 FPS overall, 23.08 FPS
after first; **0 compute-sync, 0 translate, no compute compile**; non-black menu
art screenshots; ring at ~229 s still separate. Seeded seed-base-6 without the
new binary: 16.21 overall / 24.09 after first, 0 compute-sync, non-black menu
art. Player-controlled gameplay is not yet demonstrated; menu art is reachable.


The seeded 240 s run (`bench-0x67616d6533-e5b`, M5 early on) reports 14.99 FPS
overall / 20.13 after first frame, 0 driver/foreground/startup/async compiles,
no ring. But the screenshot is **black** with overlay
`Compiling shaders (0 s) Waiting for shader 0xa2c2ef490b824ac3 (0 s) Cause:
compute-sync, writes-buffers`. Therefore the FPS is not gameplay and is not an
acceptance result. The compute shader wait is not counted by the driver-compile
metrics; the late-module pass excludes compute stages. This is the current
gameplay blocker. Evidence:
`gameplay/black-screen-compute-sync-a2c2ef49.png`.


Root cause: late modules were not missing code. `.code` had their hashes; 752
exact stages were superseded by generic forms and their guest code was dropped,
so late exact-specialization pipelines translated on the render thread; 503
mesh records were filtered when native mesh was off although runtime runs them
as compute. `.use` rank was not the cause.

Fix: `Hold::Late` lets mesh modules enter startup accounting without blocking;
retain superseded exact guest code; bounded post-start pass queues superseded
exact graphics stages plus mesh-as-compute through existing manifest workers;
compute stages excluded (binaries come from cache); priorities pipeline-
referenced/mesh/`.use` rank/input size; cap 2,048, env-gated
`KYTY_PIPELINE_LATE_PREPARE=0`; seed read-only.

Measured: original seeded 240 s 109 late translations/39 late graphics compiles
-> first pass 124/7 -> learned seed pass 1 1/1 -> pass 2 0/2 -> final learned
seed **0 late translations, 0 late graphics compiles**, 16.23 FPS overall /
24.81 after first frame, clean rendering, 2,952 modules prepared, idle at 46.2 s.
The ring persists at ~164-181 s with zero late compiles and local 7.35/8.15 GiB;
it is separate from pipeline compilation.


Mirror growth is demanded residency, not a leak: a 288 GiB reservation is
admitted as 40 GiB and bound in 16 MiB windows on fault; no refusals/reclaim
loops. The 4 GiB ceiling was ineffective because the three-frame/3 s age floor
found almost no candidates (136 MiB unbound while the mirror grew 3.78 -> 5.28
GiB). Tracker contention peaks at 60-101 s during the guest write-fault storm,
not mirror occupancy.

`KYTY_GUEST_MIRROR_EARLY=1` (off by default): 3 GiB start cap, relaxed age floor
under pressure, host-visible spill tier. Results at equal frames:

- eviction-only: **negative** (15 evictions/277 MiB, mirror still 5.89 GiB;
  22.2 vs 27.6 FPS, 3.6x GPU wait, board 8.17 GiB, ring). Do not enable alone.
- eviction+spill: **positive for residency** (same 25.3 FPS, p90 47.3 vs 51.6
  ms, wait_copies 12.1 vs 16.3 s, mirror 2.99 vs 4.83 GiB, board 3.96 vs 6.05
  GiB, no pressure/ring); cost callback +10 s and 13 late compile defects vs 1.

Keep the flag off pending 180 s confirmation and host-tier pixel/progression;
`kyty_shim_mirror_eviction` 82 checks and `mirror_admission table` 783,704 checks
pass. M3 13-test rerun still pending.


`BufferCache::FinishHostCopies()` had one caller, image-heap fill, and drained
all guest->staging copies. `HostCopyQueue` now tracks destination ranges and
`UploadMemory()` waits only for copies whose destination overlaps the mapped
staging range; the global drain is legacy-gated. Regression passes
(destination-disjoint no wait, overlap waits, bytes intact).

Same-binary A/B 120 s warm, after first present:

| | E1 before | upload new | legacy control |
|---|---:|---:|---:|
| frames/span | 2,259/80.09 s | 1,480/51.59 s | 1,399/52.70 s |
| FPS | 28.21 | 28.69 | 26.54 |
| p50/p90 | 33.44/42.96 ms | 33.35/36.02 ms | 33.35/35.64 ms |
| wait_copies total | 11,914 ms | **129.7 ms** | 3,279 ms |
| upload wait | 11,102 ms | **94.4 ms** | 2,506 ms |
| upload wait/GiB | 156.9 ms | **10.8 ms** | 124.9 ms |

Phases differ, so FPS is not phase-matched; the per-byte attribution is
unambiguous. Both runs no failures, 0 skipped/null/defects, no device loss.
Remaining 94 ms is genuine staging overlap plus protection wait. `<data-disk>` hit
99%; duplicated benchmark/seed cache copies were pruned, canonical
`m1/fresh-0x6d316672657377/PipelineCache.pre` retained.


- E1 callback drain verified/checkpointed; next host-copy residual is upload-side
  `BufferCache::FinishHostCopies` (~11.1 s).
- M5 mirror pressure: profile shows 1.8 -> 5.3 GiB growth, wait_copies 1.8 -> 33
  ms/frame, spinlock 5.6-7.0 s/10 s, pressure and ring timeout; earlier
  cap/eviction/residency A/B is active.
- Pipeline late-module preparation for the 90-109 late translations/33-39 driver
  pipelines is active.
- Readback subresource/downscale is complete and checkpointed (`4bd560b140`):
  7x4 MiB + 9 MiB slot, footprint-aware chunk slicing, tiled 1920x1080 test
  passes. Loading pixel capture is now running to decide guest-texture vs
  later composition.
- Count-source runtime trace is pending a build without the readback/pipeline
  late WIP; the invalid-count safeguard remains.


Same-binary A/B, 120 s warm, after first present:

| | baseline | E1 new | legacy control |
|---|---:|---:|---:|
| frames/span | 2,734/125.1 s | 2,259/80.1 s | 1,782/62.7 s |
| FPS | 21.85 | 28.21 | 28.41 |
| p50/p90 | 34.51/50.26 ms | 33.44/42.96 ms | 33.32/36.94 ms |
| callback wait | 23,920 ms | 5 ms | 6,634 ms |
| total wait_copies | 44,176 ms | 11,914 ms | 11,172 ms |

Equal first-1,782 frames: E1 29.09 FPS vs legacy 28.41; callback 5 ms vs
6,634 ms. Correctness: both no failures, 0 skipped/null/defects, no device loss.
The callback drain is gone; remaining 11.9 s is the upload-side
`BufferCache::FinishHostCopies` drain (next residual), and late p50 drifts to
40.4 ms under mirror pressure. E1 regression `kyty_shim_host_copy_drain` passes.
Checkpoint `d87c663f8d` includes E1, PM4, count/loading diagnostics; readback
subresource and pipeline late-module work remain WIP.


Verified contracts: manifest seed current-title/version only, normal cache wins,
read-only; binary seed consulted only when normal is absent, magic/device/
pipeline/count/checksum validated, corrupt normal stays authoritative, no
KnownMiss seed fallback; tests pass (`kyty_shim_manifest_startup`,
`compute_pipeline_binaries`, `... seed`, `async_pipeline_waits`).

Focused matrix:

| Run | Overall | After first frame | Notes |
|---|---|---|---|
| warm 200 s 1280 | 15.89 FPS | 21.3 FPS | 0 driver/foreground compiles, no ring |
| seeded 120 s 1920 | 0.73 FPS | 30.76 FPS | startup-dominated, 0 defects |
| seeded 240 s 1920 | 10.53 FPS | 25.39 FPS | 0 driver compiles, no ring |
| seeded 240 s 1280 | 15.65 FPS | 25.11 FPS | 109 late translations, 39 driver, ring ~181 s |
| warm 240 s 1280 no seed | 13.32 FPS | 26.0 FPS | 90 late translations, 33 driver, no ring |

The 179/181/193 s ring timeout is **not seed-induced**: it occurs in a no-seed
warm run and correlates with late-scene resource load/image-heap/mirror churn.
The 21–30 FPS figures are loading/presentation/early-frame throughput, **not
gameplay**; actual 3D scene rendering is approximately 0.2 FPS. Overall is
startup-dominated (first frame 48-65 s because the benchmark deletes
`.shaders`). The next pipeline lever is preparing late generic modules whose
guest shader code is only mapped on first use (`.use` ordering is lazy).
Pipeline checkpoint `7476cba862`; CMake test registration remains in the working
tree pending the other workstreams.


The 123 s 1920x1080 seeded abort was decoded: `0x0059b=0xc0032400`
(IT_DRAW_INDIRECT, 5 dwords), followed by `0x005a0=0x00000000`, a **PM4 type-0
count-0 NOP/filler**. `ProcessPm4` indexed the type-3 opcode table for header 0
and used type-3 length, so it aborted. Fix: type-aware `PacketSizeDw` (type-0
count+1), NOP handling before the type-3 table, explicit rejection of type-0
register writes, richer unknown-packet logging, and `kyty_shim_pm4_nop`
regression covering the exact 2,700-dword tail. PM4 tests 7/7 pass. The 193 s
seeded loss is a separate memory-pressure mesh-as-compute device loss, not the
PM4 abort; a command-buffer dump is the next focused repro.


Static analysis rules out producer and reduction errors: a live non-sentinel
lane reads a real word with `high16=0xffff`; storage/sampled descriptors resolve
to one Image/serial/VkImage; the storage-write -> shader-read barrier is
emitted. Remaining runtime candidates: descriptor specialization to another
base, recycled `VkImage` read before initialization, CPU invalidation
re-uploading stale guest bytes over the GPU image, or missing producer
execution. A new env-gated `KYTY_IMAGE_TRACE` (+ readback at consumer bind)
records these cases, and a completed guest upload now clears `GpuModified` and
re-syncs pages. Focused regression added. Runtime trace pending a clean build;
the invalid-count safeguard remains in place until the trace proves otherwise.


`profiling/2026-12-09-warm-baseline/REPORT.md` separates startup from steady
state: first frame 39.317 s; after first present 2,734 frames/125.151 s =
21.85 FPS, p50 34.5 ms, p90 50.3 ms. Startup is 4,724 preparation jobs / 293.5
s worker CPU but only 9.3 s driver compile. Steady-state bottleneck #1 is host
copy draining: `wait_copies` 43.3 s + `callback` 21.3 s = 64.6 s of 106.9 s
(60.4%), with the queue drained before every callback (55 callbacks/frame).
The scene drifts 33 -> 51.4 ms as the mirror grows 1,848 -> 5,283 MiB. Late
transition: 70 graphics + 1 compute post-start compiles, 15.2 s + 8.0 s stalls.
GPU is not the limit: 6.5 ms busy vs 34-51 ms frames.

Active experiments: E1 host-copy drain (smallest measured change; target
wait_copies <5 s, late p50 33-36 ms), E3 transition precompile (pipeline stream),
E4 startup preparation jobs, E5 mirror growth/eviction (after E1 profiling).


- Cold: `m1/fresh-0x6d316672657377/`, 907 s, no device loss, 666 s of
  foreground compilation, ~0 FPS end. Valid cold-cache evidence.
- Warm reachable scene: `bench/warm-0x62656e636831/`, 2,735 frames/172.5 s =
  15.86 FPS over loading/early rendering, p50 34.5 ms, max 39.3 s, ring timeout
  at 179 s, 1 compute + 70 graphics post-start compiles. Not gameplay
  acceptance; `frame-profile.py` marks rendering failed.
- Dominant in the warm window: execute wait_copies 44.4 s, wait_gpu 95.6 s,
  readback 19.7 s, pipeline_lookup 15.7 s, callback 21.3 s; GPU copy 452 ms vs
  draw 87.6 ms.
- Harness contract: cold (`run_m1_fresh.sh`), warm (`run_bench_warm.sh`),
  steady-state gameplay once reachable.


This section supersedes the out-of-scope statements for M5/M6 in earlier
sections. All other prior requirements remain in force.

### Objective and acceptance

Demonstrate reproducible, correctly rendered, stable, player-controlled
gameplay at **3-5 actual rendered FPS or higher** (baseline approximately
0.2 actual 3D FPS; loading/presentation cadence is not gameplay), or establish a
genuine unavoidable barrier after exhausting reasonable alternatives.

Acceptance requires:

- actual rendered FPS measured from the frame profile/flips, not presentation
  cadence;
- correct rendering and playable progression through loading, start menu and
  gameplay;
- no ring reset/device loss; desktop stable;
- no blocking foreground pipeline compilation in steady state;
- cold, warm and steady-state cache performance reported separately;
- four toolchains at one final revision, Linux regressions, offline Windows
  static checks and two independent comprehensive reviews;
- preserved FPKG streaming, four-toolchain portability, ThinLTO/PGO,
  cross-vendor behavior, persistent artifacts and desktop stability.

### Current checkpoint

- Docs/checkpoint commit: `73b7973366` (this revision supersedes it).
- Verified feature commit: `581f01932d` (readback, count-word validation,
  loading diagnostics).
- Pipeline checkpoint: `d31b2fc9ee` (startup-yield/SIGSEGV fixes, compile
  metrics, WIP manifest/binary seed).
- Tested Linux PRX: `0bf918b9...` (pre-seed).
- Preserved WS4 WIP:
  `<data-disk>/anykyty-test/phase8-20261208/unfinished/ws4-compute-sync/`.
- Cold-cache M1 evidence: `m1/fresh-0x6d316672657377/` (907 s, no device loss,
  666 s foreground compilation, ~0 FPS at the end). This remains valid
  cold-cache evidence.
- Seeded short runs: cold 14 foreground compiles vs 1 with a manifest seed;
  both-seed runs reached 0 foreground compiles through 118-180 s. Full gate
  incomplete: manifest-only stalled after 180 s; 1920x1080 both-seed aborted on
  an unknown PM4 packet at 123 s; 1280x720 both-seed device-lost at 193 s.

### Priorities and dependencies

```
P0 checkpoint + benchmark harness
  -> P1 pipeline infrastructure
       -> P1b gameplay progression (PM4, 193 s loss)
       -> P1c rendering correctness (count image, loading art)
  -> P2 measured profiling (after foreground compile is no longer dominant)
       -> P3 GPU optimization
       -> P4 reversible graphics reductions
       -> P5 M5 profiling-driven memory work
  -> P6 isolated M6 Rust prototypes (gated, optional)
  -> final gate
```

### P0 — Baseline and benchmark discipline

- Preserve checkpoints and WS4 artifacts before architectural changes.
- Benchmark harness must distinguish:
  - **cold**: empty cache, no recipes/binaries;
  - **warm**: configuration-matched `.kpm`/`.code`/compute binaries/driver cache;
  - **steady-state gameplay**: warm cache with no compile stalls.
- `final/run_m1_fresh.sh` currently deletes `.kpm`/`.code`; that is the cold
  benchmark. Add/retain a warm/seeded harness that preserves recipes and
  binaries (use WS4 `run_m1_fresh_seeded.sh` as the starting point).
- Establish the best currently reproducible benchmark using reachable
  loading/rendering scenes. Establish the gameplay benchmark when gameplay
  becomes accessible; do not block implementation on unavailable gameplay.
- Record actual rendered FPS, frame-time p50/p90/worst, stall seconds,
  foreground/startup/promoted/async compile counts, VRAM/GTT, and rendering
  correctness under equivalent scene/save/resolution/build/cache conditions.
- Focused short reproductions precede expensive 900 s runs.

### P1 — Pipeline infrastructure (absolute first priority)

Continue WS4 before architectural rewrites:

- manifest seed (`KYTY_PIPELINE_MANIFEST_SEED`) and compute-binary seed
  (`KYTY_PIPELINE_BINARY_SEED_DIR`), keeping current entries authoritative;
- missing recipe/code-store discovery and compatibility across stamps, title
  updates and device changes;
- persistent pipeline binaries, warm reuse and actual driver-compile counts;
- dependency-aware asynchronous compilation and demand-priority scheduling so
  late compute sections never block the render thread in `compute-sync`;
- queue forward progress, cancellation, vanished-job recovery, bounded stores;
- investigate and resolve the 193 s seeded device loss.

Acceptance: 900 s gameplay with no long foreground compile stall/no device
loss; warm reuse demonstrably serving pipelines; steady-state blocking
foreground compiles effectively zero. Binary seeding stays experimental until
this gate passes.

### P1b — Gameplay progression

- Decode and implement correct semantics for the unknown PM4 packet that
  aborted the 1920x1080 seeded run; never ignore unsupported operations.
- Ensure loading -> start menu -> player-controlled gameplay progress.
- Keep the 193 s device-loss investigation coupled here.

### P1c — Rendering correctness

- Root-cause the stale/misread count-image `0xffff0000` source (storage-vs-
  sampled alias, stale/mask-plane content, missing barrier or lifetime).
  Invalid-count rejection is a temporary safeguard, not the complete fix.
- Capture the skipped rect-list loading draw's texture extent, rect constants,
  vertex/user data and target state; fix quarter-screen rendering at source;
  no unconditional stretch.
- Verify correct full-surface loading and gameplay rendering at 1116x628,
  1280x720 and 1920x1080.

### P2 — Measured profiling

Use `_FrameProfile`/flamegraph/report infrastructure. Measure shader
translation, mesh/task emulation, synchronization/queue waits, memory transfers,
VRAM/GTT pressure, draws/dispatches and thin-path shares. Rank bottlenecks by
measured frame-time impact; optimize in that order. Benchmark each change
individually and cumulatively.

### P3-P5 — GPU optimization, graphics reductions, M5

- Optimize shader translation, compute-based mesh/task emulation,
  resource/synchronization management and submission overlap, prioritizing
  upstream/research-validated fixes.
- Evaluate reversible game-side reductions and internal-resolution scaling
  without removing essential rendering.
- Permit targeted VRAM/GTT tiering/residency/eviction/allocation work only where
  profiling shows benefit; avoid a large memory-system rewrite before immediate
  FPS gains are exhausted.

### P6 — M6 Rust evaluation

Isolated prototypes for compilation scheduling, cache management, offline
precooking, diagnostics and memory-policy decisions. Keep C++ for the renderer,
shader compiler and Vulkan resource ownership unless compelling benchmark
evidence justifies a rewrite. Adopt only after measurable performance,
reliability or maintainability benefit and regression/portability validation.

### Parallel waves and ownership

- **Wave A:** pipeline seeds/cache/async; PM4 semantics + 193 s loss;
  count-image root cause; loading rect-list capture/source; profiling harness.
- **Wave B:** profiling analysis; GPU optimization; graphics reductions; M5
  profiling-driven memory; isolated Rust prototypes.
- **Wave C:** gameplay/M1 benchmark, four-build/regressions, two reviews.
- Disjoint file ownership; builds/runtime serialized with the persistent lock;
  main process owns commits, master plan, benchmarks, docs and evidence.

### Stop condition

Stop only at reproducible 3-5 actual FPS stable player-controlled gameplay with
essential requirements resolved, or after a genuine unavoidable barrier is
established by exhausting reasonable alternatives. No premature stop at an
intermediate milestone, single failed test or incomplete diagnostic.

No emulator, build, test or background job is running at this checkpoint.
