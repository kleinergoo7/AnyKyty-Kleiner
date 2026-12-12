# Decisions — AnyKyty-Kleiner experimental branch

Dated architectural decisions, rejected approaches and their reasoning.
Newest first. This file records *why*; the master plan
([NATIVE_BACKEND_PLAN.md](NATIVE_BACKEND_PLAN.md)) records the roadmap and
[CURRENT_STATE.md](CURRENT_STATE.md) records live status. Publication-safe:
identifiers (revisions, run stamps) only, no proprietary content.

## 2026-12-12 — Permanent documentation set; acceleration before expansion

- Adopt the five-document authoritative set: root `AGENTS.md` (binding
  rules), `NATIVE_BACKEND_PLAN.md` (architecture/roadmap), `DEVELOPMENT_WORKFLOW.md`
  (procedures), `CURRENT_STATE.md` (live status), this file (decisions).
  Rationale: audit found contradictory/stale guidance spread across
  historical memos; agents must read one ordered set at session start and
  update it at checkpoints instead of appending to superseded documents.
  `MILESTONES.md` (M1–M6) and `MODERNIZATION_PLAN.md` remain frozen
  references; `PROGRESS.md` is upstream tooling documentation.
- Introduce a development-acceleration milestone (master plan §24) before
  expanding the native backend further: fast dependency-precise builds,
  transactional verified deployment, isolated fixtures, separated
  evidence/activation, generation-aware dependency contract, run ledger.
  Rationale: the audit's dominant costs were the 413-PRX rebuild fan-out,
  stale-deployment evidence loss, and full-game-only debugging. Existing
  implementations, checkpoints and the L3/L4 architecture are preserved;
  no speculative whole-renderer rewrite.

## 2026-12-12 — PREFIX-ACT4: validated-mode mismatch conjunct (wave-27, `7462c206c5`)

- Run 6828 (stride 1, validated): gate opened, ACT3 routing fired 8+
  dispatches to the replace arm, but `replaced=0` — the arm's common
  conjunct still required `scan_shadow_mismatched == 0`, a counter the
  proven-artifact readback compare increments on exactly the validated
  samples (compared=8 mismatched=8 while validated_mismatch=0). In
  validated mode the conjunct now reads `validated_mismatch == 0` (the
  in-process reference is the adjudicator; the prestatus per-shape gate
  still applies). Strict/artifact-tolerant keep the shadow conjunct.
  Generalize carefully: argsgen/visibility gates carry the same shape
  and were not part of A2.

## 2026-12-12 — PREFIX-ACT3: gate-open routing (wave-26, `10ff9b7fbc`)

- Once the validated evidence gate is open at entry (validated ≥ 8,
  validated mismatch = 0, validated mode), a stride-sampled prefix dispatch
  routes to the REPLACE arm instead of shadow. Rationale: stride coupling
  made replacement unreachable — stride 1 samples everything (run 6818:
  validated=9, replaced=0) and stride >1 runs died before evidence accrued
  (6819/6820/6827: validated 0–2). The replace arm re-checks its own
  evidence and per-shape prestatus gate; routing is a hint, never a bypass.
  Strict mode is byte-identical (gate never opens there).
- FB3C-P11-REVIEW breadth rule: the cpu_args no-evidence escape requires
  the range snapshot to be literally only the args range (`total == 1`),
  not merely `required == 0` — write-only/DMA/extended ranges can remain
  and be read via BDA.

## 2026-12-11 — L4 import placement and experimental status (wave-25)

- The appended GOT import slot is placed in the validated zero-fill tail,
  never inside a −1-terminated pointer table: the csu init-walker terminator
  alias meant the loader-written native address was *called as a
  constructor* (explaining native counter with original entry bytes and
  L4-only terminates). Planner now refuses candidates that are relocated,
  PLT-targeted, non-zero-filled, RIP-referenced or inside terminated
  tables, and proves GOT == decode of its own entry patch.
- Evidence (run 6826): 2,816 successful native descriptor-packer calls,
  0 fallbacks, no L4 terminate, 5,587 frames — but a later SIGSEGV after
  GPU VM faults and no matched L4-off control yet. Invocation counters are
  not correctness proof (run 6822: bogus descriptor, out-buffer unchanged
  on the fallback path). A3/A4 therefore require matched on/off runs plus
  output-equivalence fixtures.
- L4 remains experimental, env-gated, default OFF, reversible.

## 2026-12-11 — Prefix compare artifact resolved (A1)

- The multi-wave A-region shadow-compare mismatches were a measurement
  artifact: independent replay of a synchronized in-game capture matched
  the native formula on all 64 words (run 6816, PASS 0/64), and the guest
  snapshot was proven to be pre-state. Lesson adopted as policy: isolated
  synchronized differential harnesses outrank in-game shadow heuristics;
  every future reproducible defect gets an isolated fixture first.

## 2026-12-10/11 — FB3C freshness policy (P1–P11)

- Armed-latch freshness with per-range GPU-proven ticks (upload and GPU
  completion are separate domains); the indirect gate requires *all*
  required ranges fresh (no vacuous `required == 0` pass except the
  documented cpu_args edge, narrowed 2026-12-12 above); `cpu_args`
  excludes only the args range, never disarms the whole gate
  (run 6820 bypass). Rejected: timestamp-recency alone — a recent writer
  is not a completed producer of the required generation.

## 2026-12-11 — Version-aware identity, never bare addresses

- Engine functions are identified by masked fingerprint + call-graph
  context, bound to executable identity. Bare return-address constants go
  stale across builds and silently made evidence gates unsatisfiable.
  Validation records (acceleration milestone) bind executable identity,
  implementation revision, input shape and device configuration for the
  same reason.

## 2026-12-09 — Frozen reference renderer; native work isolated

- The original renderer is frozen as the correctness reference (tag
  `checkpoint/original-renderer-frozen-2026-12-09`); native execution work
  lives in `core/kyty/graphics/native_backend/` plus narrow, marked hooks.
  Effort allocation ~70% L3 / 20% L4 / 5% L2 / 5% L1-shared; activate
  existing modules before new prototypes. L5 (full engine reconstruction)
  is out of scope.

## 2026-12-09 — Licensing and privacy boundaries

- GPL-3.0 references (e9patch, Unleashed/Zelda64/N64ModernRuntime) are
  architectural reference only — no code copied. Reusable per audit:
  shadPS4 (GPL-2.0-or-later), frida-gum (wxWindows 3.1), VMA /
  meshoptimizer / GPUPrefixSums (MIT). Public repository contains only
  independently written code and publication-safe documentation;
  proprietary game artifacts, dumps and RE evidence stay private.

## Rejected / abandoned approaches

- **RADV_DEBUG dumpib/hang debugging:** env was not forwarded by the
  harness, and once forwarded Mesa ignored it or hung imply syncshaders
  (0 frames). Abandoned as an instrument for this target; op-timestamps +
  breadcrumbs + capture/replay are the supported path.
- **Blocking guest dependents to stop wedges:** breaks guest CPU causality
  and crashes the guest (runs 6796/6806). Replaced by defer/park semantics
  that preserve independent guest progress.
- **Clamping/sanitizing stale indirect data to keep dispatching:**
  rejected — sanity-skip/block with evidence instead; fabricated inputs
  hide the producer defect and corrupt attribution.
- **Bare-RA evidence gates:** rejected (see 2026-12-11 identity decision).
- **Measured PM4 elimination claims from shadow counters:** rejected —
  a module in shadow/classification mode eliminates 0% PM4; only actual
  replaced dispatches count (master plan §22.1 metrics).
