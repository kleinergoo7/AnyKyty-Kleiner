# PRIVATE — SCRUB-REQUIRED BEFORE ANY COMMIT/PUBLICATION

**This document contains guest virtual addresses (VAs) recovered from the
private dump. The main agent must scrub every VA (replace with
`<guest-va>`) and every dump-derived offset before any commit, push, or
publication. Do not commit this file as-is.**

# L3-ENC — enclosing engine routines for the hot inline-PM4 operations

**Status:** implementation-oriented RE only. No renderer code edited, no GPU
run, no tree build by this workstream. Small offline Python/Capstone
analysis tools under `/tmp/opencode/l3enc/` (`analyze*.py`, `out*.txt`),
read-only against `/mnt/hdd/ps5_dump_gta/`.
**Ownership:** this file only (`docs/dev/experimental/l3/ENCLOSING_ROUTINES.md`).
**Inputs:** `ENGINE_FUNCTIONS.md` (A-report, VA-scrubbed),
`NATIVE_BACKEND_PLAN.md` §13, `CLASS_R_DEEPDIVE.md`, `PM4_COUNTERS.md`,
AGC tap logs + breadcrumbs in `/mnt/hdd/anykyty-test/phase8-20261208/gameplay/`.

## 0. Terminology — L3 vs L2 (read first)

Per §13 Amendment: **L3 = intercept engine functions** (guest RAGE pass
routines / their AGC-builder call sites, *before* AGC/PM4 packet generation).
**L2 = host-executor pattern-matching** (recognising a PM4 packet/shader
hash at CP/executor resolution and substituting a native op). Everything in
this doc is ranked by where it sits on that axis:

- **Shim-builder hook (true L3-adjacent):** the host `libSceAgc` builder
  implementations (`sceAgcCbDispatch` etc.) are entered by guest code via
  PLT stubs. Hooking the builder entry intercepts the *engine call* with
  full arguments and the guest return address, **before any packet is
  generated**. This is the earliest host-side point that still sees engine
  semantics.
- **Guest-block patch (true L3, last resort):** patching the guest dispatch
  block itself. Requires per-block attribution + dump/ROM stability proof.
- **CP/executor hash match (L2 placement, L3 semantics):** matching shader
  hash + descriptors at `RenderExecutor` resolution. Available today;
  promoted to L3 only in semantics, not in placement. Stated explicitly
  wherever used below.

## 1. Ranked summary

| Rank | Target | Enclosing routine (guest VA, byte-verified) | Confidence | Best interception | PM4 eliminated / call (projected, §6) |
|---|---|---|---|---|---|
| 1 | Prefix-sum `817d9d2f8e73938d` (1×1×1 direct) | Dispatch-block cluster `<guest-va>–<guest-va>`: repeating blocks `stub33,stub56,stub34,[stub67+stub61 \| stub30],stub66,stub50`; direct-1×1×1 blocks at `<guest-va>`, `<guest-va>`, `<guest-va>`. Fallback: generic wrapper `<guest-va>` (tail-jmp stub30) with 70 imm-1×1×1 callers. Per-block attribution to 817d **not** proven (no cp-origin capture) | Medium (cluster), Low (per-block) | Shim-builder hook on stub30 builder (RA = guest block) → then hash-gated native scan | 1 dispatch (5 dw) + block binds ≈ up to ~30–40 dw/call; ~1×/tick |
| 2 | Visibility `fb3ca6c727da6121` (indirect-threads) | Same `0x893` cluster indirect blocks (stub61 at `<guest-va>,<guest-va>,<guest-va>,<guest-va>,<guest-va>,<guest-va>,<guest-va>,<guest-va>`), **or** Acb blocks in `0x935` region (stub39 at `<guest-va>,<guest-va>,<guest-va>,<guest-va>`), **or** wrapper61b `<guest-va>` (4 aligned-verified callers) / wrapper61a `<guest-va>` (111 callers) | Low–Medium | Shim-builder hook on stub61 **and** stub39 builders (capture both, attribute by hash at submit) | 1 indirect dispatch (3 dw + 4 dw base-set) + binds/call; bursts of 2–7 on affected ticks |
| 3 | Family indirect args → `6f9e978243267b71` draws | **Not found.** No PLT stub, no direct E8 from any p5 segment, no static pointer in exe segs 0–6, no packet-header immediates in exe seg0 for `sceAgcDcbDrawIndirectMulti` (lib `<guest-va>`). Emission is inline-computed or runtime-pointer-resolved. Nearest verified siblings: stub64 single-draw template functions (17 enclosing candidates listed in §4) | High (negative, scoped §4.1), Low (candidate area) | Host-side at `DrawIndirectMulti` resolution (L2 placement) + producer-priority scheduling; guest RA capture for opcode `0x2c` as the attribution step | Producer chain ≈6 dispatches/burst; family draws ≈24/group (up to ~75 in wedge burst) |

## 2. Method and verified primitives

All VAs below were re-derived this stream from the dump (A-report VAs are
scrubbed) and byte-verified in `verify_plt.py` + `/tmp/opencode/l3enc/`:

| Primitive | Verification |
|---|---|
| PLT base `<guest-va>`, 84×16 B stubs; GOT `<guest-va>` | `verify_plt.py`: 84/84 decode; 2,403 E8 sites/83 stubs; abort stub `<guest-va>` anchor |
| stub30 `<guest-va>` → lib `<guest-va>` (`sceAgcCbDispatch`, op `0x15`, 5 dw) | GOT + lib header imm `<guest-va>` @`<guest-va>`; 88 E8 + 1 tail-jmp |
| stub61 `<guest-va>` → lib `<guest-va>` (`sceAgcDcbDispatchIndirect`, op `0x16`, 3 dw) | GOT + lib imm @`<guest-va>`; 17 E8 + 2 tail-jmps |
| stub39 `<guest-va>` → lib `<guest-va>` (`sceAgcAcbDispatchIndirect`, op `0x16`, 4 dw) | GOT; 21 E8 sites |
| stub64 `<guest-va>` → lib `<guest-va>` (`sceAgcDcbDrawIndirect`, op `0x24`, 5 dw) | GOT; 17 E8 sites, all preceded by stub67 |
| stub67 `<guest-va>` → lib `<guest-va>` | 16 B-packet builder (emulator `SetBase*DispatchIndirectArgsGetSize()=16`); used as (buf,1,base) before stub61/stub64 — "base-indirect-args setter" |
| stub33 `<guest-va>` → `<guest-va>`; stub34 `<guest-va>` → `<guest-va>`; stub56 → `<guest-va>` (op `0x63`, 5 dw); stub50 → `<guest-va>` (op `0x58`, 8 dw); stub66 → `<guest-va>`; stub65 → `<guest-va>` (op `0x25` indexed indirect draw); stub69 → `<guest-va>` (op `0x26` SetIndexBuffer); stub70 → `<guest-va>` (op `0x13` SetIndexCount) | GOT + lib header-immediate decode (`analyze11.py`) |
| `sceAgcDcbDrawIndirectMulti` lib body `<guest-va>` (ret `<guest-va>`) | imm `<guest-va>` @`<guest-va>`, `<guest-va>` @`<guest-va>` |
| Submit funnel stub4 site `<guest-va>`, return `<guest-va>` | packet on stack `lea rdi,[rbp-0x40]; mov [rbp-0x40],rdx; mov [rbp-0x38],r15d; mov byte [rbp-0x34],0; call stub4` — matches AGC tap `caller_pc=4933910=<guest-va>` in 1085/1085 taptest submits |

Call-site decoding used backward-aligned Capstone (`analyze2.py`): for each
E8 site, every start in `[site-0x40,site)` is disassembled forward and only
streams landing exactly on the site are accepted. Raw byte-scan E8 hits
that fail alignment (e.g. the trio "callers" `<guest-va>/<guest-va>/<guest-va>`
for `<guest-va>/<guest-va>/<guest-va>`, and those three addresses themselves as
function starts — mid-instruction bytes, no prologue/int3) are **rejected**
in this doc. Function entries are only claimed where a `push rbp; mov rbp,rsp`
prologue follows an int3 run (wrappers) or alignment is otherwise proven.

## 3. Target 1 — prefix-sum enclosing routine (`817d…`)

### 3.1 Runtime context (breadcrumbs)

`input-<guest-va>/bc-1796866016.txt:278–338` (ticks 36960–36986): every tick
emits `05dc60d7ff9e4fce` ComputeIndirect (`flags=0x4282`, indirect-threads
class) then, in the same or next submit, `817d9d2f8e73938d` direct
`flags=0x2280 dim=1x1x1`, then SUBMIT. Cadence ≈1 ms/tick. So the enclosing
guest routine emits an indirect-threads dispatch **and** the 1×1×1 direct
dispatch adjacently, once per tick. (Shader semantics, resources and bounds
are as in A-report §2 — unchanged; not repeated here.)

### 3.2 Dump call-graph (stub30 upward)

- **Direct stub30 sites with `esi=edx=ecx=1`** (21, aligned-verified):
  `<guest-va>, <guest-va>, <guest-va>, <guest-va>, <guest-va>, <guest-va>, <guest-va>,
  <guest-va>, <guest-va>, <guest-va>, <guest-va>, <guest-va>, <guest-va>,
  <guest-va>, <guest-va>, <guest-va>, <guest-va>, <guest-va>, <guest-va>,
  <guest-va>, <guest-va>`. Common shape (e.g. `<guest-va>`):
  ```
  mov rax,[rax+0x28]; mov r8d,[rax+0x10]; test r8b,1; je skip
  mov rdi,[rbx+0x108]; mov esi,1; mov edx,1; mov ecx,1; call stub30
  ```
  i.e. gate = flag-word bit0 of the context's `[+0x28]+0x10` sub-object;
  `r8d` (5th arg = modifier) is that same flag word. Buffer pointer comes
  from ctx `+0x108` (0x893 cluster), `+0x1C1B8/+0x121B0` (0x932/0x934/0x935
  clusters), or TLS ctx `+0x12610` (wrapper path).
- **Generic wrapper `<guest-va>`** (prologue after int3 run, aligned):
  signature `(ctx=rdi, X=esi, Y=edx, Z=ecx)`. Saves args (`ebx=ecx`,
  `r14d=edx`, `r15d=esi`, `r12=rdi`), performs the ctx state-flush
  (`[ctx+0x20]` broadcast/OR into `[ctx+0x123B0]`, conditional indirect
  call via `[ctx+0x121A0]`), then:
  ```
  <guest-va>: mov r8d,[r12+0x1E6A0]; test r8b,1; jne <guest-va>; ... ret
  <guest-va>: add r12,0x12610; mov esi,r15d; mov edx,r14d; mov ecx,ebx
            mov rdi,r12; pop...; jmp stub30        ; tail-jmp @<guest-va>
  ```
  **320 E8 callers** (raw scan; aligned contexts sampled), **70 with imm
  `esi=edx=ecx=1`** (`analyze5.py` list). Because of the tail-jmp, a
  builder-entry hook on stub30 sees the *wrapper's caller* return address —
  attribution for free, if 817d goes this way.
- **0x893 cluster blocks (rank-1 candidate).** Region `<guest-va>–<guest-va>`
  contains repeating aligned blocks, each:
  `call <guest-va>` (per-block helper, repeated verbatim) → `stub33` →
  `stub56` → `stub34` → [`stub67`+`stub61` | `stub30`] → `stub66` → `stub50`.
  Block order in `<guest-va>` cluster: s61, **s30@<guest-va>**, s61, s61,
  **s30@<guest-va>**; in `<guest-va>` cluster: s61, s61, s61, **s30@<guest-va>**;
  in `<guest-va>` cluster: **s30@<guest-va>**, s61, s61 (`analyze6/9.py`).
  This is the only stub30-1×1×1 family whose blocks are interleaved with
  indirect blocks in s61→s30 adjacency matching §3.1. Analogous interleaved
  clusters exist at `<guest-va>–<guest-va>` (s30+s39 adjacent @`<guest-va>/
  <guest-va>`), `<guest-va>–<guest-va>`, `<guest-va>–<guest-va>` — same template,
  other ctx objects/queues.

**Honest limit:** the real entry prologue of the 0x893 cluster functions
was not established (candidate starts from raw-E8 scan are false positives,
§2). Per-block attribution to `817d…` (vs the other direct blocks) requires
a cp-origin capture at a gameplay tick — none exists (recent runs: 0
`[cp-origin]` lines; the 4 early-startup hits in A-report §1 are not 817d).

### 3.3 Signature / contract inference

Enclosing block contract (all stub30-1×1×1 sites): in = ctx pointer (cmd
buffer at ctx+0x108 or ctx+0x12610), X=Y=Z=1 (imm), modifier = ctx flag word
(bit0 = enable gate; builder masks `&0xA038|0x41`). Pipeline/user-data binds
are the preceding stub33/stub56/stub34 calls in the same block (objects
loaded from ctx fields; identities per-block, not decoded). Frequency:
1/tick (§3.1). Surrounding pass: the same routine's s61 blocks (05dc-class
indirect) immediately before — i.e. 817d is the *tail direct dispatch of a
visibility/indirect pass*, not a standalone scan call.

### 3.4 Interception design (ranked)

1. **Shim-builder hook (L3-adjacent, do first):** intercept
   `sceAgcCbDispatch` entry in the host shim. Log (RA, X,Y,Z,modifier) for
   1×1×1 calls; RA names the exact guest block (direct callers) or the
   wrapper caller (tail-jmp). Substitute native scan only when RA ∈
   attributed set **and** shader hash matches at CP resolution (belt and
   braces; RA alone is not proof across builds).
2. **CP/executor hash match (L2 placement):** `DispatchDirect` arm matched
   on hash `0x817d…` + 1×1×1 (A-report §2 design). Works today; keep as
   enforcement under (1), not as discovery.
3. **Guest block patch (true L3, last):** only after (1) attribution +
   stability proof per §11-C5 promotion. Patch point would be the s30 call
   site itself (e.g. `<guest-va>`), never the PLT stub (shared by 88 sites).

**Next step (concrete):** one gameplay run with
`KYTY_COMPUTE_DISPATCH_ORIGINS=1` + builder-trace on stub30, same harness
as `input-<guest-va>`; join `[cp-origin]`/builder RA against the 21+70
candidate sites above. Expected: single RA (or wrapper-caller RA) repeated
~1/tick at 817d ticks → attribution closed.

## 4. Target 3 in evidence order — family indirect-args routine

(Taken before fb3c attribution because the negative result is load-bearing
for the ranking.)

### 4.1 Negative result (scoped)

For lib `sceAgcDcbDrawIndirectMulti` @`<guest-va>`:

| Path searched | Result |
|---|---|
| PLT stub in main exe (84 stubs) | **absent** (A-report §3, re-verified: no GOT slot targets it) |
| Direct E8 from any `_p5_` segment in dump | **0 hits** (`analyze8.py`) |
| Static 8-byte pointer in exe segs 0–6 + libc/NpCpp segs | **0 hits** (`analyze7.py`) |
| Static pointer in p5/p1 segs <64 MiB (excl. segs 0–6) | **0 hits** (`analyze9.py`) |
| Packet-header immediates in exe seg0 (`<guest-va>`, `<guest-va>`) | **0 hits** (computed headers or pointer path only) |

Conclusion: the family `0x2C` packets are **not** emitted by a statically
reachable builder call. Remaining explanations: (a) guest-local inline
emitter with computed headers, (b) runtime-resolved function pointer
(heap table — K-stream pointer-table candidates), or (c) builder in a
module whose data segment was not fully searched (heap/anon segs excluded
above). Do not guess among these without a capture.

### 4.2 Nearest verified sibling area (draw templates)

stub64 (single `DrawIndirect`, op `0x24`) sites (17) all share the shape
`call stub67(buf,·,[·+0x18]); mov rdx,[ctx+0x49068]; test edx,<guest-va>;
je skip; mov esi,<offset<<5>; call stub64`. Enclosing-function candidates
(post-CC/raw-E8 boundaries, entries unverified): `<guest-va>` (site
`<guest-va>`), `<guest-va>`, `<guest-va>`, `<guest-va>`, `<guest-va>`, `<guest-va>`,
`<guest-va>`, `<guest-va>`, `<guest-va>`, `<guest-va>`, `<guest-va>`, `<guest-va>`,
`<guest-va>`, `<guest-va>`, `<guest-va>`, `<guest-va>` (`analyze9.py`). These are
single-draw blocks; the multi-draw emitter, if guest-local, is a sibling
template in the same style (base-set + draw) whose header/template stores
were not found by immediate search. Indexed-draw sibling block verified:
stub67 @`<guest-va>`/`<guest-va>` → stub69 (SetIndexBuffer) → stub70
(SetIndexCount) → stub65 (indexed indirect, op `0x25`) — explicitly **not**
the family (family is non-indexed), listed to bound the search space.

Producer chain (A-report §3, unchanged): `<guest-va>…`+`<guest-va>…` (160×90)
→ `<guest-va>…` (40-word count-halver, loop-free) → `<guest-va>…`/`<guest-va>…`
(ComputeIndirect) → args slot `<guest-va>` {180,1,0,0} stride 16 →
family draws (VS `6f9e978243267b71`). Writer-of-slot attribution still open.

### 4.3 Interception design (ranked)

1. **Host-side at `DrawIndirectMulti` resolution (L2 placement, do now):**
   `graphicsRun.cpp` draw-indirect arm matched on VS hash + args addr +
   stride 16, with producer-priority scheduling (Amendment 2) for the chain
   above. No guest VA needed; this is the Class-R fix surface regardless.
2. **Attribution capture (next):** extend cp-origin capture to opcode
   `0x2C` spans (16 dw) so the guest RA at CP resolution names the inline
   emitter (there is no builder RA to capture — CP-resolution RA is the
   only guest-side identity available). Until that lands, no guest patch
   point for the multi emitter can be named.
3. **Shim-builder hook:** impossible for multi (no builder call exists to
   hook) — stated plainly so no workstream waits on it.

**Next step (concrete):** implement (2) as a logging-only capture in the CP
draw arm (RA + args addr/stridemode per `0x2C` packet for VS `6f9e…`),
one gameplay run; if RA is stable across runs and ticks, it becomes the
enclosing-routine VA for a future guest-side hook (§11-C5 promotion).

## 5. Target 2 — visibility/indirect-threads enclosing routine (`fb3c…`)

### 5.1 Candidates (all aligned-verified sites)

- **0x893 cluster s61 blocks** (ctx+0x108, `esi = ptr−base`, `edx` = flag
  word from `[ctx+0x28]+0x10`): `<guest-va>, <guest-va>, <guest-va>, <guest-va>,
  <guest-va>, <guest-va>, <guest-va>, <guest-va>, <guest-va>, <guest-va>,
  <guest-va>, <guest-va>`. Same blocks as §3.2 (s67+s61 pairs inside the
  s33/s56/s34 block template).
- **0x935 cluster s39 (Acb) blocks** (async-queue builder, 64-bit args ptr):
  `<guest-va>` (adjacent to s30 `<guest-va>` in same block group),
  `<guest-va>, <guest-va>, <guest-va>`; plus `<guest-va>`, `<guest-va>`,
  `<guest-va>`. fb3c breadcrumb flags `0x4282` include AsyncCompute — Acb
  cannot be excluded and is arguably the better semantic match.
- **Wrapper61b `<guest-va>`** (prologue after int3s, identical template to
  wrapper61a): signature `(ctx=rdi, args=rsi→r15, data_offset=edx→ebx)`;
  calls `stub67(ctx+0x12610, 1, r15)`, then tail-jmp stub61
  `(ctx+0x12610, ebx, flag=[ctx+0x1E6A0])` @`<guest-va>`, gated by flag bit0.
  Only **4 aligned-verified callers**: `<guest-va>` (edx=0), `<guest-va>`
  (edx=0x20), `<guest-va>` (edx=0x40), `<guest-va>` (edx=0) — all with
  `rsi=[rbx]`, `rdi=TLS ctx`, `mov byte [ctx+0x12124],1` before the call.
  Small, closed caller set — attractive attribution target.
- **Wrapper61a `<guest-va>`** (same template; stub67 arg3 = `[r15+0x18]`
  variant): tail-jmp @`<guest-va>`; **111 callers**, edx∈{0,0x20,0x40,…}
  (data_offset), rsi from rip-relative global table.

Semantics/contract (A-report §4, unchanged): sentinel walk + ticket
compaction; args buffer GPU-written (thread dimensions); bursts of 2–7
per affected tick. The s61/s39 offset argument (`ptr−base`, or
`shl 5` index forms in stub39 sites) is the per-block args-slot selector —
native replacement must preserve the producer→args→dispatch dataflow
(Amendment 2), not just the dispatch.

### 5.2 Interception design (ranked)

1. **Dual shim-builder hooks (L3-adjacent, do first):** hook both stub61
   and stub39 builder entries; log (RA, offset/args-ptr, flags). fb3c
   attribution = whichever builder+RA fires at fb3c burst ticks with
   thread-dimensions mode. This resolves the DCB-vs-ACB ambiguity
   empirically instead of by argument.
2. **CP/executor hash match (L2 placement):**
   `DispatchIndirectThreads` arm on hash `0xfb3c…` (A-report §4 design),
   under the same RA gate as (1) once attributed.
3. **Guest patch:** wrapper61b callers (4 sites) are the only closed set
   worth considering, and only after (1) proves one is fb3c's.

**Next step (concrete):** same run as §3.4 with stub39+stub61 builder-trace
on; join burst ticks (breadcrumbs) against RA log. One run closes both
Target 1 and Target 2 attribution.

## 6. PM4-elimination estimates (PM4_COUNTERS.md metrics)

Counters (`commandScheduler.h`, PM4_COUNTERS §1/§4): `native_dispatches`,
`pm4_dispatches`, `native_draws`, `pm4_draws`, `native_submits`,
`pm4_submits`; log `[kyty-pm4-elim]`. **Blind spot (PM4_COUNTERS §5):**
draw/dispatch `Note*` wiring is API-only until §4 sites land, and
mesh/indirect arms in `renderDraw.cpp` are not covered unless wired there
too. Estimates below are projected deltas vs the frozen path once wired;
they are per-call/per-burst arithmetic from packet sizes and breadcrumb
cadence, not measurements.

| Target | Per enclosing call | Packet dw eliminated (whole block) | Counter delta / call |
|---|---|---|---|
| 817d block | 1 direct dispatch | s30=5 + s56=5 + s50=8 dw known; s33/s34/s66 unknown dw → ≥18 dw, est. ~30–40 dw if binds also native | `native_dispatches+1`, `pm4_dispatches−1` (dispatch only); submits unchanged unless block is submit-sole-op (it is not — SUBMIT follows) |
| fb3c block | 1 indirect dispatch | s61=3 (or s39=4) + s67=4 dw + binds ≥18 dw known | `native_dispatches+1` per block; burst of 7 → +7 |
| Family producer chain | per burst tick | 2×160×90 direct (5 dw ea) + d812 (5 dw) + 2× indirect (3–4 dw ea) + 01a4 (5 dw) ≈ 28–30 dw dispatch packets | `native_dispatches+~6`/burst if producers native; draws: `native_draws+1` per family draw only if draw arm goes native (else 0 — scheduling fix alone eliminates **0** PM4 ops, it eliminates *skips*) |

Frequency basis: 817d ≈1/tick in the §3.1 window (ticks are ~1 ms host
ticks there → order 10³/s in that window; do not extrapolate beyond the
window). fb3c: bursts on isolated ticks (A-report: ticks 35025, 46990,
49674 in its run) → low duty cycle; elimination is wedge-risk reduction,
not throughput. Family: ~24-draw groups, few per run normally (E2);
~75 in the wedge burst (tick 53826, run `input-<guest-va>`).

## 7. Cross-target conclusion

The guest's hot compute passes are emitted from a small set of
**dispatch-block templates** (bind via stub33/56/34, optional base-set via
stub67, dispatch via stub30/61/39, post via stub66/50), instantiated per
queue/context object in at least the `0x893`, `0x932`, `0x934`, `0x935`
clusters, plus two generic wrappers (`<guest-va>`, `<guest-va>`/`<guest-va>`).
L3 interception therefore has exactly three honest placements, in order:
(1) shim-builder entry (captures RA + args pre-packet — do this first; it
also *solves attribution* for Targets 1–2), (2) CP/executor hash match
(L2 placement, L3 semantics — enforcement), (3) guest block patch (only
post-attribution). The family multi-draw is the exception: no builder
call exists to hook (§4.1), so (2) is its ceiling until a `0x2C`
cp-origin capture names the inline emitter.

**One-run recommendation (closes Targets 1+2 attribution, informs 3):**
gameplay harness as `input-<guest-va>` + `KYTY_AGC_TAP` (words=1) +
`KYTY_DRAW_ORIGINS=1 KYTY_COMPUTE_DISPATCH_ORIGINS=1` + stub30/39/61
builder-trace logging (RA,args) in the shim + breadcrumbs. Join by tick:
817d ticks → stub30 RA; fb3c bursts → stub61-vs-stub39 RA; family burst →
`0x2C` packet count/addr (RA capture is the §4.3 follow-up).

## 8. Evidence pointers

- Tools/output: `/tmp/opencode/l3enc/{analyze,analyze2..11,wrapper_heads,check_starts}.py`,
  `out{1..11}.txt`; `verify_plt.py` (this directory).
- Breadcrumbs: `input-<guest-va>/bc-1796866016.txt:278-338` (817d+05dc
  per-tick); A-report fb3c windows (`bc-1796869067.txt:494-495` et al. in
  its run); wedge burst `input-<guest-va>` tick 53826 (~75 family draws).
- Tap: `taptest-<guest-va>/tap.jsonl` (caller_pc `<guest-va>` = stub4 return
  `<guest-va>`+5, §2).
- Code: builders `Cb/src/Dispatch.cpp:13`, `DcbFlow/src/Dispatch.cpp:16`,
  `Acb/src/Dispatch.cpp:18`, `DcbDraw/src/DrawNonIndexed.cpp:15,32`;
  `Packet.cpp` Header; counters `PM4_COUNTERS.md` §1/§4/§5;
  executor arms `renderCompute.cpp` direct/indirect, `renderDraw.cpp`
  indirect (A-report §2–§4 line refs).
- Prior: `ENGINE_FUNCTIONS.md` §1–§7 (all VA-scrubbed claims therein were
  re-verified here before reuse; trio function-start claim in earlier
  drafts of this stream was tested and **rejected**, §2).
