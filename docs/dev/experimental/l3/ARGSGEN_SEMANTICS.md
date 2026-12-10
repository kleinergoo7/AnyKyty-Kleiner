# L3-SUBSYS-1 — indirect-args producer chain: recovered semantics + native contract

**Status:** offline analysis + standalone native module (`core/kyty/graphics/
native_backend/argsGen.{h,cpp}`, `backend/shaders/argsGen.comp`,
`backend/argsGenShaders.h`). No existing files edited, no GPU/game run, no
commit. Branch `experimental/engine-native-backend` @ `2e918ff057`.
**Method:** `kyty_rt_probe` (seed-base-10 `.code`, inside noble under the
phase-8 build flock) for all seven hashes below; logs/SPV in
`/mnt/hdd/anykyty-test/tools/probe-outputs/argsgen_<hash>.{log,spv}`.
Exit 2 = expected non-RT shader. `af6ed931…` and `27eed256…` exit 65 in
resource tracking (`GetImageResource dword 0 is not a valid runtime value`,
ResourceTracking.cpp:834) — their RDNA2 decode + pre-tracking IR are complete
and used here; no SPIR-V was emitted for them.

## 0. Headline correction to the workstream premise

The chain is **not** a family of args generators feeding one 16-byte draw
record, and no probed shader writes a `{count,instances,first,firstInstance}`
record. What exists is a visibility/cluster **append pipeline**:

`1c55…` builds a 3-D count/mask image → `01a4…` walks its planes →
`dfb6…`/`af6e…` (160×90-class direct) and `27ee…` (ComputeIndirect) sample
that image over 4–5 loops each and, in a shared tail, atomically **append
records** counted by a counter buffer `C` → `d812…` (40 words) **finalizes
indirect dispatch args** from `C[4]`/`C[5]` → `27ee…`/`bbaa…` run as
ComputeIndirect **consumers** (image/LDS kernels; `bbaa…` writes one
packed-f16×2 image value per invocation, no buffer stores at all).

The healthy family-draw slot at guest `0x106c007b80` = `{180,1,0,0}` (stride
16) has **no proven shader writer** in this set (consistent with
ENGINE_FUNCTIONS Rank 2: "writer-of-slot attribution still open"). The
native module therefore replaces the one stage that is provably args
generation — `d812…` finalization — device-resident, and exposes the
16-byte draw-record pack as an *integrator-proven* option (count word +
constant fields supplied by the integrator), never as asserted guest
semantics. Suppressing `dfb6/af6e/27ee/bbaa` would delete their real
sampling/filter work; they must stay guest dispatches (see §4).

## 1. Per-shader contracts

Resource names below are by SRT (s2/s4-based) load offset / register role in
the probe IR; guest buffer *addresses* are runtime descriptor values and
cannot be recovered offline. `C` = the append counter buffer.

### 1.1 `d812658aaf373e60` — args finalizer (40 words, loop-free, 1×1×1)

Exact semantics (decoded §0x00–0x98 + IR Blocks $1/$2, native IR collapsed
identically):

```
F      = *(u32*)( PTR(SRT+4744) + 136 )        // S_LOAD_DWORDX2 s2+4744, then +136
halve  = ((F & 1) == 1) && ((F & 2) == 0)      // S_BITCMP1 bit0; S_AND 2; cmp eq 0
in_lo  = IN[4]                                  // BUFFER_LOAD_FORMAT_X idx=4 from SRT s4+0 buffer
OUT1[0] = halve ? (in_lo >> 1) : in_lo          // V_LSHRREV 1; V_CNDMASK; store to SRT s4+32 buffer word 0
if (s6 != 0) OUT2[0] = IN[5]                    // BUFFER_LOAD idx=5 (same IN buffer); store to SRT s4+16 buffer word 0
```

Only word 0 of each output is written (dispatch-args word 0 = group count
X); words 1–2 of the 12-byte indirect-dispatch args are not touched by this
kernel. Flag bits ≥2 (other than bit1) are ignored. Zero/odd/max inputs are
ordinary values (shift, no clamp).

### 1.2 `dfb61ebd7af68339` / `af6ed931c440c2b1` — 160×90-class sampling + append tail

6628 / 4918 decoded instrs, 4–5 loops. Entry: per-invocation coordinate
`(s6,s7)<<3` (×8 sub-tile), `IMAGE_LOAD` of the count image (SRT s4+80 in
dfb6), exit unless `(word & 64) != 0` (`af6e` adds a parity `(s96+v18)&1`
offset into the same test). Main body: many `IMAGE_LOAD`s over SRT s2 image
descriptors (offsets 1600/2272/2784/3264/3936/4320-class) + `BUFFER_LOAD`s +
float sampling/reduction loops; these bodies differ between the two hashes
(af6e additionally reads a buffer record at SRT s2+384/+1520 and stores two
extra image values at the end).

Shared append tail (dfb6 PCs `0x6468–0x6624`, af6e `0x6c38–0x6dd8`, native-IR
Blocks $247–$258 / $254–$256; lane-uniform, one appending lane):

```
old0 = atomic_add(C, idx 0, 1)                    // BUFFER_ATOMIC_ADD glc=1
if (capacity_word > old0) {                       // READLANE of per-dispatch limit
    atomic_umax(C, idx old0, 1)                   // BUFFER_ATOMIC_UMAX idxen
    if (popcount/active-lane conditions) {
        old4 = atomic_add(C, idx 4, 1)
        packed = 0x02000000 | (coordA & 0x3fff) | ((coordB & 0x3ff) << 14)   // dfb6: 0x02000000|bits|...
        STORE_X3(record_buf, slot=old4, {packed, wordC, wordD})             // 12-byte appended record
    }
}
// dfb6/af6e only, second append:
old5 = atomic_add(C, idx 5, 1)
STORE_X2(buf2, slot=old5, {wordE, wordF | (cond ? 0x80000000 : 0) | (wordG << 22)})  // 8-byte record
```

`C` in the tail blocks is the SRT s4+144 descriptor loaded in the tail's
own basic-block region (dfb6 `0x10cc`, af6e `0x128c`); the record-buffer
descriptor (`s48`/`s0` register roles) is loaded in the surrounding unrolled
region and its SRT origin is **not uniquely attributable** from probe IR
(resource tracking collapses it) — recorded here as unresolved, not guessed.
Also 5 (dfb6) / 7 (af6e) tail `IMAGE_STORE`s write sampled values back to
count-image-like images. **No 16-byte record is ever stored.**

### 1.3 `27eed256d4d993c7` — ComputeIndirect sampling + same append tail

1741 decoded instrs. Entry reads a packed pair `BUFFER_LOAD_DWORDX2` from
SRT s4+112 buffer at index `s6` (lo16/hi16 split used for grid coords), then
the same sampling style (`IMAGE_LOAD`×13, loops). Its append tail
(PCs `0x1c88–0x1e98`, IR Blocks $154–$157) is instruction-identical in
structure to §1.2: `atomic_add(C,0,1)` → `atomic_umax(C,old0,1)` →
`atomic_add(C,4,1)` → `STORE_X3` 12-byte record
`{0x02000000 | (a & 0x3fff) | ((b & 0x3ff) << 14) | (c << 16), …}` at slot
`old4`, with `C` = SRT s4+80 resource. A second, ticket-only arm
(`0x1e44–0x1e98`) does `atomic_add(C,4,1)` + `STORE_X3` with a zeroed third
component when the main arm's variance test fails. It has **no** C[5]/X2
second append. Tail also `IMAGE_STORE`s sampled results.

### 1.4 `bbaaaaa9e966055a` — indirect consumer (not a producer)

738 words. Reads flag word (same SRT+4744/+136 pointer) bit0 at two sites,
reads a packed pair from SRT s4+0 buffer at index `s6`, then a long
unrolled neighbor-sampling sequence (`IMAGE_LOAD`×19 from SRT s4+16 /
s4+3232-class images, `DS_READ`×18 stencil reads, f16 arithmetic) ending in
exactly one `IMAGE_STORE` of a packed f16×2 value. Zero `BUFFER_STORE`, zero
atomics. Its dispatch dimensions come from the `d812`-prepared args; it
produces image data, not args.

### 1.5 `1c55d7dcf0bd821d` — count-image producer (296 words, 20×12-class)

Guards `(x,y)` against `IMAGE_GET_RESINFO` dims of the SRT s2+64 mask image;
loads mask word; on zero/nonzero paths walks source planes collecting
extremes with `V_MIN_U32 …, 11` clamps (plane-half ≤ 11), a
buffer-record-guided bit-clearing loop (SRT s2+384/+432/+560 buffers), then
13 `IMAGE_STORE`s (3-D image, SRT s2+128) of packed `{lo16,hi16}` plane
extremes at z = 0..12-class slots, popcount (`V_BCNT`) of 12 accumulated
words gating the z≥1 stores, and `0xffffffff` sentinel stores at z=0 for
empty columns. This is the image §1.2/§1.3 sample.

### 1.6 `01a41c887b7d7b42` — plane walk (44 words, 20×12-class)

Per `(x,y)` (scaled ×8): load z=0 packed word `W` from the 3-D count image
(SRT s4+16), `lo = W & 0xffff`, `hi = W >> 16`; loop while `lo <= hi`:
`lo++`, load `(x,y,lo)`; if nonzero, store it back at `(x,y,lo)` (propagates
the next nonzero plane word into slot `lo`) and continue while the ballot
gate holds. Never touches z=0 or any buffer. (Matches ENGINE_FUNCTIONS:
"only rewrites mask planes z=1..high".)

## 2. Chain contract (input → output, whole tick)

```
1c55 (20×12):   mask images + buffer records ──► count image (3D, packed lo/hi ≤11, z=0 sentinel -1)
01a4 (20×12):   count image z=0 ──► count image z≥1 (nonzero plane words propagated while lo≤hi)
dfb6/af6e (160×90): count image + sampling images ──► C[0]++, C[old0] umax 1, C[4]++ + 12B records,
                                                     C[5]++ + 8B records, image stores
27ee (indirect, args from d812 below): same image inputs ──► C[0]/C[4] appends (12B records), image stores
d812 (1×1×1):   C[4], C[5], flag F ──► OUT1[0] = halve(F) ? C[4]>>1 : C[4]          (27ee dispatch args)
                                   └─► OUT2[0] = C[5]  (iff s6≠0)                    (bbaa dispatch args)
bbaa (indirect, args from d812):  images + packed pair ──► 1 packed-f16×2 image store / invocation
(family draw):  {180,1,0,0} @ guest 0x106c007b80, stride 16 ── writer NOT in this shader set (open)
```

| Datum | Producer | Consumer | Proven? |
|---|---|---|---|
| Count image (packed lo/hi, ≤11) | `1c55…` | `01a4…`, `dfb6/af6e/27ee…` | yes (probe IR) |
| Plane propagation z≥1 | `01a4…` | `dfb6/af6e/27ee…` | yes |
| `C[0]` ticket, `C[old0]` umax-flag | `dfb6/af6e/27ee…` | same-tick readers (unattributed) | yes (atomic sites) |
| `C[4]` = 12B-record count | append tails | `d812…` word 4 | yes |
| `C[5]` = 8B-record count | `dfb6/af6e…` only | `d812…` word 5 | yes |
| `OUT1[0]` = halved `C[4]` | `d812…` | `27ee…` indirect dispatch | yes (structure); buffer identity runtime |
| `OUT2[0]` = `C[5]` | `d812…` (s6≠0) | `bbaa…` indirect dispatch | yes (structure); buffer identity runtime |
| Draw record `{180,1,0,0}` @ `0x106c007b80` | **unknown** (CPU? unprobed shader?) | family draws | **no** — do not assert `count==C[4]` |

Numerical sanity (not a bound): 180 appended records in the healthy capture
is consistent with `C[4]=180` at draw time, but consistency is not
attribution. The native draw pack (§3) takes the count word index as an
integrator parameter for exactly this reason.

## 3. Native module contract (`argsGen.{h,cpp}` + `argsGen.comp`)

One dispatch total (workgroup 64, lane 0 acts, `dispatch(1,1,1)`), device
resident in/out — counters and flag word are read on-GPU, no guest-memory
round-trip in the native path:

| Binding | Role | Guest source |
|---|---|---|
| 0 (RO) | counter words | `C` (words 4/5 read, exactly as `d812`) |
| 1 (RO) | flag words | `*(SRT+4744)+136` |
| 2 | dispatch-lo word 0 | `d812` out1 (SRT s4+32) |
| 3 | dispatch-hi word 0 | `d812` out2 (SRT s4+16), iff `write_hi` (guest: s6≠0) |
| 4 | draw records `uvec4[]` | optional pack (integrator-proven count word + constants) |

Push constants (64 B, 16 words): counter/flag/lo/hi/draw word offsets,
instances, firstVertex, firstInstance, draw-count-word index, enables
(bit0 lo, bit1 hi, bit2 draw, bit3 draw-halving), reserved.

**Verified bounds (Amendment 3)** — `ValidateArgsGenDesc` proves from
integrator-supplied capacities (words from each offset to real buffer end)
that every touched word is in range: counter word 4 iff lo/draw-needs-4,
word 5 iff hi/draw-needs-5, the draw index otherwise; 1 flag word always;
1 word per dispatch output; 4 words at the 16-byte-aligned draw offset.
Misalignment, u32 offset overflow, null enabled buffers, zero enabled
writes, and partial same-buffer overlaps all return false (caller falls
back to guest `d812`). Identical-range aliasing across roles is allowed —
the shader loads all inputs into locals before any store. Counter/flag
*values* are never clamped or rejected: zero counters write 0, odd counts
floor-shift, `0xffffffff` is handled by the shift exactly as in guest code.

Host mirrors `ArgsGenGuestReference` (literal d812 formulation) and
`ArgsGenHostModel` (shader formulation) are exported for differential
testing; `/tmp/opencode/l3argsgen/argsGenHostTest.cpp` compares them on
deterministic edges (all flag bit patterns × counter values
{0,1,2,3,179,180,181,2^31,2^32−2,2^32−1} × all enable combos × draw indices
{0,2,4,5,7}) plus 200,000 randomized cases (capacities 0–16 words):
**PASS=246424 FAIL=0** (82,249 randomized cases correctly refused by both
models for out-of-capacity reads). The one segfault found en route (role
range array sized 5 < 7 pushed ranges) was fixed to 8 and re-verified.

## 4. Integration recommendation (for main)

1. **Hook `d812658aaf373e60` only**, at `RenderExecutor::DispatchDirect`
   (hash + 1×1×1), replacing that dispatch with `RecordArgsGen(write_lo,
   write_hi=<guest s6≠0>)`. Descriptor mapping at the hook: counters =
   guest SRT s4+0 buffer, flag = `*(SRT+4744)+136` buffer, lo = SRT s4+32,
   hi = SRT s4+16 — the integrator derives capacities from the real
   host buffer sizes behind those descriptors. Any validation failure ⇒
   guest dispatch runs (never a clamped native write).
2. **Do not suppress** `dfb6/af6e/27ee/bbaa/1c55/01a4` dispatches: they do
   sampling/image work far beyond args; §1.2–1.6 are the evidence. The
   Class-R wedge fix remains producer-priority scheduling (Amendment 2)
   for those dispatches, which this module does not change.
3. **Draw record at `0x106c007b80`:** enable `write_draw` in the same
   dispatch *only after* a range-watch capture attributes its writer and
   proves `count == C[k]` for a specific k. Until then the CPU/guest
   writer (whoever it is) stays sole writer; the native draw pack exists
   so the switch is a desc flag, not new code.
4. Barrier: `barrier_before` covers SHADER/TRANSFER_WRITE →
   SHADER_READ|SHADER_WRITE on touched buffers (deduplicated for
   aliased roles); the integrator owns the post-barrier to the indirect
   consumers, mirroring the guest dispatch-to-dispatch dependency.

## 5. Evidence pointers

- Probes: `/mnt/hdd/anykyty-test/tools/probe-outputs/argsgen_<hash>.log`
  (dfb6 2.6 MB/6628w, af6e 1.4 MB/4918w exit65, d812 40w, 27ee 1741w exit65,
  bbaa 738w, 1c55 296w, 01a4 44w) + `.spv` where emitted.
- Host test: `/tmp/opencode/l3argsgen/argsGenHostTest.cpp` (+ `.log`),
  g++ -std=c++20 against the repo `argsGen.cpp`.
- Shader: `glslangValidator -V --target-env vulkan1.3 -Os` (host glslang
  11:16.6.0, same family as `prefixScanShaders.h`), 1311 SPIR-V words,
  embedded in `backend/argsGenShaders.h`.
- Prior: ENGINE_FUNCTIONS.md Rank 2; CLASS_R_DEEPDIVE.md E3 (§146–246).
