# Current state — AnyKyty-Kleiner experimental branch

**Date:** 2026-12-12 (wave-26 + acceleration-milestone day)
**Revision:** `10ff9b7fbc` (wave26, pushed)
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
| `libSceAgcDriver.prx` | `6ff3397a…` | wave-26 build36 |
| relinker (`opt/relinker`) | `fc84035a…` | wave-26 build36 |
| installed `app.elf` | `5d75d0f1…` | wave-25 L4-relinked image (zero-fill-tail import slot) |
| baseline `app.elf` (no redirect) | `a5881357…` | reference image |

## Milestone status

| Gate | Status | Evidence |
|---|---|---|
| A1 — synchronized capture/replay differential validation | **Achieved** | run 6816 independent replay PASS (A 0/64 diffs) |
| A2 — prefix-scan activation in-game | **In progress** | 6818 validated=9/replaced=0 (stride coupling); PREFIX-ACT3 (wave-26) decouples gate-open routing; run 6828 (stride 1, validated) in flight — verdict pending |
| A3/A4 — L4 matched on/off, ABI-correct native execution | **Partial** | 6826: 2,816 native calls, 0 fallbacks, no L4 terminate, then unrelated SIGSEGV; no matched L4-off control at same revision yet |
| G1 — ≥900 s player-controlled gameplay ≥3 FPS, no device loss/skips | **Unmet** | no run yet survives with zero essential skips; actual 3D ~0.2 FPS (presentation FPS is not gameplay FPS, plan §0) |
| Acceleration milestone (§24) | **In progress** | 7 workstreams launched 2026-12-12 (below) |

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
| ACCEL-BUILD | `core/libs/CMakeLists.txt`, `cmake/PatchedRuntimeTargets.cmake`, `scripts/build_fast.sh`, BUILD_ACCEL.md | root-cause the 413-link fan-out; dependency-precise fast builds; before/after timings | running |
| ACCEL-DEPLOY | `tools/run_ledger.py`, `tools/deploy_transactional.py`, `tools/test_run_ledger.py`, RUN_LEDGER.md, harness preflight hook | transactional verified deployment; machine-readable run ledger; env-forwarding preflight | running |
| FIXTURE-STALE | `native_backend/tests/staleArgsFixtureTest.cpp` (+ CMake EOF block) | host-only stale-indirect-args/generation regression | running |
| FIXTURE-ORDER | `native_backend/tests/producerConsumerFixtureTest.cpp` | producer/consumer + label-ordering + defer-not-skip fixture | running |
| ACTIVATION | `native_backend/activation/`, `activationStateTest.cpp` | persistent validation records bound to exe/impl/shape/device; tested state transitions | running |
| L4-VALIDATE | `core/relinker/l4/tests/`, L4_VALIDATION.md | ABI/output-equivalence fixtures; matched A/B protocol doc | running |
| DEP-CONTRACT | `renderCompute.cpp` freshness regions, DEPENDENCY_CONTRACT.md | path inventory; fix confirmed generation/completion bypasses | running |
| (main) | run 6828 execution + verdict; integration, serial builds, commits | — | run 6828 in flight |

Acceptance (plan §24): measured build/deploy improvement; stale deployment
automatically prevented; ≥3 blocker classes with reusable isolated
fixtures; activation logic independently tested; A2 shown by actual
guest-dispatch replacement; A3/A4 matched-control evidence; workflow +
plan updated and verified. Research reports alone do not complete it.

## Next actionable tasks (in order)

1. Collect run 6828 verdict: `validated>=8`, `replaced>0`, `native_disp>0`,
   no new wedge/corruption. If a gate conjunct blocks, diagnose which
   (prestatus per-shape coverage, validated count, routing) and fix.
2. Integrate the 7 acceleration workstreams (review diffs, register tests,
   one serialized build37, transactional deploy, host-test pass).
3. Wave checkpoint: update this file + DECISIONS.md, commit, push.
4. A3/A4 matched L4 on/off runs at one revision (protocol in
   L4_VALIDATION.md) once the driver integrating DEP-CONTRACT is deployed.
5. Reduce skips toward zero (seed precompilation; generation contract);
   repair four-toolchain trees before the production/G1 gate.
