# L3 engine-function discovery — ranked interception candidates

**Status:** research + design only. No renderer code edited, no GPU run, no
build performed by this workstream. **Branch:**
`experimental/engine-native-backend` (HEAD `<guest-va>` + pre-existing dirty
tree, untouched by this stream).
**Ownership:** this directory only (`docs/dev/experimental/l3/`); nothing
committed or pushed. Per-VA evidence below is from the private dump
(read-only, outside Git) — **scrub VAs before any publication**, per the
plan's publication hygiene (§12/§13).

## 0. Ranked summary

Ranking criterion (per task): wedge-risk reduction × feasibility of a
validated native replacement under §13 Amendment 3 (verified bounds only).

| Rank | Target | Engine producer (identified) | Guest VA(s), byte-verified | Host hook (pre-PM4 interception) | Wedge risk | Feasibility | Confidence |
|---|---|---|---|---|---|---|---|
| 1 | Prefix-sum behind `817d9d2f8e73938d` | Direct compute dispatch (CbDispatch family) | PLT stub30 `<guest-va>` → lib `<guest-va>`; 88 call sites; wrapper `<guest-va>` tail-jmp at `<guest-va>` | CP `DISPATCH_DIRECT` / `RenderExecutor::DispatchDirect` where shader hash + bindings are known | **High** — serial loop over buffer-resident count; op-ts proved garbage count wedges ring (`renderCompute.cpp:1060`) | **High** — single-wave exclusive scan → parallel scan; bound from descriptor `num_records` | High (shader semantics), Medium (per-shader guest caller) |
| 2 | Indirect-args generation for family draws `6f9e978243267b71` @ `<guest-va>` | Compute chain `<guest-va>`/`<guest-va>` (160×90, atomic counters) → `<guest-va>` count-halver → `<guest-va>`/`<guest-va>` indirect consumers; count image by `<guest-va>`/`<guest-va>` | Draw packet emitted inline (no builder PLT stub; see §3); producer dispatches are the engine functions | Sync-budget skip site + `DrawIndirectMulti` (`graphicsRun.cpp:3068`); producer-priority scheduling (Amendment 2) | **High** — proven proximate cause of Class R draw wedge (E3, `CLASS_R_DEEPDIVE.md:146-214`) | Medium — fix is dependency scheduling, not a rewrite; writer-of-slot attribution still open | Medium |
| 3 | Visibility/occlusion behind `fb3ca6c727da6121` inputs | Indirect-threads dispatch (DcbDispatchIndirect family) | PLT stub61 `<guest-va>` → lib `<guest-va>`; 17 sites, clustered `<guest-va>…` | `RenderExecutor::DispatchIndirectThreads` (`renderCompute.cpp:1351`, wedge site `:1471-1491`) | **High** — op-ts wedge at dispatch-indirect-threads (`renderCompute.cpp:1480`) | Medium-Low — sentinel pointer-chase + global ticket; native form needs equivalence proof (POLARIS_KERNELS F4) | Medium |
| 4 | Meshlet processing | No dedicated builder; mesh programs ride regular `DRAW_*` packets | Draw stubs (stub64 etc.); no mesh opcode in `Pm4Opcodes.hpp` | Mesh-as-compute admission (`renderDraw.cpp:3096ff`) after 5581 precondition | Medium — stalls/compile-sync, not a proven ring vector | Low today — blocked on `descriptors.cpp:5581` root cause (MESH_AND_REDUCTIONS §2.4) | Low-Medium |

**Headline negative (important):** the guest does **not** emit this title's
hot draws/dispatches through the `libSceAgc` builders in the general case.
Evidence: in the only cp-origin-enabled run in evidence
(`bench-<guest-va>`), draw origins matched **0/1000** while compute matched
4 times (all `DISPATCH_DIRECT`, early startup). The three multi-draw builders
have **no PLT stub** in the main executable's 84-stub import table (§3). L3
interception for these passes therefore cannot be "hook the builder call in
guest code"; it must be at the **host pre-PM4 boundary** (CP handler /
executor), where shader hash, buffer descriptors, and args addresses are
already resolved — i.e. Layer-2 tap points promoted per-pass to Layer-3
semantics after the per-function contracts below are validated. This matches
plan §3.1's decision rule and §12's "targeted capture is the path forward".

## 1. Verification method and primitives (all reproduced this stream)

Script: `verify_plt.py` in this directory (read-only; run against the dump).

| Check | Result |
|---|---|
| PLT stubs @`<guest-va>`: 84 × 16 B, form `FF 25 disp32 68 imm32 E9 rel32`, `jmp *GOT[i]` target exact | **84/84 decode coherently** |
| GOT @`<guest-va>` (segment `0002_…<guest-va>-<guest-va>…`) bound targets | 78 in `libSceAgc.sprx` (`<guest-va>` seg), 6 in `libSceAgcDriver.sprx` (`<guest-va>` seg) |
| Direct `E8` call sites to PLT (main exe segment `0000_…400000-<guest-va>`) | **2,403 sites / 83 stubs** — independently reproduces plan §12 |
| Sanity anchor: guest abort stub @`<guest-va>` | `C7 04 25 00… 21 D4 8B 4D C3 CC` = `mov dword [0],<guest-va>; ret; int3…` — matches plan §12; VA→file mapping (base `<guest-va>`) is correct |
| Guest submit funnel: stub4 site | Single site `<guest-va>: E8 <guest-va> → <guest-va>`; return `<guest-va>` is the `caller_pc` in **1085/1085** submits of taptest-<guest-va> tap (builder_trace). Packet built on stack at `-0x40(%rbp)`: `addr`, `dw_num`, `flags=0` — exact `Packet` layout |
| Stub identification | By stored PM4 header immediates in the libSceAgc target, cross-checked against emulator packet layouts (`Header(op,count)=<guest-va>\|((count-2)<<16)\|(op<<8)`, `Command/src/Packet.cpp:50-53`) |

Identified stubs used below (all byte-verified in libSceAgc disassembly):

| Stub | PLT VA | libSceAgc VA | Identification evidence | Sites |
|---|---|---|---|---|
| 30 | `<guest-va>` | `<guest-va>` | `movl $<guest-va>,(%rcx)` @`<guest-va>`; `and $0xa038; or $0x41` @`<guest-va>/1F3`; 5-dw packet (`lea 0x14`) = `sceAgcCbDispatch` (`Cb/src/Dispatch.cpp:13`) | 88 |
| 61 | `<guest-va>` | `<guest-va>` | `movl $<guest-va>,(%rcx)` @`<guest-va>`; 3-dw, u32 offset@+4, flags@+8 = `sceAgcDcbDispatchIndirect` (`DcbFlow/src/Dispatch.cpp:16`) | 17 (cluster `<guest-va>,<guest-va>,<guest-va>,…`) |
| 39 | `<guest-va>` | `<guest-va>` | `movl $<guest-va>,(%rcx)` @`<guest-va>`; 4-dw, 64-bit args ptr split @+4/+8, flags@+12 = `sceAgcAcbDispatchIndirect` (`Acb/src/Dispatch.cpp:18`) | 21 |
| 64 | `<guest-va>` | `<guest-va>` | `movl $<guest-va>,(%rcx)` @`<guest-va>`; 5-dw, 64-bit offsets@+8, initiator@+16 = `sceAgcDcbDrawIndirect` (`DcbDraw/src/DrawNonIndexed.cpp:15`) | 17 |
| 4 | `<guest-va>` | Driver `<guest-va>` | Single site `<guest-va>` (above); Driver-segment target | 1 |
| — | (none) | `<guest-va>` | `mov $<guest-va>` @`<guest-va>`, `movl $<guest-va>` @`<guest-va>`, trailer `$<guest-va>` @`<guest-va>` = `sceAgcDcbDrawIndirectMulti` layout (`DrawNonIndexed.cpp:32-48`) — **no GOT/PLT entry in main exe** | 0 via PLT |

Caller-PC corpus in evidence (for §5 recipe): compute origins matched at
`caller=<guest-va>` (site `<guest-va>: E8 → stub30`, byte-verified), and via
guest wrapper `<guest-va>` (prologue `55 48 89 E5 41 57…` verified; tail
`jmp <guest-va>` @`<guest-va>`) from callers `<guest-va>` (site `<guest-va>`) and
`<guest-va>` (site `<guest-va>`), both byte-verified `E8 → <guest-va>`. These
four hits are early-startup direct dispatches (shader guest addrs
`<guest-va>`, `<guest-va>`, `<guest-va>`, `<guest-va>` at ~50 s), **not**
attributed to 817d/fb3c — no cp-origin capture covering those dispatches
exists in evidence (recent gameplay runs: 0 `[cp-origin]` lines).

Caveat carried from plan §12: dump and ROM are not necessarily the same
version. Every VA above was byte-verified in the dump itself (instruction
decode coherent + cross-checked against emulator packet layouts / tap
caller_pc), but a future cp-origin run must re-confirm stability before any
guest-VA hook is promoted (plan §11 C5 promotion procedure).

## 2. Target 1 — prefix-sum behind `817d9d2f8e73938d` (Rank 1)

### Shader semantics (probe log `/tmp/opencode/fb3c/817d.probe.log`)

- CS wave64, `LocalSize 8 8 1` (one wave), 140 guest instrs, exactly 1 loop.
- Runtime cadence (breadcrumb scan, runs `input-<guest-va>` +
  `input-<guest-va>`): `DISPATCH Compute flags=0x2280 dim=1x1x1` =
  ComputePipeline|PushDescriptors|AsyncCompute (`gpuBreadcrumbs.h:84,86,90`)
  — **direct, not indirect/thread-dimensions** — once per tick at ~1 ms
  cadence (e.g. ticks 36963–36992 in 65316435). A per-tick serial scan is
  therefore on the frame critical path every frame.
- Preamble: validates a header struct in buffer A (`S_TRAP` on mismatch
  @guest `0xA4`), then either initialises 8 rows of ±∞/−1 sentinels in
  buffer B or merges 7 rows component-wise (`V_MIN3/MAX3_F32`), writing a
  result struct back to buffer A (stores at A+144/24/128/160/240/192/224).
- **Scan loop** @guest `0x310–0x354`: 
  ```c
  count = *(u32*)(A + 108);
  for (i = 0, acc = 0; i < count; i++) { B[i] = acc; acc += B[i]; }  // exclusive, in-place
  ```
  (`S_LOAD_DWORD … offset=108`, `S_ADD_I32 s0,s0,1`, VGPR accumulator chain.)
  Per-lane predicate `%13` gates it, but the loop is scalar-serial: one
  active lane, dependent load→add→store per element, zero LDS (POLARIS_KERNELS §Kernel 2).

### Resources / output contract (inferred from probe IR + descriptor offsets)

| ID | Access | Meaning |
|---|---|---|
| A (s4-based) | loads @+24 (x2), +144 (x2), +236 (x2), +124 (flag/+16 bit), **+108 (count)**, +80 (pointer to B) | Engine constants/header struct; `+108` is the scan length |
| B (from A+80 pointer; also s8-based rows @0..112 step 16 in preamble) | init/merge rows, then in-place exclusive scan | Input = output array of u32; preamble rows are AABB-like ±∞/count rows consumed before the scan |
| Output | B[0..count) exclusive prefix sums; A struct fields rewritten | Consumer is downstream indirect/dispatch generation (same family as §4) |

Signature inference (engine side): this is a **direct** dispatch
(`DISPATCH_DIRECT 0x15`, 1×1×1 groups) — the CbDispatch family (stub30,
88 sites) or the guest wrapper `<guest-va>` (which tail-jumps to stub30 for
direct dispatch). Per-shader guest caller VA: **not in evidence** (no
cp-origin capture at an 817d dispatch). Do not guess one of the 88 sites.

### Verified bound (Amendment 3)

No legitimate `count` range is proven by the shader (bound is a raw buffer
word) or by any capture in evidence — the count distribution is the known
open empirical question (POLARIS_KERNELS S1). The **verified bound must
come from the buffer descriptor**: B's descriptor `num_records`/size at
bind time gives `count_max = buffer_bytes/4`. A native replacement may
execute the full scan iff `count ≤ count_max`; `count > count_max` is
proven-invalid input (producer dependency violated / stale slot, cf.
op-ts capture at `renderCompute.cpp:1060-1062`), handled by the
dependency fix (Amendment 2), never by clamping the loop. The existing
1,048,576 diagnostic guard hit (M4A_LOOP_SEMANTICS) is *not* a bound.

### Native replacement design

- **Hook (pre-PM4, host CP/executor):** `CpOpDispatchDirect` resolution →
  `RenderExecutor::DispatchDirect` (`renderCompute.cpp` direct path, the
  `op_ts_suspect` gate at `:1063` is the current placeholder). Match on
  shader hash `0x817d9d2f8e73938d` + wave64 + 1×1×1. This is Layer-2
  placement with Layer-3 semantics; guest-VA hooking (stub30/wrapper) is
  **not** recommended until a cp-origin run attributes the site.
- **Vulkan op:** one compute dispatch, workgroup 64 (subgroup-size gated;
  Polaris wave64 native). Single-pass parallel exclusive scan:
  Hillis–Steele/Blelloch in LDS (`count` staged per workgroup in blocks of
  64; block sums carried in a tiny SSBO/LDS scalar), 6 subgroup shuffle
  stages per block — depth O(count/64 × latency + 6·log) vs current
  O(count × latency) with 63 masked lanes. No global scratch beyond
  `ceil(count/64)` block-sum words (≤ a few KiB; respect VRAM pressure —
  POLARIS_KERNELS cross-cutting note). In-place hazard: stage through LDS
  (guest reads B[i], writes B[i] — aliasing proven in shader).
- **Preamble:** keep guest preamble semantics by *also* replacing the
  whole shader (hash-gated native kernel includes the header check, row
  init/merge, struct stores) — partial replacement (scan only) would need
  two dispatches and a barrier for no benefit. `S_TRAP` header validation
  becomes a host-side descriptor/struct check with the same failure
  outcome (skip + log, counted).
- **Sync:** producer→scan dependency is the buffer-A count word + B rows.
  Native dispatch joins the same submit order; barrier
  `SHADER_WRITE|TRANSFER_WRITE → SHADER_READ|SHADER_WRITE` on A/B
  subranges (mirror `IndirectThreadPass::Record` barrier shape,
  `renderCompute.cpp:1311-1329`). If count invalid ⇒ do **not** dispatch;
  log + count as producer-dependency violation (Amendment 2/3), fall back
  to frozen path only if the producer dispatch is re-issued.
- **Differential gate (§13 Am.1):** captured (A,B) inputs → compare B and
  the A struct byte-exact vs frozen path; then PM4-elimination counter
  (Am.6) for this hash. Instrument count distribution first (one counter
  in the replacement path) — if typical count ≤ 8, deprioritise.

## 3. Target 3 in evidence order — family indirect args @`<guest-va>` (Rank 2)

(Taken before fb3c because E3 proved it the proximate Class R mechanism.)

### What is proven

- Family draws: VS `0x6f9e978243267b71` + PS family (3506/02de/2599/4c4a/…),
  non-indexed `DRAW_INDIRECT_MULTI`-class packets, **args at fixed guest
  address `<guest-va>`, stride 16, cmd0 = {180, 1, 0, 0} when valid**
  (E2DIAG, runs 6737/65316435; `renderDraw.cpp:3859,2741`).
- Wedge instance: cmd0 = `{<guest-va>, <guest-va>, …}` float garbage,
  emitted twice (3506 then wedged 02de) after 6,865 skipped ops incl.
  producer dispatches (`CLASS_R_DEEPDIVE.md:150-172`, run
  `input-<guest-va>` game.log:48367). Neighbouring healthy state reads
  `0` (6737: 24,061 skips) — same slot, different slot history.
- Producer candidates in the same tick window (breadcrumb
  `bc-1796873521.txt:428-437`, tick 53824 sub=56622 → family burst tick
  53826 sub=56624): `dfb61ebd7af68339` + `af6ed931c440c2b1` (160×90 direct),
  `d812658aaf373e60` (1×1×1), `27eed256d4d993c7` + `bbaaaaa9e966055a`
  (ComputeIndirect), `01a41c887b7d7b42` (20×12, plane-walk). Their pinned
  skip lines in 6737 name `<guest-va>`, `<guest-va>`, `<guest-va>`, `<guest-va>`
  as the skipped producers immediately before zero-count family draws.
- Offline probes this stream (existing `kyty_rt_probe`, seed-base-8, no
  build, no GPU): `<guest-va>` is a 40-word, loop-free kernel:
  `out0 = (in[4] >> 1) if flag&2 else in[4]` (+ conditional copy of
  `in[5]`) — a **count-halving/copy kernel**, dispatched twice bracketing
  the two ComputeIndirect dispatches ⇒ it prepares indirect *dispatch*
  args, consuming/producing the same counter family. `<guest-va>` /
  `<guest-va>` / `<guest-va>` share one opcode profile (3× `BUFFER_ATOMIC_ADD`,
  1× `BUFFER_ATOMIC_UMAX`, image stores, 4–5 loops) — atomic-counter
  producers over a 160×90 grid; `<guest-va>` (15× `IMAGE_STORE`, 5 loops) is
  the proven count-image producer (clamps plane halves ≤11,
  M4A_LOOP_SEMANTICS); `<guest-va>` is the plane-walk (1 `IMAGE_STORE`).

### Byte-verified engine entry points

- Draw side: `sceAgcDcbDrawIndirectMulti` exists in libSceAgc at
  `<guest-va>` (verified above) but has **no main-exe PLT stub** — the
  family `0x2C` packets reach the host with draw-origin **0/1000**, i.e.
  they are built inline (guest writes PM4 / patch templates) or patched
  after building. The single-draw builder stub64/`<guest-va>` (17 sites)
  is *not* the family path (family packets carry stride/count fields).
- Dispatch side: ComputeIndirect consumers use stub61 (DcbDispatchIndirect,
  `<guest-va>`) or stub39 (AcbDispatchIndirect, `<guest-va>`) shapes;
  which one emits `<guest-va>`/`<guest-va>` is **not attributed** in evidence.

### Output contract / bounds

- Slot contract: 16-byte record `{vertexCount=180, instanceCount=1,
  firstVertex=0, firstInstance=0}` at `<guest-va>` in all healthy
  captures; cmd count-address path not used (`geometry_bound=0`,
  `index_capacity=0` in every E2DIAG line — the family VS binds no
  stride-sized vertex buffer, `renderDraw.cpp:3980ff` per DEEPDIVE E3).
- **Verified bound:** none from geometry exists for this VS. The only
  principled bound is provenance: the record is valid iff its producer
  dispatch(es) executed earlier in the same submit/tick. `180` itself is
  *not* a bound (it is one scene's value); Amendment 3 forbids turning it
  or the interim sanity caps (`2^24`/`2^16`, DEEPDIVE §5) into the
  mechanism. Sanity-skip (already landed) remains only as a backstop.
- `d812` halving gives a structural invariant for the indirect consumers:
  their group counts are `in>>1` of a predecessor count — a native
  replacement of the *consumer* dispatches must preserve that dataflow
  or replace producer+consumer together.

### Native replacement design (dependency-first, per Amendments 2–3)

1. **Register the producer chain as non-skippable** (Amendment 2 / stream
   B): `<guest-va>`, `<guest-va>`, `<guest-va>`, `<guest-va>`, `<guest-va>`,
   `<guest-va>`, `<guest-va>` when their output range is consumed by a later
   draw in the same tick — priority-compile + deferred consumer instead
   of budget-skip. This is the actual fix; no new skip gates.
2. **Args provenance tracking (host):** at `CpOpDrawIndirectMulti`
   (`pm4Handlers.cpp:912` → `graphicsRun.cpp:3068`), stamp the args range
   (`<guest-va>`+16·cmd) with producer tick/submission from the write-
   range registry; `EmitValidatedIndirectDraws` then distinguishes
   "producer ran, garbage" (corruption → stream F) from "producer
   skipped/stale" (→ deferred, re-issue) instead of reading mirror bytes.
3. **Hook point:** `DrawIndirectMulti` host resolution (hash `6f9e…` +
   args addr + stride 16), **not** a guest VA. A future cp-origin run
   (§5) may promote the inline-emit site if it proves stable.
4. Writer-of-slot attribution (`dfb6` vs `af6e` vs CPU) remains open —
   resolve with one targeted capture (range watch on `<guest-va>`
   writes + dispatch hash per write), not by guessing.

## 4. Target 2 — visibility/occlusion behind `fb3ca6c727da6121` (Rank 3)

### Semantics (probe log + POLARIS_KERNELS Kernel 1)

CS wave64 indirect-threads (`DISPATCH_INITIATOR` thread-dimensions mode;
host wedge site `renderCompute.cpp:1471-1491` "dispatch-indirect-threads").
Runtime form (breadcrumb scan, run `input-<guest-va>`):
`DISPATCH ComputeIndirect flags=0x4282 dim=0x0x0` =
Indirect|ComputePipeline|AsyncCompute|ThreadDimensions
(`gpuBreadcrumbs.h:78,84,90,91`), issued in bursts of 2–7 per tick
(ticks 35025, 46990, 49674) — each burst re-consults the GPU-written
thread-count args, so a stale producer corrupts every dispatch in the burst.
364 guest instrs, 4 loops, 0 `S_BARRIER`:

1. **Sentinel dispatch** @`0x00–0x108`: row header word → low-3-bit type;
   rows with node id `30`/`-1` rejected to tail.
2. **Loop A sentinel walk** @`0x184–0x2DC`: pointer-chase
   (`BUFFER_LOAD_DWORDX2` idx++), 3× `LOAD_DWORDX3` triples/step, 9
   float-eq dedup tests, component min/max accumulation. Terminates when
   type `!= 7` or count word `≤ 0`.
3. **Loop B indexed gather** @`0x2EC–0x390`: lane-0 index ×120 → row;
   `V_CMP_CLASS` NaN/Inf screening; 24-byte AABB record out.
4. **Loop C ticket compaction** @`0x48C–0x6E8`: `BUFFER_ATOMIC_SUB`
   ticket (`@0x4BC`) reserves output slots; per-lane 24-byte LDS slots
   (`DS_MIN/MAX_F32` ×6+6, offsets 0..20, stride `24·laneidx`); popcount
   side-channel `BUFFER_ATOMIC_OR` (@`0x650`); readback + store; loop
   re-entry from ticket value.
5. **Tail** @`0x6EC–0x7F8`: merged AABB reload, second LDS slot @384,
   lane-0 store to buffer +152/+168.

### Resources / contract / bounds

- Inputs: descriptor-heap struct (s4-based; pointer/count words at
  SRT offsets 56/72/88/96/116/128), node/row buffer (stride-120 rows),
  ticket/counter buffer (s8-based). Output: compacted 24-byte AABB
  records + popcount mask word + merged AABB at +152/+168.
- **Verified bounds:** sentinel set `{-1, 30}`, type field 3 bits,
  row stride 120, AABB stride 24, LDS tail slot @384 (≤16 slots ×24 B +
  tail — workgroup-local, proven by `DS_WRITE` addressing). No total
  node-count field is proven in evidence; the walk's only terminators
  are the sentinels themselves. Amendment-3 bound for a native form:
  descriptor sizes of the three buffers (code `buffer_bytes/stride`
  ceilings) **plus** sentinel invariants — a walk exceeding the node
  buffer size is proven-invalid (producer/corruption), not clamped.
- Sync: global ticket atomic orders slot allocation; cross-lane LDS
  edges are same-lane or single-lane (§POLARIS_KERNELS barrier audit —
  no missing barrier at DS sites). Host-side, the dispatch args buffer
  is GPU-written ⇒ `IndirectThreadPass` clamp path already present
  (`renderCompute.cpp:1234ff`); fb3c's hazard is *input* staleness
  (producer skipped ⇒ garbage nodes ⇒ unbounded walk), same class as §3.

### Candidate engine VA

Indirect-threads dispatch shape = stub61 `sceAgcDcbDispatchIndirect`
(PLT `<guest-va>` → lib `<guest-va>`, byte-verified, 17 sites clustered
at `<guest-va>…<guest-va>` — a single subsystem region, plausible owner of
async-compute submission). Per-shader attribution to fb3c: **not in
evidence** (no cp-origin/indirect-origin capture of an fb3c dispatch).
839f…-style Acb variant (stub39) cannot be excluded for async queues.

### Native replacement design

- **Hook:** `RenderExecutor::DispatchIndirectThreads`
  (`renderCompute.cpp:1351`) matched on hash `0xfb3ca6c727da6121` +
  thread-dimensions mode, replacing the suspect-window skip
  (`:1482`) with dependency-aware deferral (Amendment 2) once the
  producer registration (§3 step 1) covers its inputs.
- **Vulkan form (two tiers):**
  (a) *Translation fix first* (POLARIS F1/F2): native
  `OpAtomicFMin/Max` for the 24 LDS sites (gate
  `shaderSharedFloat32Atomics`, true on RADV POLARIS10) + subgroup-reduce
  tail — removes CAS-emulation atomics without semantic rewrite.
  (b) *Native visibility compaction* (F4) only with proof: ballot
  bitcount → prefix-sum of live masks → predicated scatter, replacing
  ticket-atomic + per-lane readback. Must prove loop-B/C equivalence
  incl. popcount side-channel and slot reuse across ticket iterations.
- **Walk safety:** pre-validate node buffer against descriptor size at
  bind (host-side range check on the s8 ticket buffer + node buffer);
  walk itself stays on-GPU (pointer chase is inherent). Sentinel
  invariants asserted in validation captures, not enforced by truncation.

## 5. Target 4 — meshlet processing entry points (Rank 4)

Evidence: mesh programs appear as pipeline keys / mesh-as-compute
readbacks (`mesh-as-compute: first indirect readback groups=92
instances=1 records=92 max_primitives=128 corners=3 capacity_vertices=384
bytes=853792 args_stride=9280`, run `input-<guest-va>` game.log:34674;
guest mesh hashes in `[kyty-gpl] graphics-sync … mesh-as-compute` stall
lines). Host routing: `mesh_task`/`mesh_as_compute` derived from the
guest module (`renderDraw.cpp:3096-3097`), executed via
`drawMeshTasksEXT` or mesh-as-compute + readback VS (`:3592ff`, `:3624`
readiness), chunked by `maxDrawIndirectCount` (`:3508-3514`).

Guest side: **no mesh builder exists in the 84 stubs** and `Pm4Opcodes.hpp`
has no mesh-dispatch opcode (`DISPATCH_DRAW 0x8D` exists as a name only).
Mesh draws ride ordinary `DRAW_*` packets (stub64-class builders or
inline PM4 — draw origins 0/1000 applies) with LS/GS stage registers set.
A dedicated "meshlet engine function" VA therefore cannot be named from
current evidence; the honest candidates are the draw-builder call sites
in mesh pipeline keys, attributable only by a cp-origin run that logs
draw origins *for mesh-flagged draws*.

Design (from MESH_AND_REDUCTIONS §3, adopted unchanged): admission-gated
mesh-as-compute/readback with chunked dispatch+draw, broker-owned record
arena, buffer-scoped barrier — **blocked** on the §2.4 5581 precondition
(single-producer stamping of `mesh_record_push`/`push_stages` in all
creation routes). No native meshlet rewrite is feasible before that gate;
Polaris (GFX8) has no native mesh-shader path in RADV (`mesh_shader`
feature absent → fallback is the only route), so L3 meshlet work = the
fallback's record/indirect generation, hooked at the host draw
resolution like §2–§4.

## 6. Cross-check: existing AgcDriver shim interception (EntryGpu.cpp)

| Existing point | Location | What it gives L3 | Gap |
|---|---|---|---|
| T0 tap `TapSubmit` | `EntryGpu.cpp:750`, called from `SubmitDescriptor:818` (after `CheckGuestRange`, before recorder/accept) | Per-submit serial/queue/addr/dw + optional words; validated 443 submits/60 s, then 1085 with origins | Words are the outer stream: 1085 submits = 1085× `INDIRECT_BUFFER` + `ACQUIRE_MEM` + `PFP_SYNC_ME` — contents unresolved without guest memory (gate.json bucket `indirect_buffer_contents`) |
| Submit-origin ring | `RecordSubmitOrigin:682` / `CaptureSubmitOrigin:695` (exact addr+dw+8 words) | Guest caller_pc at submit exports; in taptest-74617032 all 1085 = `<guest-va>` = return of stub4 site `<guest-va>` (byte-verified §1) | Single funnel ⇒ no per-pass attribution; `builder_trace` only via submit-export RA (BUILDER_ORIGINS §3 handoff) |
| Group/flip joins | `AgcTapBeginGroup:864`, flip_join in `TapSubmit:783` | Multi-submit grouping + EOP flip tokens | — |
| Draw-origin ring | `RecordDrawOrigin:724` / `CaptureDrawOrigin:736` (3–16 dw exact) | H-C3 draw caller PCs at CP resolution (`cpOriginCapture.h`) | **0/1000 matched** in the one enabled run ⇒ family/mesh draws are inline/patched; ring is honest but empty for these passes |
| Compute-origin | `AgcDriverRecordComputePacketOrigin:1087` → `ComputeDispatchTrace` | 4 matched direct-dispatch callers (§1) | No indirect-dispatch origin capture exists; fb3c/817d unattributed |
| EOP/flip accept path | `Entry::Submit:459` (EOP split + flip injection) | Frame boundaries | Tap sees pre-split stream; counts must bucket the split (AGC_TAP_DESIGN §4) |

**Conclusion:** the shim already owns the right Layer-2 seams. L3 hooks
for §2–§4 belong at CP/executor resolution (hash + descriptors known),
*reusing* these rings for provenance — not inside `SubmitDescriptor`,
which cannot see shader identity or indirect-buffer contents. The one
guest-VA promotion candidate ready for a stability test is the submit
funnel return `<guest-va>` (queue-0 submit builder), useful as a pass
grouping anchor, not as a per-pass hook.

## 7. Next evidence run (recipe only — not executed here)

One run, everything on, same bench harness/seed as `input-<guest-va>`:

1. `KYTY_AGC_TAP=<run>/tap.jsonl KYTY_AGC_TAP_WORDS=1`
2. `KYTY_DRAW_ORIGINS=1 KYTY_COMPUTE_DISPATCH_ORIGINS=1` (cp-origin lines
   for fb3c/817d/family draws; currently indirect dispatches have no
   origin class — extend `cpOriginCapture.h` compute arm to
   `DISPATCH_INDIRECT` 4-dw/3-dw spans first, owner: CP stream)
3. Breadcrumbs + hang snapshot dir (existing recipe, DEEPDIVE §6)
4. Range watch on guest `<guest-va>` (16 B) + 817d buffer-A `+108`
   word, logging writing dispatch hash per write

Expected yield: per-shader guest caller VAs (or a second honest
0-matched result ⇒ inline emission confirmed ⇒ host-side hooks in §2–§4
are permanent), writer attribution for the args slot, and the 817d count
distribution. Until then, no guest VA in §2–§5 should be hooked.

## 8. Evidence pointers

- Probe logs: `/tmp/opencode/fb3c/{817d,fb3c}.probe.log` (+ `.spv`);
  kernel semantics synthesis `docs/dev/experimental/POLARIS_KERNELS.md`.
- This stream's probes (existing binary, seed-base-8, offline):
  `/tmp/opencode/l3_{d812,dfb61ebd7af68339,af6ed931c440c2b1,27eed256d4d993c7,bbaaaaa9e966055a,01a41c887b7d7b42,1c55d7dcf0bd821d}.log`.
- Logs: `gameplay/input-<guest-va>` (wedge; bc-1796873521.txt:428-513;
  fb3c bursts bc-1796869067.txt:494-495, bc-1796869112.txt:290-292,
  bc-1796869122.txt:153-159 + 817d bc-1796869122.txt:178),
  `input-<guest-va>` bc-1796866016.txt:287-355 (817d per-tick),
  `input-<guest-va>` (E2DIAG 180/1 + skip context), `input-<guest-va>`
  (mesh readback line 34674), `gameplay/taptest-<guest-va>/tap.jsonl`
  (1085 submits, caller `<guest-va>`), `bench-<guest-va>/game.log`
  (cp-origin: draws 0/1000, compute 4 matches at lines 32240/32407/32479).
- Dump: PLT/GOT/libSceAgc/libSceAgcDriver segments as in §1;
  reproduction `verify_plt.py` (this directory).
- Code: `EntryGpu.cpp:459,682ff,724ff,750,818,864,1087`;
  `renderCompute.cpp:1058-1074,1234-1340,1351-1513`;
  `renderDraw.cpp:2741,3096ff,3592ff,3859`;
  `graphicsRun.cpp:3068`; `pm4Handlers.cpp:907,912ff`;
  builders `Cb/src/Dispatch.cpp:13`, `DcbFlow/src/Dispatch.cpp:16`,
  `Acb/src/Dispatch.cpp:18`, `DcbDraw/src/DrawNonIndexed.cpp:13-51`;
  `Packet.cpp:50-53`.
- Prior synthesis: `CLASS_R_DEEPDIVE.md` (E1c/E2/E3), `M4A_LOOP_SEMANTICS.md`,
  `AGC_TAP_DESIGN.md`, `BUILDER_ORIGINS.md`, `DRAW_ORIGINS.md`,
  `CP_ORIGIN_CAPTURE.md`, `MESH_AND_REDUCTIONS.md`, plan §13.
