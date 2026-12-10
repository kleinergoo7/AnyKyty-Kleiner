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
