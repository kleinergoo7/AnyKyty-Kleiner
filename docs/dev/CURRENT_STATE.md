# Current state — AnyKyty-Kleiner experimental branch

**Date:** 2026-12-15 (checkpoint report + multi-language architecture directive; no acceptance gate advanced since 2026-12-13)
**Revision:** `4f73fe74b1` (docs checkpoint; the audited code HEAD was `23129afe25` wave28; pushed, 0 ahead/behind origin)
**Detailed evidence:** private checkpoint report `audit-20261215/ANYTY-CHECKPOINT-2026-12-15.md` (10 read-only workstreams + synthesis §14 + accounting) diffs this state against `audit-20261213/ANYTY-REPORT-2026-12-13.md` and the 2026-12-12 audit
**Branch:** `experimental/engine-native-backend`
**Master plan:** [NATIVE_BACKEND_PLAN.md](NATIVE_BACKEND_PLAN.md) (§§0–25; §25 = multi-language architecture and execution rules)
**Procedures:** [DEVELOPMENT_WORKFLOW.md](DEVELOPMENT_WORKFLOW.md) · **Decisions:** [DECISIONS.md](DECISIONS.md)

This is the single concise live-status document. Update it at every
verified checkpoint (date, revision, evidence, next actionable task).
Detailed runtime evidence, RE databases and proprietary artifacts stay in
private persistent storage (`/mnt/hdd/anykyty-test/phase8-20261208/`,
`/mnt/hdd/anykyty-re/`) and are referenced here by identifier only.

## Deployed artifacts (verify before any test)

| Artifact | SHA-256 (prefix) | Notes |
|---|---|---|
| `libSceAgcDriver.prx` | `2a148bb7…` | wave-28 build38 (transactional deploy; receipt revision `23129afe25`, verified) |
| relinker (`opt/relinker`) | `fc84035a…` | unchanged code (redeployed identical) |
| installed `app.elf` | `a5881357…` | baseline image (L4 matrix halted at A and rolled back; L4 image `5d75d0f1…` preserved as `app.elf.before-matrix-6831`) |
| baseline `app.elf` (no redirect) | `a5881357…` | reference image (`app.elf.pre-l4`) |

## Milestone status

| Gate | Status | Evidence |
|---|---|---|
| A1 — synchronized capture/replay differential validation | **Achieved** | run 6816 independent replay PASS (A 0/64 diffs) |
| A2 — prefix-scan activation in-game | **In progress** | 6828: validated=8, ACT3 gate-open routing fired, replaced=0 (pre-ACT4 conjunct). Post-ACT4 attempts: 6829 clean exit at 100 s before any prefix dispatch; 6830 zero prefix dispatch, ring timeout soft-recovered. `replaced>0` has never occurred in any retained log (6808–6831 + ledger). Next: persist activation evidence across runs |
| A3/A4 — L4 matched on/off, ABI-correct native execution | **Partial** | Host fixtures PASS (398 checks; YMM-upper defect confirmed host-side). L4 executes in-game (6826: 2,816 calls; 6830: 7,424; 0 fallbacks). The A-off control (6831) exists but is NOT matched (env differs) — matrix halted at A; B/B2/C/D pending |
| G1 — ≥900 s player-controlled gameplay ≥3 FPS, no device loss/skips | **Unmet** | Best survival ~590 s (6826); 3D gameplay FPS never demonstrated (screenshots loading-class); PM4 elimination 0.0% everywhere instrumented; device loss/wedges persist |
| Acceleration milestone (§24) | **Partial** | Infrastructure delivered (wave-27/28): fixtures pass, ledger, verified deploy, unmasked fast build. Not met: A2 actual replacement, A3/A4 matched controls, full-`libs` before/after + clean-build timing |

## Language architecture (binding, 2026-12-15; full text plan §25, rules AGENTS.md)

C++ = L1–L4 runtime (renderer, recompiler, graph, resources, sync, scheduling, relinker, ABI);
GLSL/SPIR-V = native GPU kernels (offline-compiled, Wave64/GFX8); assembly + generated C++
wrappers = L4 redirection/ABI/trampolines; Rust = existing launcher/tooling/offline analysis only
(runtime adoption needs demonstrated benefit); Python = RE/codegen/differential testing/automation;
Java = Ghidra extensions only; TLA+/PlusCal = formal models of generations, producer–consumer
dependencies, deferral and completion (counterexamples → regression tests); JSON/YAML = typed,
versioned engine-function contracts (reusing the RE database, no parallel infrastructure).
No C#/Zig/Slang/ISPC without a concrete bottleneck + comparative evaluation.
Classification: post-PM4 shader replacement = **L2**, not genuine L3; L4 is pre-PM4 static redirect.

Immediate priorities (plan §25.3): (1) activate existing natives — fix ACTIVATION against ACT4,
persist evidence across runs, wire it, deduplicate activation logic in prefix/visibility/argsgen;
(2) one generation-aware dependency/completion contract; (3) modularize `renderCompute.cpp`
incrementally; (4) complete the matched L4 matrix, ABI defects, RE resume + merges, contract-driven
pre-PM4 replacement; (5) dev bottlenecks (fixtures, fast builds, deploy, precooking, evidence
accounting, storage).

## Open blockers (short form; detail in private audit §5)

1. Skip→staleness→wedge→stall→watchdog chain: compile-pressure skips leave
   stale args/SRT; indirect shaders wedge the ring; label stalls trip the
   guest 300 s watchdog. Dep-blocking to prevent wedges breaks guest CPU
   causality (crashes 6796/6806). Fix direction: generation-aware
   producer/consumer contract + defer-not-skip (DEPENDENCY_CONTRACT.md).
2. Prefix shadow evidence is in-process only; merge branch never validated
   in-game; A-tail compare artifacts were measurement artifacts (A1).
3. Compile storms (up to 5,372 skips in 6830, 724 blocking compiles) and
   a frozen ccache statistic (19.7% is from Dec 10; current scripts do
   not set `CCACHE_DIR`). Full-`libs` builds historically rebuild 846–852
   edges (413 PRX links + 413 NID patches for ~9–15 TUs); the dev-fast
   subset path is now 12 links + 4 patches.
4. Three of four production compiler trees are stale; final gate tooling
   needs repair before the four-toolchain milestone.
5. Storage is tight (HDD 98%, /home overlay 98%, SSD 91%); ~90 G of bench
   caches older than the last five runs are archivable with confirmation.

## Acceleration milestone — live workstreams (2026-12-12)

| Workstream | Ownership | Deliverable | Status |
|---|---|---|---|
| ACCEL-BUILD | `core/libs/CMakeLists.txt`, `cmake/PatchedRuntimeTargets.cmake`, `scripts/build_fast.sh`, BUILD_ACCEL.md | root-cause the 413-link fan-out; dependency-precise fast builds; before/after timings | **done, timing partial** — LINK_DEPENDS_NO_SHARED + copy_if_different + `libs_fast`; build37 (subset): 760 edges/28 s first-after-reconfigure (12 links, 4 patches), no-op dry-run 0/0/0. Full-`libs` before/after and clean-build time still unmeasured |
| ACCEL-DEPLOY | `tools/run_ledger.py`, `tools/deploy_transactional.py`, `tools/test_run_ledger.py`, RUN_LEDGER.md, harness preflight hook | transactional verified deployment; machine-readable run ledger; env-forwarding preflight | **done** — 8 self-tests pass; build37 deployed+verified; ledger backfilled 6826/6827/6828 |
| FIXTURE-STALE | `native_backend/tests/staleArgsFixtureTest.cpp` (+ CMake EOF block) | host-only stale-indirect-args/generation regression | **done, PASS at build37** (ctest, main-integrated run) |
| FIXTURE-ORDER | `native_backend/tests/producerConsumerFixtureTest.cpp` | producer/consumer + label-ordering + defer-not-skip fixture | **done, PASS at build37** (after preprocessor comment fix) |
| ACTIVATION | `native_backend/activation/`, `activationStateTest.cpp` | persistent validation records bound to exe/impl/shape/device; tested state transitions | **done, PASS at build37**; renderer wiring is a follow-up (records not yet consumed at dispatch sites) |
| L4-VALIDATE | `core/relinker/l4/tests/`, L4_VALIDATION.md | ABI/output-equivalence fixtures; matched A/B protocol doc | **done** — 398 checks pass; in-game matrix §3 pending |
| DEP-CONTRACT | `renderCompute.cpp` freshness regions, DEPENDENCY_CONTRACT.md | path inventory; fix confirmed generation/completion bypasses | **done** — 4 bypasses fixed; B5/B7/B8/B9 documented barriers/hypotheses with A/B commands |
| (main) | integration, serial builds, transactional deploy, runs 6829 + L4 matrix | — | build37 deployed; 6829 next |

Acceptance (plan §24): measured build/deploy improvement; stale deployment
automatically prevented; ≥3 blocker classes with reusable isolated
fixtures; activation logic independently tested; A2 shown by actual
guest-dispatch replacement; A3/A4 matched-control evidence; workflow +
plan updated and verified. Research reports alone do not complete it.

## Next actionable tasks (in order; full roadmap in checkpoint report §13–14)

1. **Resume the L4 matrix** from the completed A-off run: B (on) → B2
   (repeat) → C (force-fallback) → D (import-only) per L4_VALIDATION.md §3;
   restore the baseline `app.elf` after; ledger each; disposition the
   YMM-upper zeroing. A-off control (6831) has run but is not matched.
2. **Persist activation evidence across runs** (align `ActivationRecord.cpp:976`
   to ACT4, then wire records into the prefix dispatch site) so A2 stops
   depending on a lucky timeline; then require `replaced>0` and
   `native_disp>0` in a fresh run.
3. **Skip elimination**: seed precompilation for late-scene pipelines
   (6830: 724 blocking compiles), then the B8 deferred-replay A/B.
4. **B7 generation word** in the proven-tick domain (driven by the
   stale-generation fixture); argsgen/visibility ACT4-analogous gate audit.
5. **Instrument honesty leftovers** (wave-28 batch landed): SIGSEGV-path
   skip flush, 6831 mirror-counter investigation, `l4_standalone` masked
   green, ledger `replaced` extraction; resume RE (merge RE5/RE6, one
   targeted sprint).
6. **Production gate**: repair the three stale compiler trees and
   `rebuild_four`, measure clean builds (all four), only then attempt the
   900 s G1 run. Optionally archive ~90 G of old bench caches first.

Process lesson (2026-12-12): never edit a harness script while a run that
uses it is in flight — bash reads scripts incrementally by byte offset;
the mid-run preflight insertion corrupted 6828's bench post-processing
(game.log/frame-profile copies lost; raw log preserved and restored).
Edit harness scripts only between runs.
