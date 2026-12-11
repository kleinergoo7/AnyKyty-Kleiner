# L3-C2 visibility compaction — contract recovery, native design, equivalence

**Status:** implementation of a standalone native module
(`core/kyty/graphics/native_backend/visibility.{h,cpp}` +
`backend/shaders/visibility.comp` + embedded
`backend/visibilityShaders.h`). No existing file edited, nothing hooked
up, no commit/push, no GPU or game run. Build-verified only
(`kyty_gpu_bundle`, §6). Guest VAs are not used anywhere below; buffer
identities are by SRT slot/role, which is all the evidence proves.

**Evidence:** probe decode + IR of `fb3ca6c727da6121`
(`/mnt/hdd/anykyty-test/tools/probe-outputs/fb3ca6c727da6121.log`,
364 guest instructions, 4 loops, 0 `S_BARRIER`),
`docs/dev/experimental/POLARIS_KERNELS.md` (fb3c kernel analysis,
F1/F2/F4), `docs/dev/experimental/l3/ENGINE_FUNCTIONS.md` Rank 3
(hook site, runtime cadence, wedge site).

## 1. What the guest kernel actually does (reconstructed contract)

The kernel is a wave64 compute shader (`LocalSize 8 8 1`, one wave per
workgroup on Polaris), dispatched indirect-threads
(`ComputeIndirect`, thread-dimensions mode). It is *not* a simple
filter over an input array: it pointer-chases a node graph, gathers one
AABB through a descriptor-indirection, stages that AABB into a shared
staging buffer, and then runs a ticketed multi-iteration loop that
compacts staged records and folds a global AABB. The stages below are
in guest-PC order; "proven" means read directly from the decode/IR,
"unproven" means the probe cannot decide it (§3).

### Descriptor inputs (SRT struct at s4, byte offsets proven by loads)

| SRT offset | Load | Role (proven use) |
|---|---|---|
| +56 | `X2` qword @0x70 | pointer to **ticket buffer C** (resource s8, flags `\|0x40000`); target of both ticket atomics |
| +72 | `X2` qword @0x1c | pointer to **staging buffer S**; its word `%42` (loaded @0x50, lane-indexed) becomes the staging base index `v13` used by every later S load/store and by the ticket atomics' index |
| +88 | `X2` qword @0x48 | pointer to **node/row buffer D** (120-byte rows, Loop B) |
| +96 | `X2` qword @0x110 | pointer to **chain buffer E** (Loop A walk) |
| +116 | word @0xac | word `s10` (loaded; only provenance in probe is the load itself) |
| +128 | word @0x34 | `s5>>2` used as the record-count/size word of the S resource (`GetBufferResource %41`); i.e. a capacity-like bound for S, **not** proven to be the candidate count |
| +24 | (SRT word via s20=s4 loads in the sibling kernel family; in fb3c the +24 word participates via the s4 struct loads at 0x70/0x1c group) | not separately proven for fb3c; do not map by analogy |

User-data registers s0–s3 additionally carry a buffer descriptor whose
qword at row-relative offset +8 Loop B loads per row (below). s5 low
bits participate in S-resource flags.

### Loop A — sentinel walk (@0x184–0x2dc, chain buffer E)

Pointer chase over E: an `X2` load gives a head word and a count word
(`v18`); `V_LSHRREV_B32 v1,3,v6` starts the walk at head>>3. Each step
loads 3× `BUFFER_LOAD_DWORDX3` triples (offsets selected by
`V_ALIGNBYTE` byte-extraction of the head word, `min(type,2)` scaling),
then runs 9 `V_CMP_EQ_F32` component-equality tests: a step contributes
to the accumulators only if **none** of the three triples is
component-wise equal to another (dedup). Accumulation is
`V_MIN3/MAX3_F32` into running min registers (`v15/v16/v19`, +inf init)
and max registers (`v4/v5/v6`, −inf init). The walk terminates when the
loaded type field (`head & 7`) != 7, or the count word <= 0
(`V_CMP_GT_I32 0, v18` @0x2b8), advancing `v21` by 1 per step. Loop A
output feeds Loop B only through the accumulators and the
`v20 == 3` mode gate (@0x2e0); it stores nothing.

### Loop B — indexed gather + class screening (@0x2ec–0x394, buffer D is not read here; rows are)

Per iteration, the distinguished lane (`V_READFIRSTLANE` of the walk
index, @0x2f4) computes `index * 120`, loads a 16-byte buffer
descriptor from that row (+8, `S_BUFFER_LOAD_DWORDX4 @0x31c`), then
loads through that descriptor at index `v18`: a word at +0 (NaN-tested
via `V_CMP_U_F32 v1,v1`), an `X2` at +4 (min components, only if the
+0 word is not NaN), an `X3` at +12 (max components, only if not NaN —
note the +0/+4/+8 and +12.. spans are read from the *descriptor's*
buffer, so the 120-byte row in D holds the descriptor, and the payload
lives in whatever buffer the descriptor names). Accumulation continues
in the same min/max registers. After the loop exits (mode != 3 or flag
0), a class screen runs on all six accumulator components:
`V_CMP_CLASS_F32 …, 7` on `-abs(comp)` (@0x3a0–0x3c8, six sites). If
**any** component is class-flagged, all three mins are replaced by
+inf and all three maxes by −inf (`S_BFM` masks @0x398/0x3dc,
`V_CNDMASK` @0x3f0–0x418). The screened 24-byte record is then stored
to S: `X4` at S-index `v13`, byte offset 16 (@0x420), `X2` at byte
offset 32 (@0x428) — record layout `{min0,min1,min2,max0}` + `{max1,max2}`,
stride 24 bytes within S's word indexing.

### Loop C — ticketed compaction (@0x48c–0x6e8, buffers S and C)

This is the loop F4 in POLARIS_KERNELS describes, and the part this
module replaces. In IR terms (block $29–$42):

1. A ballot over the `v5 != 0` lanes is shifted by the lane's
   4-lane group (`(laneid & 60)`, @0x448–0x45c); a 4-bit nibble of the
   shifted ballot is popcounted (`V_BCNT_U32_B32` @0x478) giving the
   chunk live count `%591`. The workgroup is effectively 16 groups of
   4 lanes (LDS slot = `24 * (laneid>>2)`, tail slot @384 = 16×24).
2. If the distinguished lane of a group is live, the group reserves
   slots with one global atomic: `BUFFER_ATOMIC_SUB` on C at index
   `v13` (@0x4bc) subtracts the chunk popcount (or 1). The returned old
   word is packed: low 3 bits (`&7`), bits 3..29 (`BFE 3,27`), bits
   30+ (`>>30`). Destination base = low3 − chunk popcount (@0x4d8);
   two `DS_BPERMUTE_B32` reads (@0x4e0/0x4e8) fetch per-lane packed
   fields from the lane selected by those bits.
3. Each lane loads a candidate record from S (index = ticket base,
   byte offset `(laneid&3)*4` for the sentinel word, then X4/X2 at
   +16/+32 @0x580/0x588), checks the record's first S word against
   sentinel ids 30 and −1 (`V_CMP_NE` @0x550/0x558), initialises its
   own 24-byte LDS slot to ±inf (@0x5a4–0x5d8, only the `laneid&3==0`
   lane writes), and folds its record in with 6× `DS_MIN_F32` +
   6× `DS_MAX_F32` (@0x5ec–0x618) — the 24 CAS-emulated atomics of
   POLARIS_KERNELS F1 (20× `OpAtomicOr` + 12× `OpAtomicCompareExchange`
   in the recompiled form; no `OpAtomicFMin/Max` anywhere).
4. A second popcount side-channel: `BUFFER_ATOMIC_OR` on C with the
   group's ballot-nibble popcount (@0x650), result discarded.
5. Lanes whose slot is live read their LDS slot back
   (`DS_READ2_B64`/`DS_READ_B64` @0x6b4/0x6bc) and store the 24-byte
   record to S at the ticket-derived destination slot (X4 @0x6c8,
   X2 @0x6d4). The loop re-enters from the ticket value (@0x6e8→0x48c)
   carrying `v13/v5/v2` state, until the permuted fields say no lane
   of the group is live (`S_CMP_LG_U64 0` @0x500 → tail).

### Tail — merged AABB (@0x6ec–0x7f8)

Lanes passing the guards (`v15 != 0` carried flag, @0x6f8/0x74c) reload
their S record (X4 @0x764 + X2 @0x76c, index `4 + 24*(laneid&3)`) and
fold it with 6 more `DS_MIN/MAX_F32` into the shared LDS slot at
offset 384 (@0x778–0x7a4; the slot is ±inf-initialised @0x708–0x740 by
the distinguished lanes). The distinguished lane (`s0` mask, @0x7ac)
reads offsets 384..407 back and stores them to **buffer A (the SRT
struct buffer) at byte offsets 152 (X4, @0x7e4) and 168 (X2, @0x7f0)**.

### Final output contract (every proven store)

| # | Destination | Content | Site |
|---|---|---|---|
| 1 | S, ticket-slot ×24B +16 | compacted 24-byte AABB records, destination order = ticket allocation order | Loop C @0x6c8/0x6d4 |
| 2 | S, `v13` slot +16/+32 | the Loop-B staged record (input to Loop C; same buffer) | @0x420/0x428 |
| 3 | C word at index `v13` | ticket word mutated twice per iteration: `SUB` by chunk popcount (old value returned and decoded), `OR` with a popcount nibble (discarded) | @0x4bc, @0x650 |
| 4 | A+152..167, A+168..175 | merged AABB (mins then maxes), written by the distinguished lane from LDS slot 384 | @0x7e4/0x7f0 |

Downstream readers: **no shader-side reader of outputs 1/3/4 exists in
the probe** (fb3c itself is the only proven reader: the tail reloads S
records, Loop C reloads C through the atomic). Which later dispatch
consumes the compacted S records, the mutated ticket word, or A+152
is not in evidence — see §3. The merged AABB at A+152 is the only
output whose consumer-neutral semantics (component-wise min/max over
the surviving records) are fully pinned by the IR.

## 2. Semantics that are *not* recovered (and therefore gate the native path)

1. **Candidate count.** No field is proven to hold "the number of
   candidates Loop C will process". The ticket word in C is consumed
   destructively; its initial value's provenance (who seeds it, from
   what) is outside the shader. A+128>>2 bounds the S resource; it is
   not proven equal to the candidate count.
2. **Live predicate, exact form.** Loop C checks a loaded S word
   against 30/−1 (@0x550/0x558) and several ballot/mask guards
   (`v20`, `v9`, `s0`, `v15`, `v5!=0` chains). The composition — which
   candidates the guest considers live for a given S/C state — depends
   on S's pre-seeded contents and ticket history, not only on the
   staged records. It cannot be re-derived from the staged AABBs.
3. **Ticket word downstream value.** Output 3's final bits are a
   packed countdown/nibble accumulation. Whether any consumer reads C
   after fb3c, and in what packing, is unproven. The native module
   does not reproduce the packed ticket mutation at all.
4. **Slot order across iterations.** Destinations are allocated by
   atomic ticket across groups and iterations; for a single workgroup
   the allocation order is the decode order of the packed word, but
   the probe does not pin a simpler closed form (e.g. strict candidate
   order) for all ticket values. The native module emits strict
   candidate order.
5. **NaN payload behaviour of `DS_MIN/MAX_F32`.** The recompiled
   CAS-loop form's effective semantics are order-dependent for NaN
   operands (see the in-tree model in
   `spirvEmitterMemoryHelpers.cpp:EmitDsFloatAtomicReplacement`:
   NaN-old → source, NaN-source → old, sNaN quieting by OR-ing
   `0x400000`). A butterfly/SIMD reduction pairs operands in a
   different order than the guest's sequential folds, so NaN payloads
   are *not* preserved by reordering. (Loop B's class screen removes
   class-flagged components from records it stages, but Loop C also
   loads S slots it did not stage this dispatch, so "guest records
   never contain NaN" is not provable from the probe.)
6. **Empty-input guest behaviour.** With no live record, whether the
   distinguished lane runs the tail store, and with what slot-384
   contents, depends on guard chains (`%796/%833`) the probe does not
   fully resolve. The native module defines empty output as
   count 0 + sentinel merged AABB (the guest's own initialisation
   values); matching guest empty behaviour is asserted only under the
   integrator's shadow comparison (§5), not claimed from the probe.

## 3. Native design (`visibility.comp` + `visibility.{h,cpp}`)

Scope decision, following POLARIS_KERNELS F4's own risk assessment
("worth doing only as part of a broader native visibility pass") and
the L3 plan's §13 Amendment 3 (verified bounds only): the module
replaces **only the Loop-C output transformation given staged inputs** —
compact the live 24-byte records in candidate order, count them, fold
their merged AABB. It does not replace Loops A/B, the ticket, or the
live-predicate derivation. Every input the guest semantics would need
beyond the staged records is an integrator proof obligation that
fails closed (§4).

- **Pipeline:** one workgroup of 64 (subgroup size must be exactly 64;
  Polaris/GFX8 wave64 native, no wave32 emulation — same gate as
  `prefixScan`). The grid is always `(1,1,1)`; the workgroup loops over
  64-candidate chunks internally, so no global scratch and no atomics
  are needed for cross-chunk carry (register carry, as in prefixScan).
- **Compaction:** per chunk, `subgroupBallot(live)` popcount gives the
  chunk count; a Hillis–Steele `subgroupShuffleUp` exclusive prefix of
  the per-lane live bit gives each live lane's destination slot
  (`chunk_carry + exclusive`); live lanes scatter their 6-word record
  to the output array. This is exactly F4's "ballot bitcount →
  prefix-sum of live masks → predicated scatter", with the ticket
  atomic and the per-lane LDS readback deleted.
- **AABB reduction:** per chunk, a `subgroupShuffleXor` butterfly
  (offsets 1,2,4,8,16,32) folds min-of-mins / max-of-maxes with
  **integer-order-key** min/max (`key = bits^(sign?~0:0x80000000)`),
  folded into a register accumulator across chunks; lane 0 writes
  header count + merged. Integer-key min/max is used instead of
  `OpAtomicFMin/Max` (SPV_EXT_shader_atomic_float_min_max) or
  GLSL `min/max` for three reasons: (a) it needs no
  `shaderSharedFloat32Atomics`/`shaderBufferFloat32Atomics` device
  feature — verified present on this RADV (`true`/`true`,
  `shaderBufferFloat32AtomicAdd=false`, POLARIS_KERNELS platform
  table) but the native path must not silently depend on a feature
  the pipeline-creation code does not query; (b) GLSL/SPIR-V float
  min/max NaN and signed-zero corner behaviour is implementation-
  defined in the cases that matter here, while the key transform is
  exact by construction; (c) the butterfly needs no LDS and no
  contention-order argument. The key order coincides with GCN
  `V_MIN/V_MAX_F32` on non-NaN operands including −0 < +0, denormals,
  and ∞ (the same key the in-tree DS-atomic lowering uses in
  `FloatOrderKey`, `spirvEmitterMemoryHelpers.cpp:797`).
- **Buffers (set 0):** 0 candidates (RO), 1 live-mask words (RO, one
  word per candidate), 2 compacted output records, 3 header (count
  word + 6 merged words at integrator-chosen offsets; guest mapping
  for the merged words is A+152). Push constants (32 B): count and the
  five word offsets — the single source of truth for offsets, as in
  prefixScan. Records are 6 words at a 24-byte-aligned base.

## 4. Equivalence argument and fallback conditions

**Claim (narrow).** For any staged candidate array, live mask, and
count such that (i) no live record contains a NaN component, and
(ii) the integrator's staging equals the guest's Loop-B staged S
records and mask equals the guest live predicate for this dispatch,
the native module's output records, header count, and merged AABB are
bit-identical to the guest Loop-C outputs 1 and 4 restricted to those
records, in candidate order.

**Argument.** Compaction: both forms emit exactly the live records,
each once, in the order the records are visited; the guest visits
them in ticket-allocation order which, for a single workgroup
processing staged slots sequentially (the only proven contact), is
candidate order — this is the one step that rests on the integrator's
staging proof (§2.4), hence the live/count provenance gates rather
than an unconditional claim. Reduction: min/max under the IEEE-order
key is a total preorder on non-NaN bit patterns (the key is injective,
−0 < +0, denormals ordered by magnitude, ±∞ at the ends), so
component-wise min (resp. max) over a finite set is associative and
commutative on bits — including the signed-zero cases
(min(+0,−0) = −0, max(+0,−0) = +0, matching `EmitMinMaxF32`'s
both-zero rule in `spirvEmitterAluHelpers.cpp:195`): any fold order,
in particular the guest's sequential `DS_MIN/MAX_F32` folds and the
native butterfly, yields the same bits. Empty set folds to the
init identity {+inf×3, −inf×3} in both. Dead records are never loaded
into the reduction or the scatter, so their contents (including NaN)
cannot affect outputs.

**Fallback conditions** — `RecordVisibilityCompact` (and
`ValidateVisibilityDesc`) return false, record nothing, and the
caller must run the guest shader, when any of these is unproven.
There is no clamping anywhere:

| Condition | Reject |
|---|---|
| subgroup size != 64 | `InvalidSubgroupSize` |
| count source not host-verified / proven-equal / host-known | `UnprovenCountSource` |
| live-mask source not proven equal to guest predicate | `UnprovenLiveSource` |
| no host proof that no *live* record has NaN | `LiveNaNUnscreened` |
| count exceeds candidate/mask/output capacity (from real buffer sizes) | `CountExceeds*Capacity` |
| record/mask/header offsets unaligned or header words out of range | `MisalignedOffset`, `RecordMisalignedOffset`, `Header*OutOfRange` |
| any accessed ranges overlap within one VkBuffer (incl. cand/out aliasing — the guest's in-place S reuse is explicitly not reproduced) | `PartialOverlap` |
| null buffer / offset overflow | `NullBuffer`, `OffsetOverflow` |

The NaN gate deserves emphasis: it is a *value* proof the host must
supply (screen the staged candidates it binds, as
`ComputePrefixScanPreamble` screens merge rows), because a GPU
dispatch cannot retroactively fall back. Inf/denormal/±0/extreme
finite values need no gate — they are handled exactly (host-tested,
§6). The ticket word (guest output 3) is never written by the native
path; an integrator whose downstream reads C after fb3c must not
enable this module for that dispatch (shadow comparison §5 will catch
it as a span mismatch if the ticket word is included in the span).

## 5. Integration recommendation (not implemented here)

- **Hook point:** `RenderExecutor::DispatchIndirectThreads`
  (`renderCompute.cpp:1351`, per ENGINE_FUNCTIONS Rank 3), matched on
  shader hash `0xfb3ca6c727da6121` + thread-dimensions mode, at the
  existing suspect-window site (`renderCompute.cpp:1471-1491`
  per Rank 3). This is the pre-PM4 boundary where descriptors are
  resolved; no guest-VA hook (stub61 attribution to fb3c is unproven).
- **Buffer identification at the hook:** from the resolved SRT for
  this dispatch — candidates := the buffer named by SRT+88's
  descriptor-indirection results *as staged by Loop B into S*
  (SRT+72 buffer), **not** the D rows directly. If the integrator
  cannot name a buffer whose contents are proven equal to the
  Loop-B-staged records (e.g. because Loop B has not run, or runs
  in the same replaced dispatch), the native path is unavailable and
  the guest shader runs whole. Live mask and count likewise need
  host-proven derivations recorded at the hook; the SRT+128 word is a
  capacity bound, not a count proof (§2.1).
- **Shadow first:** record the native dispatch into a scratch arena
  replicating [S span | A+152 span], byte-compare against the guest
  outputs over several hundred dispatches, and only then promote.
  Include the ticket word in the compared span initially — expect a
  mismatch there by design (§2.3) and use it to decide whether any
  consumer reads C before enabling the real path.
- **Do not** sequence behind the F1 translation fix as a prerequisite
  conflict: F1 (native `OpAtomicFMin/Max` in the recompiler) and this
  module compose (F1 speeds the guest fallback; this module removes
  the guest dispatch when its proofs hold), but if F1 lands first the
  marginal gain of this module shrinks to the ticket/readback
  elimination only.

## 6. Verification (host-only; no GPU run)

- **Host differential test** (`/tmp/opencode/l3c2/visibilityHostTest.cpp`,
  built against `visibility.cpp` directly):
  `VISIBILITY_HOST_TEST pass=396 fail=0`. It compares
  `VisibilityGuestReference` (sequential guest-semantics model) vs
  `VisibilityNativeHostModel` (chunked ballot/shuffle/butterfly model)
  bit-exactly on: empty/all-dead/all-live inputs; chunk boundaries
  (63/64/65/127/128/129) and 1000; 300 randomized trials (sizes to
  2000) drawing components from {±0, ±∞, FLT_MAX, min/max denormal,
  min normal, random finite bits}; signed-zero fold checks
  (min→−0 bits, max→+0 bits); live-NaN and live-sNaN rejection by
  both models with outputs untouched; dead-NaN acceptance; capacity
  refusal; and every `VisibilityReject` gate of
  `ValidateVisibilityDesc` (provenance, alignment, capacities, header
  range, overlaps, null, subgroup).
- **Shader compile:** `visibility.comp` compiles clean with the local
  glslang 11:16.6.0 (`-V --target-env vulkan1.3 -Os`, the same
  generator family as prefixScanShaders.h); embedded SPIR-V is 1925
  words, magic-checked by the test and by `CreateVisibilityPipeline`.
  SPIR-V was **not** executed on GPU in this stream (no GPU runs
  permitted); subgroup ballot/shuffle availability on RADV POLARIS10
  is evidenced by the guest kernel's own native
  `OpGroupNonUniformBallot` use (POLARIS_KERNELS correction box).
- **Build:** `kyty_gpu_bundle` under noble flock,
  log `/mnt/hdd/anykyty-test/phase8-20261208/integration/l3c2-build.log`
  (result recorded in the workstream report). The new
  `visibility.cpp` is picked up by the existing
  `GLOB_RECURSE` in `core/kyty/CMakeLists.txt:285`; no CMake edit was
  needed or made.

## 7. RE addendum 2026-12-10 (VIS-LAYOUT-RE): 6791 s-dump decode, stride tests, probe parameters

Read-only analysis; no code changed by this workstream. Evidence:
run 6791 ident + s-dump (`gameplay/input-0x70726f6791/game.log:39169-39171`),
run 6787 ident (same constants, no s-dump logged), all 63
`input-0x70726f67*/game.log` files grepped for `s-dump` (6791 is the
only hit; 6788/6790 excluded as stale per tasking, both ident-only),
guest decode/IR in the fb3c probe log, and `ProbeVisibilitySlotLayout`
(`visibility.{h,cpp}`) + the `renderCompute.cpp` VIS hook.

Counting note: the 6791 log line contains **46** words (184 bytes),
not 48. The hook format string has 46 `%08x` placeholders while
passing 48 word arguments, so words 46-47 are dropped by the format.
All statements below about "the dump" mean those 46 words; the probe
itself scanned `min(s_segment_remaining, 64 KiB)` words, whose exact
length 6791 does not log, and reported `no-terminator-in-probe`.

### 7.1 Correction to the buffer identification in §1 (appended, §1 unchanged)

Re-reading the guest decode against §1's descriptor table changes
which buffer holds the candidate records:

- `SRT+72` (loaded `X2 @0x1c` into s12/s13) is the descriptor used
  once, at `0x50`: `BUFFER_LOAD_DWORD v13, v2, s12` with
  `v2 = thread_index >> 2`. Its result `v13` is a per-lane **word
  index**, not a record.
- Every Loop B/C record load/store uses descriptor **s48**, built at
  `0x60` as `S_MOV_B32 s48, s4` — i.e. the **SRT buffer itself**
  (the s4 user-data struct), indexed by `v13`:
  sentinel load `offset=0 @0x544`, record loads `offset=16/32
  @0x580/0x588`, Loop B stage stores `offset=16/32 @0x420/0x428`,
  Loop C stores `offset=16/32 @0x6c8/0x6d4`, head `X4` load
  `offset=0 @0xb8`, tail reload index `4` + `24*(lane&3)` byte
  offset `@0x764/0x76c`. The ticket atomics use s8 (SRT+56 buffer C)
  at the same index `v13 @0x4bc/0x650`.

So §1's "pointer to staging buffer S" (SRT+72) is the **index source**,
and the staging/compaction records live in the **SRT buffer** (the
360-byte segment in the 6791/6787 ident, `remain=360`) at
ticket/index-derived word offsets. The current hook downloads and
slot-scans the SRT+72 buffer (`s_guest` from q72). That is the wrong
buffer for the slot scan under this reading, independent of stride.

Relative slot layout inside the SRT buffer is proven by the offsets
above, in word-index units (the recompiler's `LoadBuffer*` index
argument, cf. tail `%803=4`, `%802=24*(lane&3)`):

| Word relative to slot index v13 | Guest use |
|---|---|
| +0 | sentinel/head word (load @0x544; `!=30 && !=-1` = live @0x550/0x558) |
| +1..+3 | remainder of head `X4` (@0xb8, selected per lane&3); not written by Loop B/C stores |
| +4..+7 | record words 0..3 (`X4` @+16B) |
| +8..+9 | record words 4..5 (`X2` @+32B) |

Hence a staging slot spans at least 10 words (40 B) from sentinel to
record end. The tail reloads compacted records at 24-byte spacing
(`24*(lane&3)`), i.e. the **output** region is 24 B-packed records
with no sentinel — a different layout from staging slots. The probe's
single-stride model can only describe one of these at a time.

Guest termination is ticket-driven (`S_CMP_LG_U64` on permuted ticket
fields @0x500 → tail @0x6ec), **not** sentinel/inf driven. The probe's
terminator (sentinel AND {+inf,+inf,+inf,-inf,-inf,-inf}) is a
hook-invented heuristic: no proven guest store writes that
combination (Loop B writes only record words @+16/+32, never the
sentinel word; an inf-identity record there is possible, a sentinel
word there is not written by fb3c). Absence of a terminator therefore
cannot by itself falsify a stride — it falsifies terminator-as-count.

### 7.2 Structural decode of the 6791 dump (buffer at SRT+72, 46 words)

Ident (6791): `srt=0x101b2b7ca8 remain=360 q56(C)=0x100a950b00
q72=0x100a951570 q88=0 q96=0x3f800000 w128=0x15c9acf0 alt_d88zero=1`.
6787 is the same object in another session (`srt=0x101b219098`,
`q56=0x10086b5140`, `q72=0x10086b5bb0`, all other fields identical);
`q72-q56 = 0xa70` in both sessions, so C and the q72 buffer are
neighbours in one heap layout whose base moves between sessions.

Qword view (lo,hi pairs; pointers are the usual devmem
`0x10_xxxxxxxx` pattern, i.e. hi word `0x10`):

| Byte | Words | Qword reading |
|---:|---|---|
| 0 | `34333231 00000018` | ASCII `"1234"` (LE) + 24 |
| 8 | `0a951650 00000010` | ptr `0x100a951650` = S+224 |
| 16 | `649eea00 00000010` | ptr `0x10649eea00` (other heap region) |
| 24 | `0 0` | null |
| 32 | `0a951600 00000010` | ptr `0x100a951600` = S+144 |
| 40 | `0a9515d0 00000010` | ptr `0x100a9515d0` = S+96 |
| 48 | `0 0` | null |
| 56 | `0 0` | null |
| 64 | `00000130 00000130` | 304, 304 |
| 72 | `00000000 0000000e` | 0, 14 |
| 80 | `0 0` | null |
| 88 | `00080030 0000000a` | packed `0x30`/`8<<16`, then 10 |
| 96 | `0 0` | null (sub-object at S+96 is mostly zero) |
| 104 | `0 0` | null |
| 112 | `00000000 00020000` | 0, `2<<16` |
| 120 | `0 0` | null |
| 128 | `0 0` | null |
| 136 | `0 0` | null |
| 144 | `00000000 0000160c` | 0, 5644 (sub-object at S+144) |
| 152 | `00000001 40106804` | 1, float `2.2563486` (only non-integer plausible float in the dump) |
| 160 | `00000002 00000000` | 2, 0 |
| 168 | `00000005 00000001` | 5, 1 |
| 176 | `00000003 00000005` | 3, 5 (words 46-47 not logged) |

Word 4 (`0x649eea00`) read as a float is `2.3e22` — implausible as an
AABB coordinate, explained as the low word of the +16 pointer.
`0x18=24`, `0x10=16` (pointer hi words), `0x130=304`, `0xe=14`,
`0x80030` (low16 `0x30=48`, hi `8`), `0xa=10`, `0x20000`,
`0x160c=5644` are counts/sizes/packed fields of a descriptor/graph
object, plus a header at byte 0 (`"1234"`, 24) and pointers to
sub-objects at S+96, S+144, S+224 inside the same allocation. This
is a small heap/graph descriptor object, not an array of
{sentinel, AABB-record} slots.

Decisive negatives over all 46 words:

- No word equals `30` or `0xffffffff` (probe sentinel values) —
  at **any** word position, under any stride/offset alignment.
- No word equals `0x7f800000` (+inf) or `0xff800000` (-inf) — at any
  position. An inf-identity record cannot occur in this span.
- No 6-word window is a plausible AABB record except all-zero
  windows (words 30-35, 31-36).
- Brute force over strides 4..16 words × sentinel offsets × record
  offsets (record fitting the stride): zero terminators.

So no `VisibilitySlotLayout` parameters can make the probe terminate
inside the logged span. The 6791 probe run over the full downloaded
segment (up to 64 KiB) also found no terminator at the default
layout — consistent with §7.1 (wrong buffer and/or no guest
terminator exists), not informative about stride by itself.

### 7.3 Stride candidates vs guest semantics

Probe validity (`ProbeVisibilitySlotLayout`): `record_end =
record_word_offset+6 <= stride_words`, sentinel word outside the
record. With the guest-proven `record_word_offset=4` (bytes +16/+32):

| Candidate | stride_words | Valid? | Guest-semantics evidence |
|---|---:|---|---|
| 16 B slots | 4 | No — record (6w) overflows stride | Contradicted: sentinel@+0 and record@+4..+9 already span 40 B |
| 24 B pure records | 6 | No — sentinel would overlap record | True only for the tail **output** region (24 B-packed, no sentinel, tail reload `24*(lane&3)`); sentinel check @0x550 cannot apply there |
| 32 B slots | 8 | No — record@4 needs 10w | Contradicted as above |
| 40 B minimal slots | 10 | Yes | Minimum packed staging slot: sentinel@0, gap@1..3, record@4..9, next sentinel immediately after. No guest store writes words +1..+3, so a 2-word (or 0-word) gap is plausible but unproven |
| 48 B slots (current default) | 12 | Yes | {12,0,4}; 2 trailing words after record. Matches nothing in guest decode directly — ticket destination indices (permuted `v5`) are not a constant increment in the decode, so stride cannot be read off Loop C arithmetic |
| 64 B slots | 16 | Yes | Alignment-friendly alternative; no direct guest evidence |

Next-slot index step in Loop C comes from permuted ticket fields in
C (`0x4bc` atomic, `0x4e0/0x4e8` permutes, `v5` carry @0x6e8), whose
runtime values are the C buffer contents, not constants in the
shader. Stride is therefore a **runtime-data** question (what index
step does the ticket encode?), not decidable from the dump of the
q72 buffer. It is decidable from the SRT buffer + C contents at the
hook (see §7.5).

### 7.4 Ranked hypotheses

**H1 (most likely): records are in the SRT buffer, q72 buffer is the
index source; hook scans the wrong buffer.** Guest decode (§7.1) is
direct evidence: all record traffic uses s48=SRT buffer at index
`v13`, and `v13` comes from q72-buffer words. Layout params to try
**on the SRT buffer words** (360 B = 90 words in ident; slot base
alignment unknown — `v13` initial values are data, gates compare
against 4 @0x65c/0x668, tail loads at index 4):
`{12,0,4}` at SRT+0w and SRT+4w, `{10,0,4}` at SRT+0w, `{16,0,4}` at
SRT+0w. Terminator may still never fire (§7.1); score layouts by
sentinel-word membership in {30,-1} and record-float plausibility
per slot, not by `terminated`.

**H2: SRT identification picked the wrong struct.** The hook accepts
the first s4/s5 candidate whose +72 word is a plausible pointer
(code comment itself cites a non-visibility struct precedent). For:
q72-buffer words 0..15 as `v13` indices into a 90-word SRT buffer
are mostly huge (magic, pointer lows) — active lanes would index
out of bounds; `q88=0`, `q96=0x3f800000` (float 1.0 bit pattern, or a
low-address pointer), `w128=0x15c9acf0` (`>>2 = 0x5726b3c`, an
implausible record bound) are constant across sessions, i.e.
game-data fields of *some* struct, but not obviously the fb3c SRT
signature (which should have plausible +88/+96 pointers when
Loops A/B run). Against: Loops A/B are gated off by the head-word
sentinel check (@0xf4-0xfc → Loop C @0x440), so a degenerate SRT
with null/float +88/+96 fields is possible for a no-op dispatch;
`remain=360` and tail output at SRT+152..175 fit inside it.

**H3: 40 B staging slots {10,0,4} in the SRT buffer (stride variant
of H1).** Minimum stride consistent with proven offsets; if ticket
indices step by 10, {12,0,4} misaligns after slot 0 and {10,0,4}
aligns throughout. Discriminated from H1-{12,0,4} by sentinel
membership persistence across slots in the SRT-buffer probe.

**H4 (least likely): q72 buffer really is the record buffer and
records start after the `"1234"` header/graph object.** Against:
no sentinel/inf/plausible-AABB in 184 B at any alignment (§7.2);
first 48 B decode as header+pointer table; guest decode puts
record traffic in the s48 buffer, not the s12/q72 buffer. Only
survives if the s48=s4 identification is wrong (s4 naming a
different allocation in this dispatch than the hook's SRT).

Private-dump cross-check (§7.6) and the H1/H2 discriminator below
are expected to settle H1 vs H2; H4 is already contradicted by
guest decode unless H2's misidentification is the whole story.

### 7.5 Recommended probe parameters + cheapest discriminator (log-only)

No behaviour change proposed; all items are logging additions the
hook can make with existing machinery (`ProbeVisibilitySlotLayout`
already takes a layout parameter):

1. **Buffer:** download the **SRT buffer** (`srt_guest`, 360 B) in
   addition to the q72 buffer; dump its first 48 words the same way.
   This is the single most informative missing evidence: H1 predicts
   sentinel/record structure there; H2 predicts the same
   descriptor-object pattern as q72.
2. **Layouts to probe-log on both buffers** (same dump, log-only):
   `{12,0,4}` (current), `{10,0,4}`, `{16,0,4}`; on the SRT buffer
   also `{12,0,4}`/`{10,0,4}` with the word pointer advanced by 4
   (slot-base-at-4 variant, cf. gates @0x65c/0x668 and tail index 4).
   For each, log `classification, sentinel_popcount, live_popcount,
   first_slot_sentinel_word, any_live_nan` — **not** just
   `terminated`, which guest semantics say may never occur.
   Discriminator: correct alignment ⇒ sentinel words concentrated
   in {30,-1} and/or records with plausible finite floats slot after
   slot; wrong alignment ⇒ sentinel words are arbitrary integers
   (as in the 6791 q72 dump: zero hits in 46 words).
3. **SRT-identification evidence:** for every s4/s5 candidate that
   passes the q72-plausibility check (not just the first accepted),
   log q56/q72/q88/q96/w128 + candidate source. H2 predicts a second
   candidate with a fuller fb3c signature (nonzero q88, pointer q96,
   sane w128 bound); H1 predicts only the accepted candidate fits.
4. **Fix the s-dump format** (46 placeholders, 48 args — words
   46-47 silently dropped) and log `s_seg.remaining`/`probe_bytes`
   plus `probe.slots_scanned`, so a future dump states its own span.
5. **Ticket evidence:** log C words at the index-0..15 range
   (ticket word encoding decides slot step; §7.3). If H1 holds,
   `v13` initial values (q72 words at `thread>>2`) should be small
   SRT word indices in active lanes — log q72 words 0..15 against
   the 90-word SRT bound as an ident sanity check.

Exact first tries for main, in order: SRT-buffer `{12,0,4}`@+0w,
SRT-buffer `{10,0,4}`@+0w, SRT-buffer `{12,0,4}`@+4w, then
`{16,0,4}`@+0w on SRT; q72-buffer layouts are already falsified for
termination in the first 184 B and need no re-run except as control.

### 7.6 Private dump cross-check

Structural search only (patterns from the ident constants, never
6791 addresses; no dump contents reproduced beyond word shapes
already in evidence). Searched the dump's large `0x10_xxxxxxxxxx`-VA
anon heap segments (5.5 GB class) and executable segments:

- The `"1234",0x18` header pattern occurs **18,963 times** in the
  first heap segment alone, in clusters at ~1152-byte spacing, each
  instance with the same shape as the 6791 dump: header words
  `["1234", 24, ptr, 0x10, ptr, 0x10, ...]`, size-like words at
  +64/+68 (e.g. `0x110/0x2f0`, `0x168/0x260` vs emulator
  `0x130/0x130`), word +76 = `14` in both sampled instances and in
  6791, packed field at +88, small count at +92. Pointers in dump
  instances target neighbouring instances (self/±few-hundred-bytes),
  as in 6791 (S+224/S+144/S+96). Sampled instances (576 words each)
  contain **zero** ±inf words and no AABB-record structure. This is
  a ubiquitous descriptor/node heap object type — the q72 buffer is
  one instance of it. That corroborates H1/H2 over H4: whatever
  fb3c's SRT+72 points at in this dispatch family, it is this object
  type, used by the guest as the `v13` index source (§7.1), not as a
  packed candidate-record array.
- The SRT signature (`q88=0`, `+96` dword `0x3f800000`, `+128`
  dword `0x15c9acf0`) was **not** located in the searched heap or
  executable segments (one bare `0x15c9acf0`-pattern hit in the heap
  segment failed the neighbour checks). The remaining ~9k small aux
  segments were not exhaustively searched (a full scan was aborted
  on HDD throughput after ~9.7 GB read); a dump-session SRT instance
  therefore remains unlocated, and no dump-session slot layout can
  be read off it. This does not weaken §7.1-7.5, which rest on guest
  decode + emulator evidence; it only means the dump cannot yet
  confirm the SRT-buffer slot stride directly.

## 8. SRT dump structure analysis 2026-12-11 (VIS-RE2): period-30 descriptor repeat, exhaustive stride search

Read-only analysis over the 6792+ s-dumps; no code changed by this
workstream (docs append only). Evidence: runs
`input-0x70726f6792/6793/6797/game.log` (the only 6792-6797 runs
containing `[visibility]` lines; 6794/6795/6796 contain none — verified
by grep, contradicting any assumption they carry dumps). Stale
6788/6790 excluded. Each of the three runs logs one 48-word s-dump
(`words_dumped=48`, `probe_bytes=360`, `seg_remain=360`), one
`q72-ident` (12 words), one `c-ticket` (8 qwords of C), and four
`layout-probe` lines (the §7 candidates, all `sentinel_pop=0`,
`class=no-terminator`). Pooled corpus: 144 words. Analysis scripts
were inline read-only Python over the log lines.

### 8.1 Autocorrelation: the ~30-word repeat is real and exact-period

Word-category classes (zero, `1`, `2`, ptr-hi `0x10`, float-1.0
`0x3f800000`, `0xfb`, `0xd21bxxxx` magic, small-int, ptr-lo-like
`0x08..-0x1f........`, other) make the comparison value-robust across
sessions (different allocation bases). Pooled shift-match rates:

| Shift (words) | Exact match | Category match | Pairs |
|---:|---:|---:|---:|
| **30** | **38/54 = 0.704** | **52/54 = 0.963** | 54 |
| 2 | 39/138 = 0.283 | 52/138 = 0.377 | 138 |
| 28 | 15/60 = 0.250 | 21/60 = 0.350 | 60 |
| 32 | 12/48 = 0.250 | 16/48 = 0.333 | 48 |
| all other shifts 1..47 (excl. 30) | — | mean 0.132, median 0.122, max 0.377 | — |

Per dump at shift 30: exact/category = 13/18, 13/18, 12/18 and
18/18, 18/18, 16/18 for 6792/6793/6797 — cross-dump consistent
(≥2 dumps requirement met in all three). The only category
mismatches are 6797 res1 (`1` vs `0`) and res4 (`0xd21bdf2c` vs
`0xd21c1010` — the latter falls outside the `0xd21b` magic class).
Words 0..29 vs 30..47 differ exactly where a second descriptor
instance should differ: res2 (id/hash word), res4 (magic low bits),
res6 (count: 137→547, 1043→18), res13 (size: 100→426, 704→12).

Decisive identity proof (all three dumps):

- res14 (byte +56, the `q56`/C pointer): word14 **==** word44,
  exact, in every dump — both entries share the same C object.
- res16 (byte +64): word16 = `srt+8`, word46 = `srt+128` =
  entry1+8; difference exactly `0x78` = 120 in every dump — the
  self-pointer field increments by exactly one 120-byte entry.
- res20 (byte +80): word20 = `srt+16` in entry0 (entry1's at
  word50 is beyond the dump).

A single 360-byte struct does not contain a field pointing at
itself+128 whose +120 counterpart points at itself+8 relative to
the second head. This is an AoS array of 120-byte (30-word)
descriptor entries, at least two visible, and `remain=360` bytes =
3 × 120 exactly predicts a third entry at word 60 (untestable from
a 48-word dump). Note the ident `w128` is word32 = entry1 res2:
the hook's SRT+128 field read crosses the entry boundary, which is
consistent with (and mild evidence for) the AoS reading over a
single-struct reading.

### 8.2 Slot-internal field map at stride 30 (120 B descriptor)

Entry0 is fully visible (words 0-29); entry1 is visible through
res17 (word 47). Categories are unanimous across the three dumps
at 44/48 word positions (exceptions: words 2, 31, 32, 34 — all
id/count-class words).

| Res (word) | Byte | Value shape | Reading |
|---:|---:|---|---|
| 0 | 0 | `2` (all dumps, both entries) | kind/version head — **not** a guest sentinel (30/-1) |
| 1 | 4 | `1` (6797 entry1: `0`) | flag/count |
| 2 | 8 | ptr-lo-like / hash (differs per entry) | id |
| 3 | 12 | `0xb4`/`0xb5` (180/181) | size-like |
| 4 | 16 | `0xd21bxxxx` magic | magic/id |
| 5 | 20 | `0xfb` (251) | constant tag |
| 6 | 24 | small count (differs per entry) | count |
| 7-11 | 28-47 | all zero | reserved/null fields |
| 12 | 48 | `1` | flag |
| 13 | 52 | small (differs per entry) | size/count |
| 14-15 | 56-63 | qword ptr = C (`q56`), **shared** by both entries | q56 |
| 16-17 | 64-71 | qword ptr = self+8 | self-pointer |
| 18-19 | 72-79 | qword ptr = q72 buffer | q72 |
| 20-21 | 80-87 | qword ptr = self+16 | self-pointer |
| 22-23 | 88-95 | zero (`q88`) | null |
| 24 | 96 | `0x3f800000` (float 1.0 bits; ident `q96` lo) | scale/field |
| 25-28 | 100-115 | zero | reserved |
| 29 | 116 | `0x3f800000` | scale/field |

Pointer-likeness is concentrated exactly at res14/16/18/20
(qword-aligned lo/hi `0x10` pairs) — a descriptor field layout,
not packed records. The two `1.0` fields (res24, res29) are the
only non-trivial float-valued words in the corpus.

### 8.3 Exhaustive visibility-slot search: decisive negative for this buffer

Full search over every stride 2..48 words × slot-start phase
0..stride-1 × sentinel_off 0..stride-1 × record_off ∈ {0,1,2,4}
(record fitting the stride, sentinel outside the record):
**44,483 tuples**. Scoring: sentinel concentration (words ==30 or
==0xffffffff at sentinel positions), 6-word record plausibility
(all finite, min≤max per axis), cross-dump consistency.

- **Sentinel: maximum hits over all 44,483 tuples = 0.** Pooled,
  0/144 words equal 30 or 0xffffffff anywhere, so no tuple at any
  alignment can score. The hook's own `sentinel_pop=0` on all four
  §7 candidates in 6792/6793/6797 is thus not an alignment miss —
  the values do not exist in this buffer.
- **Records (strict):** requiring finite floats with magnitude 0
  or ≥1e-4 (≤1e6) and min≤max, **zero** 6-word windows pass
  anywhere in any dump (top strict score over the full search is
  0.0). No plausible AABB record exists in this span.
- **Records (loose) artifact:** with denormals allowed, passing
  windows are only at word offsets 7-11, 21, 25-26 (zero-run
  edges) and their +30 counterparts — the apparent
  `{stride=14, phase=7, rec=4}` top hit (6/6 loose) is composed of
  denormal bit patterns (`1.4e-45`, `1.2e-32`, …) read from small
  ints and pointer lows. It collapses to 0/6 under the strict
  magnitude test and must not be probed as a record layout.
- Prior candidates on this buffer (per dump, sentinel words):
  `{12,0,4}@0`: `[2, 1, 1.0, …]`; `{10,0,4}@0`: `[2, 0, ptr, 2]`;
  `{12,0,4}@+4w`: `[0xd21b…, ptr, 0]`; `{16,0,4}@0`: `[2, ptr, …]`
  — every sentinel position lands on a descriptor head, a pointer,
  or a float-1.0, never on 30/-1, in all three dumps.

### 8.4 AoS vs SoA

Modulo-stride category consistency (mean per-residue modal share,
pooled) peaks at stride 30 (0.978; caveat: large strides are
trivially inflated by few samples/residue — the §8.1
autocorrelation, not this, is the proper period test). The best
SoA (plane-major: word `k*N+j` = field j of slot k) scoring over
all N×F≤48 reaches only 0.725 (N=2, F=20), i.e. no SoA plane
layout explains the data, while the AoS period-30 reading
explains it exactly, including the `+0x78` self-pointer identity
that no SoA permutation produces. **SoA rejected; layout is
AoS descriptors.**

### 8.5 Reconciliation with §7 guest decode

- **Ticket/C evidence:** the `c-ticket` lines dump only the first
  8 qwords of C — the same `"1234"` descriptor object (§7.2):
  q0 = `"1234",24`; q1 = C+0xe0; q2 = other-region ptr
  (`0x10649ee000` class); q3 = 0; q4 = C+0x90; q5 = C+0x60;
  q6 = q7 = 0. No small ticket/index words appear in the dumped
  range, so the Loop C slot-step permutation (§7.3) is **not**
  derivable from `c-ticket` as logged. Both §8 entries share this
  same C, consistent with C being a context/ticket object for the
  whole dispatch, not per-descriptor state.
- **`v13` indexing:** §7.1 gives `v13` = q72-buffer word at
  `thread>>2`, used as the s48 (SRT buffer) index with sentinel
  @+0 and record @+4..+9. Under the §8.2 map, if `v13` values
  were descriptor starts (multiples of 30 words), the sentinel
  word would be the constant `2` — live by the guest
  `!=30 && !=-1` test — and the "record" would be
  magic/tag/count/zeros, which is not an AABB. Either `v13` never
  takes such values in these runs (degenerate dispatch), or the
  s4 buffer fb3c actually indexes is **not** the scored candidate
  this dump came from (H2 strengthened: the hook's
  first-plausible-candidate acceptance, §7.4 H2, likely picked an
  array of resource descriptors rather than fb3c's staging
  buffer). The dumps alone cannot distinguish these two; §8.8
  lists the evidence that can.
- **Ticket-driven termination (§7.1) is unchanged:** guest
  termination never depended on a sentinel word, so the absence
  of 30/-1 here falsifies this buffer as the staging buffer under
  the §7.1 decode — it does not falsify the decode itself.

### 8.6 Ranked hypotheses (VIS-RE2)

| Rank | Hypothesis | Evidence | Confidence |
|---:|---|---|---|
| R1 | Dumped buffer = AoS array of 120 B (30w) descriptors, ≥2 entries visible, likely 3 in the 360 B segment; **not** visibility slots | Shift-30 category 52/54 vs ≤0.38 all other shifts; exact 38/54; self-ptr +0x78 identity ×3; shared q56 ×3; mod-30 field map §8.2 | Very high |
| R2 | This scored candidate is the wrong struct for fb3c's staging buffer (§7 H2); real staging buffer is another s4/s5 candidate | §7.1 decode + §8.3 (no sentinel/record anywhere in 144 words, 44,483 tuples) + descriptor (not record) field map | High |
| R3 | fb3c dispatch degenerate/no-op in these runs (`v13` never selects real slots) | Possible; indistinguishable from R2 from dumps alone; Loops A/B gated off per §7.4 | Medium |
| R4 | Some visibility stride {10,12,16,30,…}@{0,+4w} fits **this** buffer | Sentinel hits = 0 for every tuple; strict records = 0 windows | **Rejected** |
| R5 | Buffer is SoA / interleaved planes | Best SoA 0.725 vs AoS period-30 exact identities; self-ptr arithmetic | **Rejected** |

### 8.7 Recommended probe-set changes (for the VIS hook owner; log-only)

On **this** buffer (the currently accepted scored candidate):

- **Remove as visibility candidates:** `{12,0,4}@+0w`, `{10,0,4}@+0w`,
  `{12,0,4}@+4w`, `{16,0,4}@+0w`. Rationale: sentinel_pop=0 in
  6792/6793/6797 hook lines and provably 0 hits for any tuple
  (§8.3); §7.1 termination semantics make further runs on this
  buffer uninformative for stride. Keep at most `{12,0,4}@+0w`
  as a one-line control.
- **Add (descriptor-structure test, explicitly not a visibility
  layout):** `{30,0,4}@+0w` with expected signature
  `first_sentinel=2`, pointer-pair concentration 1.0 at +14w
  (q56), record words = magic/tag/count/zeros (strict record
  plausibility 0). If a future run deviates, R1 is wrong and the
  buffer changed role — worth one log line, not a probe slot.
- **Do not add** the loose-score `{14,*,4}@phase7` artifact
  (§8.3) in any form. Additionally recommend the hook's
  record-plausibility scoring adopt a magnitude floor
  (0 or ≥1e-4) so denormal bit patterns from ints/pointers
  cannot rank as records — log-only scoring change.
- **Extend the s-dump to the full 90 words (360 B)** and log all
  s4/s5 candidates (§7.5 item 3, still outstanding). Predicted
  under R1: descriptor heads `2` at words 0/30/60; res24/res29
  float-1.0 at words 54/59 and 84/89; word48 (entry1 res18) =
  same q72 ptr as word18 if shared; word50 (entry1 res20) =
  `srt+136`; word76 (entry2 res16) = `srt+248`, word46-style
  self-pointer at entry2+8. Any deviation falsifies R1 cleanly.

On the **correct** buffer (once identified by candidate
enumeration): the §7.5 order stands unchanged —
`{10,0,4}@+0w`, `{12,0,4}@+0w`, `{12,0,4}@+4w`, `{16,0,4}@+0w` —
plus `{30,0,4}@+0w` as descriptor control. No stride can be
recommended for the staging buffer from the present dumps; the
binding constraint is buffer identity, not stride.

### 8.8 Discriminating runtime evidence still needed

1. Full 90-word dump of the accepted candidate (tests R1
   predictions §8.7, incl. the third entry at word 60).
2. Enumeration of **all** s4/s5 candidates passing the
   q72-plausibility check with q56/q72/q88/q96/w128 (H2/R2
   discriminator; §7.5.3). R2 predicts a second candidate whose
   buffer contains 30/-1-headed slots; R3 predicts none.
3. Actual `v13` values for active lanes (q72 words at
   `thread>>2`) and C-buffer words beyond the first 16 words at
   index `v13` (ticket permutation fields @0x4bc/0x650) —
   decides R2 vs R3 and gives the true slot step if R2's buffer
   is found.
4. Dump-length logging (`s_seg.remaining`/`probe_bytes`,
   §7.5.4) so future dumps state their own span; the 6792+ format
   now emits all 48 words, but words 48-89 remain unlogged.

Cross-reference: §9 (appended concurrently, renumbered) gives the
composite-score ranking over sentinel_off=0 tuples and recommends
retaining the §7 tuples as controls on any newly identified
candidate — consistent with §8.7's "keep on the correct buffer".

## 9. RE2 addendum 2026-12-11 (VIS-RE2 scored-ranking supplement to §8): SRT s-dump structure in 6792/6793/6797

Numbering note (append collision resolved 2026-12-11): this scored
ranking was appended as a second "§8" while §8 above was being
written; renumbered to §9 without altering its body. §8 carries the
exhaustive sentinel_off-varying search (44,483 tuples), the AoS-vs-SoA
test, and the `+0x78` self-pointer identity proof; §9 carries the
composite-score ranking over sentinel_off=0 candidates (4,486 tuples)
and the control-tuple recommendations. Conclusions agree: period-30
descriptor rows, no slot layout in this buffer, stride 30 not promoted.

Read-only analysis; no code changed. Evidence: `s-dump` lines in
`gameplay/input-0x70726f67{92,93,97}/game.log` (48 words each,
`probe_bytes=360`), plus the `c-ticket`/`q72-ident`/`layout-probe` lines
of the same hook firing. Runs 6794/6795/6796 have **zero** `[visibility]`
lines; 6792/6793/6797 have 12 each. Log sha256[:12]: 6792 `d41ebcd98985`
(3,845,790 B), 6793 `bda4c3aefbbc` (3,786,595 B), 6797 `8b2faa63b053`
(3,873,792 B) — three distinct runs; stale 6788/6790 (identical shas to
each other, §7) excluded. SRTs: 6792 `0x101b2be1b8`, 6793 `0x101a46da18`,
6797 `0x101b2079e8`; all `remain=360`, `q88=0`, `q96=0x3f800000`,
`alt_d88zero=1`.

### 8.1 Method

All strides 2..48 words × base 0..stride-1 × record_off ∈ {0,1,2,4}
(4,486 valid candidates with record_off+6 ≤ stride), scored aggregated
over the 3 dumps (slots = positions where sentinel@base+k·stride and
the 6-word record fit in 48 words):

- `sentinel_rate`: sentinel word ∈ {30 (0x1e), 0xffffffff}.
- `ordered_lit`: 6 record words all finite as f32 (exponent ≠ 0xFF) and
  min≤max component-wise. **Note:** no word in any dump has exponent
  0xFF, so "all finite" is vacuous here (144/144 words finite).
- `ordered_plaus` (stricter variant): additionally every component is
  0 or 1e-4 ≤ |f| ≤ 1e7 (drops pointer-lows read as ~1e-22 f32, small
  ints read as ~1e-43 denormals, and `0xd21bxxxx` read as ~−1.7e11).
- `ptr_conc`: max over intra-slot offsets of the fraction of slots whose
  word there is pointer-like. Pointer-like word = a qword
  `0x10_xxxxxxxx` half: hi word `0x00000010`, or lo word immediately
  followed by hi `0x10` (lo tops seen: `0x1b…` SRT-self, `0x0a…`/`0x08…`
  C/q72 heap, `0x15…`/`0x10…`/`0x5f…` other heaps).
- `repeat`: fraction of same-offset word pairs across slots within a
  dump that are equal **and both nonzero**.
- combined `score = 3·sentinel_rate + 2·ordered_rate + ptr_conc +
  repeat − ptr_in_record_rate` (reported for both ordered variants).

### 8.2 Decisive negatives (unchanged from §7, now on the SRT buffer)

- **Sentinel hits: 0/144 words**, at every position, every dump, under
  every stride/offset tested. No word equals 30 or 0xffffffff anywhere
  in the 48-word spans. This matches the hook's own
  `layout-probe … sentinel_pop=0` lines (idx 0..3, all three runs).
- **Plausible records: 0.** `ordered_plaus` (>0, ≥3 nonzero components)
  occurs for **no** valid candidate over all 3 dumps. The literal
  `ordered_lit` winners (below) are zero-run windows.
- No ±inf words; the only normal-magnitude f32 in the spans besides
  pointer-lows is `0x3f800000` (1.0f) at words 24 and 29 (every dump).

### 8.3 The 30-word block repeat (EVIDENCE-6797 hint confirmed)

Word-equality autocorrelation, aggregated over the 3 dumps: lag 30
scores **38/54 = 0.704** raw and **23/38 = 0.605** nonzero-restricted —
the next best lag is 26 at 0.207 (nonzero-restricted). Same stride wins
in each dump individually (13/18, 13/18, 12/18 equal pairs at lag 30).
Unequal pairs at lag 30 (6792): offsets 2, 4, 6, 13, 16 only — i.e.
`ptr-ish/hashed` word 2 (`0x15ceee90`→`0x15c9acf0`), word 4
(`0xd21b0000`→`0xd21b066c`), count word 6 (`0x89`→`0x223`), word 13
(`0x64`→`0x1aa`), and the self-pointer at 16 (`SRT+8`→`SRT+128`).
31/48 word positions are byte-identical across all three sessions.

So the 360-byte SRT segment is **3 blocks of 30 words (120 B)** — the
The 48-word dump covers block 0 fully and block 1 words 0..17.
120 B is exactly the §1 Loop-B D-row size, and `remain=360 = 3×120`.
Block field map (base 0, offsets in words; values per dump vary only
where noted):

| Off | Words (block0) | Reading |
|---:|---|---|
| 0 | `2` (always, both blocks) | head/count field |
| 1 | `1` (6797 block1: `0`) | flag |
| 2 | `0x15ceee90` / `0x109eee90` / `0x5fb772a0` | heap word; block1 (=SRT+128) is exactly the ident `w128` in all 3 runs |
| 3 | `0xb4`/`0xb5` (180/181, constant per run) | size-like |
| 4 | `0xd21b0000`…`0xd21bdf2c` | hashed/ptr-ish word (≈ −1.66e11 as f32, not an AABB coord) |
| 5 | `0xfb` (251, always) | count-like |
| 6 | `0x89`/`0x413`, block1 `0x223`/`0x12` | varying count |
| 7..11 | `0` | zero run |
| 12 | `1` | flag |
| 13 | `0x64`/`0x2c0`, block1 `0x1aa`/`0xc` | varying count |
| 14..15 | qword ptr = **q56 (C)** (`0x10_0a7c3570` etc.) | identical in block1 |
| 16..17 | qword ptr = **SRT+8** (block1: SRT+128) | self-pointer, block-relative +8 |
| 18..19 | qword ptr = **q72** (block0 only; block1 = word 48, not dumped) | |
| 20..21 | qword ptr = **SRT+16** (block1: SRT+136, not dumped) | self-pointer, block-relative +16 |
| 22..23 | `0` (= ident q88 lo/hi in block0) | null |
| 24 | `0x3f800000` (1.0f; = ident q96 lo in block0) | float 1.0 or packed field |
| 25..28 | `0` | |
| 29 | `0x3f800000` (1.0f; byte +116 = §1 `s10` word position) | repeats every block |

The ident fields q56/q72/q88/q96 all land inside block 0 (words
14/18/22/24) and w128 inside block 1 (word 32) — consistent with either
"one 360 B SRT struct" or "array of three 120 B descriptor structs";
the pointer pattern (each block points at C, at q72, and at itself
+8/+16) strongly favours the latter: this segment is an array of
descriptor rows, not of {sentinel, AABB} staging slots.

### 8.4 Ranked hypotheses (combined score, aggregated 3 dumps)

| Rank | Candidate {stride, base, sentinel_off=0, record_off} | score_lit | score_plaus | sent | ord_lit | ord_plaus | ptr_conc | repeat |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| 1 | {30, 7, 0, 0} (= base7/8/9 rotations) | 3.667 | 1.667 | 0/6 | 6/6 | 0/6 | 1.00 | 0.67 |
| 2 | {30, 5, 0, 4} | 3.625 | 1.625 | 0/6 | 6/6 | 0/6 | 1.00 | 0.62 |
| 3 | {30, 0, 0, 4} ← guest offsets at block base | 1.605 | 1.605 | 0/6 | 0/6 | 0/6 | 1.00 | 0.61 |
| 4 | {16, 0, 0, 4} (existing control) | 0.632 | 0.595 | 0/9 | 0/9 | 0/9 | 0.67 | 0.04 |
| 5 | {12, 0, 0, 4} (existing control) | 0.992 | 0.201 | 0/12 | 4/12 | 0/12 | 0.50 | 0.03 |
| 6 | {12, 4, 0, 4} (existing control) | 0.926 | 0.222 | 0/9 | 3/9 | 0/9 | 0.33 | 0.00 |
| 7 | {10, 0, 0, 4} (existing control) | 0.220 | 0.151 | 0/12 | 0/12 | 0/12 | 0.25 | 0.15 |

(All ordered_plaus counts are 0, so ranks 1–3 under score_plaus are
decided by ptr_conc+repeat alone.)

Reading of the ranking:

- **Ranks 1–2 are degenerate rotations of the stride-30 period.**
  {30,base7,rec0} records are words 7..12 = `0,0,0,0,0,1` — trivially
  "ordered" under the literal definition, with `ordered_plaus = 0`.
  They calibrate the false-positive rate of `ordered_slots`; they are
  not slot layouts. Any base ≡ const (mod 30) inherits the period;
  only base 0 is anchored by field semantics (head `2` at offset 0,
  size `0xb4` at 3, `251` at 5, pointers at 14..21, `1.0f` at 24/29).
- **Rank 3 is the honest guest-model test at the block period:**
  sentinel@+0w = `2` (live under §7's `!=30 && !=-1` rule, but never a
  sentinel id), record@+4..9w = `{0xd21b…, 251, count, 0, 0, 0}` —
  fails min≤max in 6/6 slots (component 1: tiny-positive int-word
  ≤ 0 is false) and every "record" contains the `0xd21b…` word.
  Under §7's proven offsets, a 30-word slot in this buffer does not
  contain an AABB record either.
- Existing controls {10,12,16} score only on stray pointer offsets;
  {12,0,4}'s 4/12 literal-ordered slots are likewise zero-run windows
  (`ordered_plaus = 0`), consistent with the hook logs'
  `sentinel_pop=0` / `no-plausible-layout` verdicts in all 3 runs.

### 8.5 Reconciliation with §7 guest decode

§7 (H1) predicted sentinel/record structure in the SRT (s48) buffer at
stride ≥10 with sentinel@+0w, record@+4..9w. The 6792/6793/6797 dumps
refute the *slot* reading of this buffer at every stride ≤48, while
confirming a different structure §7 did not model: a 120 B-period
descriptor array. Three reconciliations, in order:

1. **Wrong-struct identification (H2 strengthened).** The buffer the
   hook calls SRT is an array of 3 descriptor rows (each naming C and
   q72). The guest-decode fb3c SRT signature is not present
   (q88=0, q96=1.0f-bits, w128 = block1 offset-2 word). If the real
   fb3c SRT is a different s4 candidate, its slot array has still
   never been dumped. The §7.5 candidate-enumeration discriminator
   (log *every* s4/s5 candidate passing the q72 check, not just the
   first accepted) remains the cheapest decisive step.
2. **Degenerate no-op dispatch.** §7 notes Loops A/B are gated by the
   head-word check (@0xf4–0xfc → Loop C), so a dispatch whose real SRT
   is this descriptor array could still be inert. But then the
   records/sentinels §7 expects are simply absent by construction —
   either way, no layout parameters make this buffer terminate.
3. **Ticket-derivation of stride: not derivable from these logs.**
   The `c-ticket` lines dump C (q56 target) words 0..15, and they are
   the same `"1234"`-header object shape as q72 (words
   `34333231 00000018 ptrlo 00000010 ptrlo 00000010 0 0 ptrlo
   00000010 ptrlo 00000010 0 0 0 0`), not packed ticket countdowns.
   Reading §1's permute decode on them yields garbage destinations,
   and no C/q72/SRT word in evidence equals 30 or encodes a 30-word
   step. The 30-word period is a **buffer-layout constant (120 B
   rows)**, not a ticket step: `v13` values (q72 words at
   `thread>>2`) in evidence are `0x34333231, 24, ptrlo, 16, ptrlo, 16,
   0, 0, ptrlo, 16, ptrlo, 16` — 5/12 exceed a 90-word (360 B) SRT
   bound outright, and the in-bound ones are header/size constants
   (24, 16, 0), not a +30 arithmetic progression. If the guest truly
   indexes s48 by these `v13`, either the s48 resource is far larger
   than the hook's 360 B segment reading, or those lanes are gated
   off — §7's decode cannot be exercised on this buffer as dumped.

Net: stride 30 should **not** be promoted to a slot-layout hypothesis.
It is the period of the descriptor rows this buffer actually holds.
§7's {10,12,16}@record_off4 candidates remain untested on the *real*
SRT buffer (never yet dumped) and falsified only on this buffer.

### 8.6 Recommended probe additions (log-only, exact tuples)

Add to the hook's layout-probe set, in order:

1. `{stride=30, sentinel_off=0, record_off=4, base_words=0}` — the
   120 B block under guest offsets; the honest test of "block as slot".
   Expected on this buffer: sentinel_pop=0, ordered_lit=0.
2. `{stride=30, sentinel_off=0, record_off=4, base_words=5}` — literal
   score runner-up; expected ordered_lit=6/6 via zero-run, i.e. a
   built-in false-positive control for `ordered_slots`.
3. `{stride=30, sentinel_off=0, record_off=0, base_words=7}` — pure
   degenerate control (records `0,0,0,0,0,1`); expected
   ordered_lit=6/6, ordered_plaus=0/6. Any future layout whose only
   support is of this shape should be scored like this one.

Keep existing `{12,0,4}@+0w`, `{10,0,4}@+0w`, `{12,0,4}@+4w`,
`{16,0,4}@+0w` as controls on any newly identified SRT candidate.
Scoring note for the hook: add `ordered_plaus` (magnitude-filtered,
§8.1) and `ptr_in_record` to the layout-probe log line alongside
`ordered_slots`; on 6792/6793/6797 data, literal ordered counts are
100% zero-run artefacts and must not be used to promote a layout.

Discriminating runtime evidence, cheapest first:

1. **Full-width + post-dispatch SRT dump.** Extend s-dump from 48 to
   all 90 words (360 B): the descriptor reading predicts block 2
   (words 60..89) repeats offsets 14..21 pointers (C, self+8, q72,
   self+16) and `1.0f` at words 84/89. Re-dump the same buffer after
   the dispatch: if fb3c ran on it, words 38..43 (A+152..175, §1 tail
   store) become merged-AABB normal floats and slot records at
   `v13+4..9` change, while descriptor pointers stay fixed. No change
   ⇒ this buffer is not fb3c's s48 (H2) or the dispatch was inert.
2. **Candidate enumeration** (§7.5.3): log all s4/s5 candidates. H2
   predicts a second candidate whose buffer shows sentinel-word
   concentration across slots and/or normal-magnitude ordered records
   at some {stride,0,4}; H1 predicts none.
3. **Multi-dispatch sentinel concentration.** Sample the same site
   over ≥10 dispatches: a real slot array keeps sentinel ids stable
   per intra-slot offset (words ∈ {30,-1} or stable live ids); the
   descriptor reading predicts offset 0 = `2` and offset 3 =
   per-session constant (180/181) in every sample, with offsets
   2/4/6/13 varying per instance. `ordered_slots` persistence only
   for zero-run rotations ({30,7,0}/{30,5,4}) is the signature of the
   artefact, not of records.
4. **`v13` sanity log.** Log q72 words 0..15 against the s48 segment
   bound at the hook; if the real SRT candidate is found, its q72
   words should be small SRT word indices (<words/4) in active lanes
   — a cheap ident check that would have rejected the 6792/6793/6797
   candidate (5/12 words ≥ 0x34333231-scale).

## 10. RE3 addendum 2026-12-11 (VIS-RE3): SRT ident code map, root cause, corrected ident

Read-only re-analysis; no code changed, no build/run. Evidence: VIS hook
in `renderCompute.cpp` (working tree; line numbers below are as read —
the file is being edited concurrently by other workstreams and the hook
moved +87 lines during this session), guest decode/IR
(`fb3ca6c727da6121.log` lines 1–90, 640–705, 1470–1515), run logs
6792/6793/6797 (`[visibility]` lines, incl. `srt-candidate src=scored`),
`FindBuffers` (`descriptors.cpp:4730-4836`), `ShaderBufferResource`
(`shaderBindings.h:27-67`), `ConsumerRangesOf` (`renderCompute.cpp:1607`).

**Log-proven headline:** in all three runs the accepted SRT is
`srt-candidate src=scored idx=4 accepted=1` — i.e. the s4/s5 path
produced *no* accepted candidate, and the scored fallback over
`buffer_sources` accepted buffer index 4 (the 3×120 B descriptor array,
§8). The `ident` line itself does not record the source; only the
`srt-candidate` lines do.

### 10.1 Ident code map (what the hook actually reads)

| Step | Location | Behaviour |
|---|---|---|
| Candidate addrs | `renderCompute.cpp:5965-5973` (resources `user_data[4..5]` masked-48 + raw, then `cs_user_sgpr.value[4..5]` masked-48 + raw) | `srt_guest` candidate = guest SGPR pair s4:s5 as a 64-bit address. Masked form = `ShaderBufferResource::Base48` (hi word `&0xffff` via mask48); raw form pollutes bits 48+ with descriptor stride bits — dead but harmless |
| Segment match | `vis_find_segment` `:5774-5792`; `seg.remaining = src.size - (guest - src.address)` `:5787` | Searches `descriptor_stage->buffer_sources` for a source containing the candidate with ≥136 B remaining. **`remain` is this host segment remainder** — never a guest size field |
| s4s5 acceptance | `:6007-6014` | Downloads 136 B, reads qword at **candidate+72**, accepts (first-wins) iff `vis_plausible_ptr(q72 & mask48)` (`:5800-5805`: nonzero, 4-aligned, `≥0x10000000`, `<0x20000000000`, 48 B mapped). Rejected candidates are **not logged** (the `srt-candidate src=s4s5` log at `:6023` is inside the plausible branch only) |
| Scored fallback | `:6041-6090` | If no s4s5 accepted: scan every `buffer_sources` entry ≥136 B; score +2 if word@+72 plausible pointer, +1 if word@+56 plausible pointer; accept argmax iff score ≥2 (`:6071`). The +56/+72 words are read as *absolute pointers* |
| Size used | `srt_bytes=min(remain,256)` `:6094`; `probe_bytes=min(remain,64KiB)` `:6179` | `remain=360` ⇒ the accepted source's host size (`FindBuffers` `source={Base48, descriptor.GetSize()}`, `descriptors.cpp:4833`; `GetSize`=stride×NumRecords or NumRecords, `shaderBindings.h:40-42`) minus candidate offset (0 here). 360 = that descriptor's declared size — consistent with §8's 3×120 B rows, but the log never prints the source descriptor fields, so 3×120 vs 360×1 B is not distinguishable from logs alone |
| Field diagnostics | ident line `:6114+` (q56/q72/q88/q96/w128) | Log-only; no gate uses q88/q96/w128. `w128` at +128 lands in block 1 (§8) because the accepted buffer is not the struct the offsets were taken from |
| Record source | `s_guest = srt_guest` `:6192`; probe over downloaded segment `:6185` | Shadow/replace/compare all inherit this one identification (see §10.5) |

Wrong-sreg / off-by-one-field verdicts, explicitly:

- **Wrong sreg: no.** s4:s5 is the correct pair (guest `GetUserData s4/s5`,
  IR %5/%6; s0–s3 is the Loop-B row descriptor, probe @0x31c). Both the
  resources and CS-SGPR forms are tried; for compute,
  `program.user_data_base=0` (`pipelineShaderOptions.h:60-72` sets 8 only
  for vertex), so the resources path is live.
- **Off-by-one field: no.** +56/+72/+88/+96/+128 are the guest-proven
  S_LOAD offsets (probe @0x70/@0x1c/@0x48/@0x110/@0x34).
- **Follows a pointer-to-descriptor instead of the descriptor's buffer
  pointer: yes, in effect — twice over.** (i) The scored scan treats any
  bound buffer as a struct-with-pointers and accepts the first whose
  in-memory +72 qword is a plausible absolute pointer; descriptor-row
  arrays satisfy this by construction (every 120 B block names C/q72/
  self, §8.3). (ii) The s4s5 acceptance test makes the same assumption
  about the real SRT (next section).

### 10.2 Guest reconciliation: +56/+72 are byte offsets, s48 is guest-built

Re-reading the probe decode + IR against §1/§7 corrects two §1 rows
(appended here; §1 unchanged). The guest does **not** treat s4:s5 as a
pointer to a struct of absolute pointers:

- `S_LOAD_DWORDX2 vcc,s20(s4),off72 @0x1c` → `S_ADD_U32 s12,vcc_lo,s4 @0x28`
  (+carry into s13 via s21=`s5&0xffff`): index-source descriptor addr =
  **A + \*(A+72)**. IR: `%29=IAdd(%27,%5)`, `%41=GetBufferResource(%29,
  %38=hi|0x40000, %37=\*(A+128)>>2, 0x16204)` — stride field 4, NumRecords
  = index-region words.
- `S_LOAD_DWORDX2 vcc,s20,off56 @0x70` → `S_ADD_U32 s8,vcc_lo,s4 @0x7c`:
  ticket descriptor addr = **A + \*(A+56)**, NumRecords=\*(A+116) (s10),
  stride 4. IR %47 analogously.
- s48 (all Loop B/C record traffic): `s48=s4 @0x60`, `s49=(s5&0xffff)|
  0x400000 @0x58`, `s50=\*(A+88)` (`S_LOAD_X2 s50,off88 @0x48`),
  `s51=0x10016204 @0x68`. IR `%56=GetBufferResource(%5,%43,%40,0x10016204)`.
  Per `shaderBindings.h:37` (stride = fields[1] bits 16–29), `0x400000`
  encodes **stride 64**, and NumRecords=\*(A+88). §7.3's "no direct guest
  evidence" for 64 B slots is therefore superseded: 64 is the encoded
  descriptor stride. *Caveat:* whether the byte step between slots is
  exactly 64 B depends on index scaling in the MUBUF model (the emulator
  emitter scales `index*stride`, `spirvEmitterMemory.cpp:1741-1747`;
  a raw byte-offset index model cannot be excluded from decode alone,
  and the tail's `index=4, offset=24*(lane&3)` reload (IR %801–806) packs
  output 24 B-wise inside that region). The real-A dump (§10.4) decides;
  test set stays {10,12,16}@record_off4, with {16,0,4} now first.
- Tail store `BUFFER_STORE_X4 ...,s4,off152 @0x7e4` uses the host s4
  descriptor directly: merged AABB at A+152..175 (as §1).

Hence the REAL SRT buffer A is the allocation named by the s4 host
descriptor (s4–s7), and inside A: header fields at +56/+72 are small
**byte offsets** (ticket region, index region), +\88 = s48 NumRecords,
+116 = ticket NumRecords, +128 = index-region byte size. Predicted first
words of real A (vs §8's descriptor blocks): w14/w18 small multiples of
4 (offsets, `≥176` plausible since header+tail occupy 0..175),
w22 small nonzero (slot count), w29 small, w32 multiple of 4 with
`w32>>2` a plausible word count (≤ a few thousand), w38–43 = merged
output area (stale/zero pre-dispatch), and at the true slot base
(probably ≥ element 4, cf. tail index 4): sentinel word ∈{30,−1} or a
stable live id at slot+0w, record words slot+4..9w plausible finite
floats with min≤max, repeating per slot.

Do any §8 block fields point at a plausible slot buffer? Block fields
(byte offsets): +56→C object ("1234"-shape, §8.5), +64→self+8,
+72→q72 object ("1234"-shape), +80→self+16. **No.** Every target is a
descriptor object or self; none is a slot array. And under guest
semantics applied to this buffer, A+ptr targets (~2×2^44) are unmapped
garbage — the buffer cannot be a live fb3c A at all (its unconditional
early loads @0x1c/@0x50 would OOB). Either this dispatch's s4 was never
this buffer, or the dispatch was inert/skipped (note tick 58470 also
logs a dependency-blocked skip for fb3c).

### 10.3 Root-cause verdict

**Primary (high confidence): inverted acceptance predicate + permissive
scored fallback.** The hook accepts a candidate iff \*(cand+72) is a
plausible *absolute pointer* (`vis_plausible_ptr`). Guest semantics
require \*(A+72) to be a small *offset* (`s12=A+val`). The predicate is
therefore anti-correlated with the real SRT: a real A with a small
offset fails plausibility and is silently dropped (`continue` at
:6007-6009, unlogged), while descriptor-row buffers — whose +72 word
legitimately stores an absolute pointer to a sibling object — pass.
The scored fallback then amplifies this: +2 for the same inverted test,
+1 for +56 (same inversion), threshold 2 = q72 alone suffices. All
three runs accepted `src=scored idx=4` (score ≥3 presumably: both
+56/+72 are pointers to mapped objects), 360 B.

**Secondary (unresolved, code-consistent): real A may have no
≥136 B buffer_source segment at the s4 candidate.** The guest rebuilds
s48 in-shader (stride64, NumRecords=\*(A+88)); the host s4 resource's
snapshot descriptor (`value[6]`=NumRecords, `value[5]` stride bits) need
not match, and `FindBuffers` size for it could be <136 (e.g. stride-0
NumRecords<136) or the resource could be materialised as a derived/
indirect resource absent from `buffer_sources`. Both failure modes
produce exactly the observed logs (no s4s5 line, scored wins). §10.4's
logging discriminates.

### 10.4 Prescribed corrected ident (design only — no code in this workstream)

1. **Log every candidate, accepted or rejected** (throttled): for each
   s4s5 form (resources/CS × masked/raw): addr, segment ok + remaining +
   source index, host descriptor words s4–s7 (stride/NumRecords/size),
   raw q56/q72/q88/q96/w128, reject reason (`no-segment` /
   `too-small` / `offset-implausible` / `guest-size-zero`).
   For scored candidates log score components per index. This single
   change would have shown in 6792 why the real s4 lost.
2. **Primary identification = guest s4:s5 Base48 only.** The scored scan
   must not feed shadow/replace; keep it log-only as a side-by-side
   control dump (old candidate vs new candidate first 48w, same tick).
3. **Acceptance checks (all must pass, else fail-closed VisSrtIdent/
   VisCount, guest runs, no shadow plan):**
   - candidate segment resolves and remaining ≥176 (tail span), or
     guest-computed A size (below) is mapped;
   - `\*(A+88)` (s48 NumRecords) ∈ [1, 65536] and `×64B` (stride-model
     size) ≤ segment remaining + slack, or segment size used directly
     with `\*(A+88)*64 ≤ remaining` as cross-check;
   - offset sanity: `off56=\*(A+56)`, `off72=\*(A+72)` each 4-aligned,
     ≥176, `< A_size`, and `A+off` fully mapped — **not** pointer
     plausibility (invert the current test);
   - `\*(A+128)>>2` ≤ 8192 (index words) and `\*(A+116)` ≤ 65536;
   - slot-structure validation on the downloaded A words: for the
     winning layout ({16,0,4} first, then {12,0,4}/{10,0,4}, bases
     0 and 4w), require ≥8 complete slots, `size % stride == 0` (or
     documented slack), sentinel-word concentration: ≥50% of slot
     sentinel words ∈{30,−1} *or* first-word∈{30,−1} with the remainder
     stable small ids (not pointer-like), and `ordered_plaus>0`
     (§8.1 magnitude-filtered definition, not literal ordered_slots).
     Zero concentration ⇒ no-plausible-layout (existing bucket).
4. **Size/count source:** count := \*(A+88) (guest s48 NumRecords),
   slot byte size := 64×count under the stride model (else segment
   remaining); cross-check count == complete slots in probe slice;
   mismatch ⇒ fail-closed. `remain` (host segment) becomes a bound
   check only, never the size.
5. **Relative-address diagnostics:** c-ticket and q72-ident dumps must
   read `A+off56` / `A+off72` (guest addressing), not the absolute
   field values — the current dumps follow the inverted pointer model.
   Log A+off56/off72 words 0..15 (ticket/index evidence) pre-dispatch.

**Next-run proof plan (log-only until ident is proven):** one run with
(1)+(5) and the side-by-side dump. Expected if H-A holds: s4 candidate
logs `off72` small (reject reason changes from pointer-implausible to
accept), 48w dump shows header small-int fields at w14/w18/w22/w32 (not
pointers/self-ptrs, not 30w-periodic), sentinel concentration fires at
some {stride,base}; scored idx4 dump unchanged (control). If instead
s4 logs `no-segment`, H-B holds and the fix moves to materialisation
(host s4 resource size/presence), not the predicate. Post-dispatch
re-dump of real A: bytes +152..175 become merged floats; no change ⇒
dispatch inert on this A.

### 10.5 Blast radius of the wrong identification

- **dep_ranges / taint / DEFER: unaffected by the hook's choice.**
  `consumer_ranges` (:5362, taint) and the dep-block check (:5469+,
  capture dep_ranges pre-hook) are computed from `descriptor_stage`
  (`buffer_sources` + DMA windows, `ConsumerRangesOf:1607`) *before*
  the VIS hook (:5510) and never receive `srt_guest`/`s_seg`. The
  tick-58470 dependency-blocked skip fired on those ranges, not on the
  hook's pick. (Caveat: if H-B holds — real A absent from
  `buffer_sources` — those ranges themselves under-register A; that is
  a materialisation issue upstream of both dep logic and the hook,
  flagged by the same next-run logging.)
- **Hook-local uses of the wrong segment:** probe downloads + layout
  scoring (wasted work, correct fail-closed outcome today via
  `no-plausible-layout` at :6367 — sentinel_pop=0 always on this
  buffer), q72/c-ticket diagnostic downloads (read-only cache touches
  at wrong absolute addresses), and — only downstream of a passing
  probe, never reached here — shadow compare spans
  (`s_guest+16`/`srt_guest+152`/`+148`, :6706-6716/:6805) and the
  replace descriptor (output@+16, header@148/152, :6611-6616). Latent
  risk if a descriptor-row buffer ever produced sentinel_pop>0:
  shadow compares would read wrong spans (mismatch ⇒ evidence never
  reaches 64 zero-mismatch compares ⇒ replace stays blocked), but a
  live==0 compare with stale merged words matching the empty-native
  merged could in principle pass vacuously — another reason the
  scored path must become log-only (§10.4.2) rather than merely
  re-scored.
- **Summary for main:** fix ident at the predicate + guest-size level
  (§10.4), not stride tuning. {10,12,16}@record_off4 remain untested on
  the real A buffer; {16,0,4} is now the guest-evidenced first try
  (stride-64 encoding), pending the scaling-model discriminator in
  the real-A dump.
