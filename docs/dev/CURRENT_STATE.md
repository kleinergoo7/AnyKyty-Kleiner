# Current state — AnyKyty-Kleiner experimental branch

**Date:** 2026-12-12 (wave-27 checkpoint)
**Revision:** `7462c206c5` (wave27 acceleration + PREFIX-ACT4, pushed; fixup pending)
**Branch:** `experimental/engine-native-backend`
**Master plan:** [NATIVE_BACKEND_PLAN.md](NATIVE_BACKEND_PLAN.md) (§§0–24)
**Procedures:** [DEVELOPMENT_WORKFLOW.md](DEVELOPMENT_WORKFLOW.md)

This is the single concise live-status document. Update it at every
verified checkpoint (date, revision, evidence, next actionable task).
Detailed runtime evidence, RE databases and proprietary artifacts stay in
private persistent storage (`/mnt/hdd/anykyty-test/phase8-20261208/`,
`/mnt/hdd/anykyty-re/`) and are referenced here by identifier only.

## Deployed artifacts (verify before any test)

| Artifact | SHA-256 (prefix) | Notes |
|---|---|---|
| `libSceAgcDriver.prx` | `f3ced5e1…` | wave-27 build37 (transactional deploy, receipt verified) |
| relinker (`opt/relinker`) | `fc84035a…` | unchanged code (redeployed identical) |
| installed `app.elf` | `5d75d0f1…` | wave-25 L4-relinked image (zero-fill-tail import slot) |
| baseline `app.elf` (no redirect) | `a5881357…` | reference image |

## Milestone status

| Gate | Status | Evidence |
|---|---|---|
| A1 — synchronized capture/replay differential validation | **Achieved** | run 6816 independent replay PASS (A 0/64 diffs) |
| A2 — prefix-scan activation in-game | **In progress** | 6828: validated=8, ACT3 gate-open routing fired (tick 55396), replaced=0 — blocked by common shadow-mismatch conjunct. Fixed by PREFIX-ACT4 (wave-27); re-attempt is next run (6829) |
| A3/A4 — L4 matched on/off, ABI-correct native execution | **Partial** | Host fixtures PASS (398 checks, byte-exact + volatile preservation; YMM-upper defect documented). In-game matched A/B (L4_VALIDATION.md §3) not yet executed: A-off → B-on → C/D matrix pending |
| G1 — ≥900 s player-controlled gameplay ≥3 FPS, no device loss/skips | **Unmet** | 6828 died device-lost at 285 s (33 skips); actual 3D ~0.2 FPS (presentation FPS is not gameplay FPS, plan §0) |
| Acceleration milestone (§24) | **Largely delivered, verification pending** | all 7 workstreams landed wave-27 (`7462c206c5`); host fixtures pass; build37 fast-path measured (no-op: 0 links/patches vs 413/413 in wave36); transactional deploy verified. Remaining: A2 actual replacement (6829), L4 matched runs, noble clean-build timing |

## Open blockers (short form; detail in private audit §5)

1. Skip→staleness→wedge→stall→watchdog chain: compile-pressure skips leave
   stale args/SRT; indirect shaders wedge the ring; label stalls trip the
   guest 300 s watchdog. Dep-blocking to prevent wedges breaks guest CPU
   causality (crashes 6796/6806). Fix direction: generation-aware
   producer/consumer contract + defer-not-skip (DEPENDENCY_CONTRACT.md).
2. Prefix shadow evidence is in-process only; merge branch never validated
   in-game; A-tail compare artifacts were measurement artifacts (A1).
3. Compile storms (42–32,549 skips/run) and 19.7% ccache hit; every wave
   rebuilds 846–852 edges (413 PRX links + 413 NID patches for ~9–15 TUs).
4. Three of four production compiler trees are stale; final gate tooling
   needs repair before the four-toolchain milestone.

## Acceleration milestone — live workstreams (2026-12-12)

| Workstream | Ownership | Deliverable | Status |
|---|---|---|---|
| ACCEL-BUILD | `core/libs/CMakeLists.txt`, `cmake/PatchedRuntimeTargets.cmake`, `scripts/build_fast.sh`, BUILD_ACCEL.md | root-cause the 413-link fan-out; dependency-precise fast builds; before/after timings | **done** — LINK_DEPENDS_NO_SHARED + copy_if_different + `libs_fast`; build37: 760 edges/28 s first-after-reconfigure (12 links, 4 patches); no-op dry-run 0/0/0 |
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

## Next actionable tasks (in order)

1. **Run 6829** — A2 re-attempt, same env/image/seed as 6828 (stride 1,
   validated), now with PREFIX-ACT4 + DEP-CONTRACT + transactional deploy
   (`KYTY_REQUIRE_FRESH_DEPLOY=1`). Require `validated>=8`, `replaced>0`,
   `native_disp>0`, `[accel-dep]` lines consistent with doc §4, no new
   wedge/corruption. If prestatus per-shape blocks the dominant shape,
   diagnose and fix in wave-28.
2. **L4 matched matrix** at wave-27 revision: A (baseline off-control) →
   B (on, repeat B2) → C (force-fallback) → D (import-only), per
   L4_VALIDATION.md §3; restore baseline `app.elf` afterwards. Ledger each.
3. Wire ACTIVATION records into the prefix dispatch site (replace
   process-lifetime statics as source of truth; persist on transitions) —
   only after 6829 shows the ACT4 gate behaving in-game.
4. Noble clean-build timing for ACCEL-BUILD (full `libs` still required
   for production; fast path is dev-only). Repair stale production
   toolchain trees before the milestone/G1 gate.
5. Reduce skips toward zero (seed precompilation; generation contract
   B7 needs a generation word in the proven domain — see
   DEPENDENCY_CONTRACT.md barriers).

Process lesson (2026-12-12): never edit a harness script while a run that
uses it is in flight — bash reads scripts incrementally by byte offset;
the mid-run preflight insertion corrupted 6828's bench post-processing
(game.log/frame-profile copies lost; raw log preserved and restored).
Edit harness scripts only between runs.
