# Dependency contract (DEP-CONTRACT): freshness / taint / deferred execution

Workstream: DEP-CONTRACT (consolidate freshness/taint/dependency handling into a
generation-aware producer/consumer contract; eliminate proven bypasses).
Base: HEAD `10ff9b7fbc` (wave26 incl. PREFIX-ACT3 + FB3C-P11-REVIEW).
Audit input: `/mnt/hdd/anykyty-test/phase8-20261208/audit-20261212/05-blockers.md`
§5.3/§5.4/§5.5 (runs 6796–6826). Edits this round: **only**
`core/kyty/graphics/host_gpu/renderer/renderCompute.cpp` freshness regions
(FB3C / DispatchIndirect / thin call sites / replay tails, marker
`// ACCEL-DEP`) and this document. **No build was run** (builds are serialized
by the owning session after run 6828); all line numbers below are post-edit
unless marked pre-edit.

Evidence tags: **CONFIRMED** = directly observed in a named run/log or proven
by code reading with the site named; **HYPOTHESIS** = consistent with evidence
but not discriminated (discriminating experiment named). "Code-CONFIRMED"
means the bypass exists in the code as cited; it does **not** claim a named
wedge was caused by that exact path unless a run line says so.

---

## 1. The contract (as implemented after this round)

Vocabulary. A **producer** is any dispatch (or CPU upload, or native-replace
op) that writes a guest range. **Consumer** reads that range. There is no
explicit generation counter anywhere in the host today (see §4/B7); the
implemented proxy for "current completed generation" is the pair
(proven tick, registry/confirmation state):

```
Producer(gen, completion_tick)
  gen             = the data generation in a range, as identified by the
                    last execution-proven GPU write to that range.
  completion_tick = LatestProvenGpuWriteTick(range, gpu_only) != 0
                    (bufferCache.h:339): bitmap-drain, fence-proven, or
                    PROVEN-BY-EXEC dispatch-success stamps only
                    (FB3C-P2). Upload stamps live in a separate domain
                    and never count while a gate is armed (FB3C-P7/P8).
                    NoteProvenWrittenBuffers stamps ONLY at recorded-
                    dispatch success tails (renderCompute.cpp:1343ff);
                    binds, clamps, refusals and blocked attempts stamp
                    nothing.

Consumer(range set R, args range A)
  may execute an indirect dispatch only when, for every required range
  r in R (below) AND for A when GPU-args:
      proven_tick(r) exists AND now - proven_tick(r) <= freshness window
  (default 4096 ticks, KYTY_FB3C_FRESHNESS_WINDOW_TICKS, clamped 1..2^20;
  renderCompute.cpp:1706ff), AND no unconfirmed skipped-producer key
  intersects R+A whose generation the consumer would read. Tick recency
  alone is NEVER sufficient from a non-proven domain (no writer
  timestamps, no upload stamps, no bind/obtain records).

Required ranges R (FB3C-P9, Fb3cCollectRangeEvidence :6858)
  (1) bound buffer sources of BufferResources the shader READS;
  (2) the guest args range for classic indirect (GPU-args only);
  excluded: DMA reach windows, extended-stage ranges, write-only bound
  sources (no prior tick by construction). All-range conjunction:
  writer_tick = min over R, forced 0 on any gap (:6936 pre-edit numbering;
  Fb3cCollectRangeEvidence body).
  Args exclusion: ONLY for cpu_args (FB3C-P11: host-validated mirror
  words, entry predicate at DispatchIndirect :9588 pre-edit), and the
  no-evidence escape applies ONLY when required==0 AND snapshot
  total==1 (FB3C-P11-REVIEW, :9890ff pre-edit). Bound read ranges stay
  required for cpu_args (run 6820 e7a0).
  fb3c (kVisibilityGuestShaderHash) additionally requires its SRT-segment
  GPU-only tick (FB3C-P6/P7) AND the same all-range conjunction
  (FB3C-P10, gate :7520ff pre-edit).

Arming. The freshness arm is active only in the dep-starved regime:
env on (KYTY_FB3C_FRESHNESS_RELEASE, default on; exactly "0" = legacy)
AND (skipped-producer registry live at snapshot OR the per-function
armed latch fresh within the same window) (FB3C-P6 latch
DispatchIndirectThreads :7195ff; FB3C-P8 latch DispatchIndirect
:9873ff). Disarmed = legacy non-intersection/tick behaviour, unchanged
by this round.

Confirmed arm (dep-blocked consumers). A dispatch intersecting live
skipped-producer keys releases only if every other intersecting key is
replay-confirmed AND pass-equivalent retained-record guards hold
(FB3C-P2/P3/P4; own key excluded from the confirmed test only).

Pipeline availability. Unavailable pipeline must DEFER, never
skip-as-executed and never fabricate completion:
  - live paths: retain (if replay enabled) + NoteProducerSkipped +
    skip; the guest submission completes without the work (known
    §5.7 hazard, see B8/barrier in §4) but downstream consumers are
    gated by the registry, so the skip is at least visible host-side;
  - replay pass: pipeline absent = requeue/park the record
    (ProducerPass, :11640ff post-edit), never drop, never confirm.
  - ACCEL-DEP additions park the same way (retained store / fall-through
    to the gated full path); the guest thread is never blocked. Guest
    causality follows LABEL-PARK (graphicsRun.cpp:2900ff): only the
    parked queue front waits, predicate-gated; independent queues
    proceed. Direct dep-blocking stays OFF (taint-not-block) per the
    6759/6761 vs 6762 A/B (§5.7) — see B6.
```

ACCEL-DEP additions this round (all `// ACCEL-DEP`):

1. `AccelDepCollectSnapshotEvidence` (:6957): snapshot-decoded version of
   the P9 required-range conjunction for paths without
   `PreparedBindings` (replay tails, thin-resolved decline). GPU-only
   ticks, same window, same cpu_args args exclusion.
2. Replay indirect tails (ProducerPass, :11920ff): before
   `DeferredReplayValidateRecord`, indirect producer/consumer records
   must pass (1) while the registry is live — consumers: all read
   ranges + GPU args; producers: GPU args only (bound inputs already
   seq-ordered by readiness/taint; bound outputs have no prior tick).
   Missing evidence parks (budget-free requeue), never executes/drops.
3. Replay consumer generation re-check (ProducerPass, :11577ff): live
   skipped-producer keys intersecting `dep_ranges` at execution time
   park the consumer unless the key was stamped in `blocked_by` at
   capture AND is currently replay-confirmed (own key excluded).
4. Thin-resolved indirect decline (DispatchIndirect call site, :10298):
   while armed, missing (1) evidence declines thin-resolved execution
   to the FB3C-gated `record(input_info,0)` path.
5. Early-thin deferral at both call sites (DispatchDirect :4719,
   DispatchIndirect :9701): while the registry is live, skip
   `TryThinDispatch` entirely (full path taints/gates), instead of
   editing `renderThin.cpp` (outside ownership).

---

## 2. Inventory: every path that can execute a compute dispatch

Columns: (a) generation/version check, (b) genuine producer completion
(proven tick / confirmation — not writer recency), (c) pipeline
availability → defer-not-skip. "—" = not applicable / not checked.

| # | Path (entry → execute) | (a) gen/version | (b) producer completion | (c) pipeline-unavail. | Verdict |
|---|---|---|---|---|---|
| 1 | Live Direct, full record lambda `DispatchDirect` (:4632, lambda :4831, `vk_buffer.dispatch` :6499) | none | **No**: executes on skipped-producer inputs, registers taint (:4892). Deliberate taint-not-block (B6) | retain if replay-on + `NoteProducerSkipped` (:4865) | By-design exception, §5.7 HYPOTHESIS |
| 2 | Live Direct, early thin `TryThinDispatch` call (:4722) → bound arm renderThin.cpp:268ff dep-decline :388; plain arm :486-556 | bound: descriptor re-validation (`ValidateBoundStageResources`); plain: none | bound: registry-intersection only (legacy); **plain: none at all** | thin hit implies pipeline exists (learned); miss → full path | **B4 CONFIRMED code** → fixed at call site (ACCEL-DEP #5) |
| 3 | Live Direct, thin-resolved (:6609) → renderThin.cpp:817, dep-decline :913 | snapshot resource validation | registry-intersection only; non-intersecting drift executes (matches #1 direct contract) | miss → full path | Consistent with #1; no tick arm by design |
| 4 | Live Direct native arms: prefix-scan replace (:5629), argsgen replace (:5700), linear-copy/meta/fill (:4686,:4800) — inside #1 after taint decision | own evidence gates (shadow K, RA, validated counts; region ~2805 untouched) | inherits #1 (no freshness gate); replacement stamps nothing proven (guest suppressed) | native pipeline own gate; failure → guest dispatch | Inventory only (prefix region forbidden); see §4 note |
| 5 | Live IndirectThreads full (:6996; snapshot :7213; gate :7628; guest `dispatchIndirect` :9263) | SRT segment resolution (fb3c) + P9 ranges | **Yes**: GPU-only proven tick, all-range conjunct, confirmed arm (P1–P11) | retain + register (:6975ff / taint :7307); freshness-only blocks not retained (guest re-issue) | Reference implementation |
| 6 | Live Indirect full (:9655; snapshot :9895; gate :10127; `dispatchIndirect` :10213) | P9 ranges + args | **Yes**: same predicate, cpu_args=args-excluded-only (P11/P11-REVIEW) | same as #5 (:9760ff) | Reference implementation |
| 7 | Live Indirect early thin (:9704) → bound arm only (plain arm refuses indirect, renderThin.cpp:486) | bound re-validation; `bound.args_addr` equality (:304) | registry-intersection only — **no tick arm** (drift executes) | miss → resolve/full path | **B4** → fixed at call site (#5) |
| 8 | Live Indirect thin-resolved (:10323) → renderThin.cpp:817 | snapshot validation | registry-intersection only — **no tick arm**, returns before FB3C gate | miss → `record(,0)` (:10340ff) | **B3 CONFIRMED code** → fixed (#4) |
| 9 | Direct native prefix arms in thin (renderThin bound :409-462, resolved :995-1051) | own gates | after thin's own dep-decline (intersection only) | n/a (native) | Inventory; inherits #2/#3 declination, now also #5 deferral |
| 10 | VIS native replace inside #5 gated else-branch (:9245 `vis_replaced=true`, suppresses guest :9263) | host SRT ident + desc validation (own gates) | **Inside FB3C gate**: only reachable when `fb3c_blocked==false` | guest pipeline already resolved (#5) | Correctly gated; no change |
| 11 | Deferred replay ProducerDirect tail (:10581; `dispatch` :10668) via ProducerPass (:11152) | snapshot validation (12B probes, word equality n/a direct) | seq-scoped readiness vs earlier retained producers; live-only keys taint-not-block (DEFER-PASS-FIX 6798 deadlock break) | **Park**: pipeline absent → requeue keep (:11640ff) | By-design; direct exception as #1 |
| 12 | Deferred replay ProducerIndirectThreads tail (:10712; `dispatchIndirect` :10815) | validate: args backing probe only (:10560ff) | readiness as #11 for bound inputs; **args generation unchecked** | park as #11 | **B1 CONFIRMED code** → fixed (#2, args-only) |
| 13 | Deferred replay ProducerIndirect tail (:10853; `dispatchIndirect` :10964) | cpu_args: live-freshness + word-equality + Fits (validate :10409ff); GPU-args: 12B probe | as #12 | park as #11 | **B1** → fixed (#2) |
| 14 | Deferred replay ConsumerIndirect{,Threads} tails (same tails via pass switch :12005ff) | as #12/#13 | latch = `blocked_by` keys confirmed + no retained producer/earlier record (pass :11270ff, re-check :11550ff); **no tick evidence, no new-generation-key check** | park as #11; tail failure keeps record | **B1+B2 CONFIRMED code** → fixed (#2 reads+args, #3 new-key) |
| 15 | Guest-side park: LABEL-PARK `ParkResumeReady` (graphicsRun.cpp:2900), `UnparkReadyLocked` (:2951), CP loop (:3050ff) | n/a (labels, not ranges) | predicate = probe/exec-seq/flip state — genuine completion, never fabricated | n/a | Reference defer mechanism; unchanged (other module) |

Pipeline-missing live capture sites (all in owned file): Direct
:4823ff, IndirectThreads :6975ff, Indirect :9672ff — retain only when
`KYTY_DEFERRED_REPLAY=1` (default **off**, :1742) and, for consumers,
`KYTY_DEFERRED_REPLAY_CONSUMERS=1` (default off, :1750). Registration
(`NoteProducerSkipped`) is unconditional. See B8.

---

## 3. Confirmed bypasses: verdicts

Run evidence base (§5.3): wedges named 6798 fb3c, 6807 fb3c, 6808 e7a0,
6811 817d, 6814 b1cb4fca, 6819 fb3c (`ranges_required=5
ranges_with_tick=2 ranges_missing=3` released pre-P10), 6820 e7a0
(cpu_args disarm, pre-P11). Each named mechanism was fixed in turn by
P1–P11; P1–P11 semantics are preserved verbatim by this round (no live
gate lines changed).

### B1 — Indirect replay tails bypass the freshness gate. FIXED (code-CONFIRMED; wedge attribution HYPOTHESIS)

Evidence: audit §5.3 "Replay tails bypass the gate by design";
tail comments pre-edit `DeferredReplayRecordIndirectThreads`
"dependency-block gate … skipped" (:10687 pre-edit) and
`DeferredReplayRecordIndirect` "dep-block gate skipped" (:10832
pre-edit); `DeferredReplayValidateRecord` GPU-args check was only a
12B `TryReadBacking` probe (:10560ff post-edit) — any stale-generation
grid passes. ProducerPass readiness covers bound inputs vs *retained*
producers only; the args range is not in producer `dep_ranges`
(capture stores `ProducerRangesOfStage` bound ranges, no args append),
so a GPU-written args generation was never ordered at all.
Fix: ACCEL-DEP #2 (ProducerPass :11920ff) — park indirect replay
records lacking proven-tick evidence while the registry is live.
Residual: arming is registry-live-now only; the live gates' per-function
armed latches (P6/P8) are function-statics in the two live functions
and not visible in the pass. Smallest next step: hoist one shared
file-static latch next to `Fb3cFreshnessReleaseEnabled` (:1698) and
have all three sites update/read it (touching P6/P8 sites — do with a
run A/B, not speculatively).

### B2 — Consumer replay latch ignores producer generations skipped after capture. FIXED (code-CONFIRMED)

Evidence: `latch_eval` (pass :11270 post-edit) and the execution
re-check (:11550ff) quantify only over `blocked_by`, stamped at
capture. A key first skipped after capture (or re-registered after
latching, live-only, no retained record) intersecting `dep_ranges`
was invisible; the tail then executed on its unwritten generation.
Fix: ACCEL-DEP #3 (:11577ff) — execution-time
`SkippedProducerKeysIntersecting(dep_ranges)` generation re-check;
unconfirmed non-stamped keys park the record (TTL/dep-expire bounds).

### B3 — Thin-resolved indirect executes without the FB3C tick arm. FIXED (code-CONFIRMED)

Evidence: renderThin.cpp:913 decline is `SkippedProducerIntersects`
only (legacy non-intersection release — the 6798 drift disease); on
success `DispatchIndirect` returned at the thin-resolved site before
the record lambda's FB3C snapshot/gate existed. Fix: ACCEL-DEP #4
(:10298) declines to `record(,0)` on missing snapshot evidence.

### B4 — Early thin: plain arm has no dep check; bound arm has no tick arm. FIXED at call sites (code-CONFIRMED)

Evidence: renderThin.cpp plain-plan Direct arm (:486-556) dispatches
with no skipped-producer query and stamps nothing (documented
PROVEN-BY-EXEC2 gap :546-551); bound arm declines only on registry
intersection (:388, :913 resolved). Fix: ACCEL-DEP #5 defers early
thin at both renderCompute call sites while the registry is live.
Residual (documented barrier): inside `renderThin.cpp` the arms remain
legacy when the registry is *not* live at the call instant (snapshot-
instant hole, same class P6's latch closed for indirect). Smallest
next step (renderThin owner): capture read ranges at learn time
(`BoundBufferSpec` renderThin.cpp:43 has `written` only, no `read`
flag) and apply `AccelDepCollectSnapshotEvidence`-equivalent
evidence in both arms; then the call-site deferral can be retired.

### B5 — `required==0` breadth fallback in Fb3cCollectRangeEvidence. HYPOTHESIS / barrier — not changed

(:6938ff post-edit, pre-P9 max-over-ranges over snapshot `ranges`.)
Code-visible: with no attributable read range, one fresh range
releases (the P9 disease in miniature). But P10-REVIEW explicitly
blessed vacuous `required==0` freshness for fb3c (SRT tick governs),
and no run names this fallback. Changing it to all-snapshot-ranges
conjunction would require ticks on DMA-window/extended ranges that
may legitimately never carry one (permanent false-block risk the P9
class exclusions exist to avoid). Next step: count/log armed
`required==0` releases for one run; only then decide.

### B6 — Direct full path executes on skipped-producer inputs (taint-not-block). By-design exception — not changed

Evidence: Direct record lambda registers taint and executes (:4892);
direct dep-blocking was reverted after 6759/6761 guest crashes vs
6762 ring A/B (§5.7, confounded by construction) and 6796/6806
hash-resolve crashes. This round does **not** block direct dispatches
or the guest thread. Thin direct arms now defer to this same full
path while the registry is live (#5), which also restores taint
registration the plain arm skipped — no stricter than full direct.
Next step is the §5.7 trace (skipped range → consumer → hash-resolve
key), owned outside the freshness regions.

### B7 — Tick ≠ generation: content is not validated. CONFIRMED mechanism / barrier

A fresh proven tick proves *a* write executed, not that the bytes are
the consumer's generation (§5.4: O1/O2 content checks are log-only;
e119 is a pure block copy with no generation word, SRC provenance
unverified). No per-allocation generation counter exists in the
proven-tick domain (`bufferCache.h:319-339`, outside ownership).
Barrier + smallest next step: stamp `(range → (tick, producer_seq))`
at `NoteProvenWrite` and require `producer_seq ==` the sequence the
consumer's submission epoch expects; until then the contract's
"generation" is exactly (tick freshness ∧ registry ∧ confirmation),
as implemented. e119 additionally needs a pre/post diff check, not
equality (audit §5.4).

### B8 — Pipeline-missing live work is drop-not-defer by default. CONFIRMED config / barrier

`DeferredReplayEnabled` defaults off (:1742, env `=1` required) and
consumers default off (:1750). With replay off, a `!compiled`
dispatch registers its skipped ranges (consumers gate correctly) but
is never re-executed — the guest submission completes without the
work (the §5.7 "fake-complete" hazard; watchdog §5.5 is downstream).
No code change this round: flipping defaults without a run A/B would
conflate this contract with the 6796/6806 causality question.
Smallest next step: one evidence run each with
`KYTY_DEFERRED_REPLAY=1` and `+KYTY_DEFERRED_REPLAY_CONSUMERS=1`
(both already plumbed; consumer replay now passes B1/B2 same-contract
checks), comparing wedge/skip/watchdog signatures.

### B9 — Tainted producer-replay stamps proven ticks. HYPOTHESIS — documented, not changed

Replay tails stamp `NoteProvenWrittenBuffers` (:10677,:10821,:10971)
even when `inputs_tainted`, while the pass suppresses *confirmation*
for tainted records (:12160ff). PROVEN-BY-EXEC defines proven =
"dispatch recorded", and downstream tick-arm release additionally
requires non-intersection with the taint registration the pass makes,
so no run evidence names a release through this path. Changing tail
stamp semantics needs pass→tail plumbing (tail signature lives in
render.h, outside ownership). Next step: grep one run for an armed
tick-arm release whose writer tick equals a tainted replay tick.

---

## 4. Risks and projected run signature (no build run this round)

Risks:
- R1 (false park): B1 consumer check requires proven ticks on read
  ranges; a BDA-only producer (no bitmap/fence/PROVEN-BY-EXEC stamp)
  can park a consumer replay until TTL drop. Bounded: consumer
  replay is default-off; park never blocks the guest thread.
- R2 (thin throughput): ACCEL-DEP #5/#4 fire only while the
  skipped-producer registry is live (dep-starved regime); healthy
  regimes are byte-identical except one registry query per
  Direct/Indirect entry. Expected: thin counters dip in starved
  windows, full-path FB3C lines (`blocked`/`released-evidence`)
  absorb the same dispatches.
- R3 (latch gap, B1 residual): registry-live-now arming can miss a
  just-pruned registry the live P6/P8 latches would still arm
  against. Fail-open only in that narrow window; documented.
- R4 (compile risk): no build was run per instructions. Types were
  verified by inspection against `ShaderModule.info :
  CompiledShaderInfo` (pipelineStoreTypes.h:33),
  `CompiledShaderInfo.info : ShaderInfo` (ShaderIR.h:1030), and the
  existing call patterns at Fb3cCollectRangeEvidence/ValidateRecord.
  First build may still surface a trivial error; treat as mechanical.

Projected signature on the next evidence run (6829+), vs 6826-class
baselines, if the contract holds: (i) new `[accel-dep]` lines only in
registry-live windows — `thin-resolved-indirect declined`,
`consumer-replay parked … new-live-producer-key`, `replay parked …
proven-tick-missing` (throttled first-16/%64 like neighbours);
(ii) no new fb3c/e7a0 wedge attributed to a replay or thin op-ts name
(`dispatch-indirect-threads`/`dispatch-indirect` replay pairs now
park before recording); (iii) `[fb3c-freshness] blocked` counts may
rise slightly as thin-declined indirects reach the gated record path
instead of executing thin — that rise is the bypass closing, not a
regression, and must be read together with (i); (iv) no change
expected when `KYTY_FB3C_FRESHNESS_RELEASE=0` (legacy escape covers
all ACCEL-DEP checks) or when the registry never goes live.
Discriminator for B5/B9: add counters only if (i) shows repeated
`required==0`/tainted-tick releases in the same run.

Suggested A/B (owning session, after serialized build): standard
600s seed-base-10 run, then the same with
`KYTY_DEFERRED_REPLAY=1 KYTY_DEFERRED_REPLAY_CONSUMERS=1`; compare
`[accel-dep]` parks, fb3c-freshness blocked/released, op-ts wedge
candidates, and watchdog label-wait lines (§5.5 signature must not
worsen — parks are host-side retained records, never guest waits).
