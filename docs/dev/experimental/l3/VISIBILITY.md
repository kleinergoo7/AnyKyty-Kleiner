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
