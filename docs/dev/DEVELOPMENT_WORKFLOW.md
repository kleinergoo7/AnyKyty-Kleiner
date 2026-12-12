# Development workflow — AnyKyty-Kleiner experimental branch

**Status:** binding procedure (see root `AGENTS.md`).
**Date:** 2026-12-12.
**Scope:** `experimental/engine-native-backend`. General upstream build/test
instructions remain in [BUILD.md](BUILD.md), [GAME_TESTING.md](GAME_TESTING.md)
and [ENVIRONMENT.md](ENVIRONMENT.md); this page adds only the fork-specific
procedures and points at them instead of duplicating them.

Authoritative set (read in this order at every session start):

1. `AGENTS.md` (repository root) — permanent engineering rules.
2. [NATIVE_BACKEND_PLAN.md](NATIVE_BACKEND_PLAN.md) — authoritative
   architecture, roadmap, milestone dependencies (§§0–23, §24 acceleration).
3. [CURRENT_STATE.md](CURRENT_STATE.md) — concise live status and blockers.
4. This file — procedures. [DECISIONS.md](DECISIONS.md) — dated decisions and
   rejected approaches.

Superseded/historical (do not treat as current): `MILESTONES.md` (M1–M6,
frozen per its own header), `MODERNIZATION_PLAN.md` (superseded by the master
plan), `PROGRESS.md` (upstream progress-tooling documentation, not a status
page), dated sections inside older memos. Runtime evidence, RE databases and
proprietary artifacts live in private persistent storage outside this repo
and are referenced by identifier only.

## 1. Build

- **Development (fast path):** dependency-precise incremental builds. See
  [BUILD_ACCEL.md](BUILD_ACCEL.md) for the fast targets, measured
  before/after timings and the rationale (historically a 9–15-TU change
  triggered ~413 PRX links + ~413 NID patches; that fan-out is the defect
  being removed). Use the build lock and never build while a game process
  is running:

  ```bash
  pgrep -f '/run/app[.]elf$'   # must be empty before building
  export NOBLE_BINDS="/home/reng/arch-work/AnyKyty-Kleiner:/work/src /home/reng/arch-work/noble-linux-pristine:/work/linux-pristine /home/reng/arch-work/noble-ccache:/ccache"
  flock /mnt/hdd/anykyty-test/phase8-20261208/build.lock \
    /home/reng/arch-work/noble-run.sh sh -c \
    'cd /work/linux-pristine/core/kyty && cmake --build . --target kyty_gpu_bundle --parallel 8 && cd /work/linux-pristine && cmake --build . --target libs relinker --parallel 8'
  ```

  (Prefer the fast targets from BUILD_ACCEL.md once they land; the full
  `libs` target remains the production path.)
- **Production:** all four compiler configurations with ThinLTO/PGO as
  configured today, in the existing Ubuntu (noble) environment. Reserved
  for milestones, not per-wave iteration. If a production tree is stale,
  say so in CURRENT_STATE.md instead of silently validating against it.
- Measure clean vs incremental times for every build-system change and
  record them in BUILD_ACCEL.md and the run ledger.

## 2. Deployment (transactional, verified)

- Deploy **all** PRXs every build, plus the relinker when it changed — via
  `tools/deploy_transactional.py` (see [RUN_LEDGER.md](RUN_LEDGER.md)):
  stage, hash-verify against the build manifest/revision, atomic swap with
  rollback, refuse while the game is running, refuse stale artifacts.
- Exact artifact hashes of the deployed driver/relinker/app.elf are
  recorded in CURRENT_STATE.md and the run ledger. If deployed hashes do
  not match the revision under test, the experiment is void — redeploy,
  do not interpret results.
- The relinked `app.elf` is installed per experiment (L4 on/off) exactly
  as the A/B requires; back up the previous image first and record its
  hash. Baseline (no-redirect) and L4 images are never mixed within a
  comparison.

## 3. Debugging order (fixture-first)

1. **Isolated reproduction first:** capture/replay fixtures, synchronized
   differential tests (`core/kyty/graphics/native_backend/tests/`), host
   state-machine tests, relinker dry-runs. See the fixture workstreams in
   CURRENT_STATE.md. Every reproducible defect gets an isolated regression
   before another long game run, wherever technically possible.
2. **Targeted full-game run** for attribution: one hypothesis set per run,
   batched fixes per build, A/B controls (same revision/image/cache) for
   causal claims. Runner: `final/run_gameplay_input.sh <stamp> <seconds>
   <seed-base>` (private test tree); every `KYTY_*` variable must be on
   the harness allowlist (`run_bench_cache.sh` FORWARD_ALLOWLIST) or
   verified-inherited — preflight warns otherwise (RUN_LEDGER.md).
3. **Attribution:** op-timestamps, breadcrumbs, label traces, frame
   profile and kernel ring log from the same run, joined by run stamp.
   Counters are evidence only when their instrument is known-live (see
   audit §4, private). Never conclude from a single counter series.

Correctness invariants while debugging: never skip essential ops,
fabricate completion, weaken synchronization or bypass validation to get
past a wedge; preserve guest causality (defer/park dependents, let
independent guest work proceed). See [DEPENDENCY_CONTRACT.md](DEPENDENCY_CONTRACT.md).

## 4. Testing levels

| Level | What | When | Examples |
|---|---|---|---|
| Host differential | native module vs independent reference on captured/synthetic inputs | every module change | prefix scan suite (3,950 cases), meshlet suite |
| Fixture/regression | one blocker class, host-only model | before any long game run for that class | stale-args, producer/label ordering (acceleration milestone) |
| Activation state | evidence→activation transitions, persistence | activation logic changes | activationState tests |
| Relinker/L4 standalone | ABI, trampoline, output-equivalence | L4 changes | l4_standalone_tests, dry-run relinks |
| Full-game run | attribution + milestone verdicts | batched hypotheses, milestones | runs in private evidence tree, ledger-recorded |
| Production gate | four toolchains, ThinLTO/PGO, G1 900 s gate | milestones only | `rebuild_four` + gate900 runbook |

## 5. Subagent coordination

- Maximize productive concurrency (no model/provider restriction); assign
  by disjoint file/region ownership stated in the task. Two agents never
  edit the same file concurrently; shared registration files (e.g. test
  CMakeLists EOF blocks) are assigned to exactly one agent per round.
- Subagents research/implement/test offline by default and do not commit;
  main integrates diffs, resolves append conflicts, builds serially under
  the build lock, deploys transactionally and runs the (single, serialized)
  GPU workload.
- While a game run or build occupies the serialized resource, agents
  continue offline work: fixtures, decompilation, analysis, docs.
- Reassign completed agents immediately. Prevent duplicate assignments:
  check in-flight workstreams in CURRENT_STATE.md before launching.
- Desktop stability is a hard constraint: one game process at a time,
  bounded build parallelism, no resource spikes.

## 6. Evidence and checkpoints

- Every run is recorded in the machine-readable ledger
  (`tools/run_ledger.py`; schema in RUN_LEDGER.md): revision, artifact
  hashes, executable identity, forwarded config, cache fingerprint,
  counters, verdict, phase timings.
- At every verified checkpoint: update CURRENT_STATE.md (date, revision,
  hashes, evidence pointers, next actionable task), DECISIONS.md if a
  decision changed, and the master plan if roadmap/milestones changed.
  Commit and push publication-safe code + docs. Never commit proprietary
  bytes, dumps, traces or credentials.
- Phase timing (build / preparation / runtime / analysis /
  implementation-cycle) is measured per checkpoint; idle waiting and
  redundant re-runs are defects in the workflow, not inevitabilities.

## 7. Acceleration milestone (2026-12-12)

This workflow was introduced by the development-acceleration milestone
(master plan §24). Its acceptance criteria and live status are tracked in
CURRENT_STATE.md; the milestone completes only on measured evidence
(build/deploy timings, ≥3 blocker classes with isolated fixtures,
independently tested activation logic, A2 demonstrated by actual
guest-dispatch replacement, A3/A4 matched-control evidence) — not on
research reports alone.
