# POLARIS/RADV kernel audit — fb3ca6c727da6121 & 817d9d2f8e73938d

Analysis only. No renderer code was edited, no GPU run, no build, no ACO
compile was performed for this audit. AnyKu-side code points are identified
for a follow-up implementer; nothing here was changed.

- Workstream: E (POLARIS/RADV KERNEL AUDIT)
- Target: RX 580 2048SP 8GB (POLARIS10/GFX8, 36 CU), Mesa RADV Linux,
  Ryzen 7 5800X, 24GB RAM. GTA VI is the sole compatibility target;
  anything Polaris-specific must be capability-gated.
- Evidence: `/tmp/opencode/fb3c/{fb3c,817d}.probe.log` (guest RDNA2 decode
  + recompiler IR dump), `/tmp/opencode/fb3c/{fb3c,817d}.spv`, disassembled
  for this audit with the system `spirv-dis`
  (`~/.distrobox/opencode-home/arch-work/anykyty/spirv-dis` — no
  `spirv-dis` on PATH) into `*.spvasm` (4553 / 2786 lines).
- VRAM context: phase-8 STATUS.md records a late-scene ring timeout at
  `local 7.35/8.15 GiB` / `7.36/8.23GB` with zero late compiles. Neither
  kernel below allocates memory; the ranked optimizations therefore avoid
  new persistent buffers (LDS in-workgroup scratch only).

## Local platform (measured on this host, 2026-12-10)

| Item | Value | Source |
|---|---|---|
| GPU | AMD Radeon RX 580 Series (RADV POLARIS10), 0x1002:0x67df | `vulkaninfo --summary` |
| Driver | Mesa 26.2.8, Vulkan 1.4.354, RADV (driverVersion 26.2.8) | `vulkaninfo` |
| Kernel/OS | Linux 7.3.8-300.fc45.x86_64 (Fedora 45 userland; `pacman` absent) | `uname -a`, `glxinfo` |
| Subgroup | `subgroupSize = 64`, `minSubgroupSize = maxSubgroupSize = 64`, `subgroupSizeControl = true` | `vulkaninfo` |
| Compute limits | `maxComputeSharedMemorySize = 65536`, `maxComputeWorkGroupInvocations = 1024` | `vulkaninfo` |
| Float atomics | `shaderSharedFloat32Atomics = true`, `shaderBufferFloat32Atomics = true`, `shaderBufferFloat32AtomicAdd = false` | `vulkaninfo` (RADV block) |
| Int64 | `shaderInt64 = true` | `vulkaninfo` |

GFX8 facts that matter here (web citations in §5): Polaris is GCN4;
RADV/ACO supports it natively (`cs_wave_size` is hard-forced to 64 below
GFX10). Each CU: 4×16-lane SIMD units, 64KiB VGPR file per SIMD, 64KiB
LDS, up to 10 wavefronts per SIMD. A wave64 VALU/VMEM instruction issues
as two half-wave issues on the 16-wide SIMD over ~4 cycles — wave64 is
the *only* native mode on GFX8; there is no wave32 hardware mode to
switch to.

## Correction: the "WAVE32 isolation ON" log line does not apply to these kernels

Both probe logs end with:

```
KYTY_WAVE32_STAGE_SCOPE=compute: Wave32 isolation for Compute/Mesh-as-compute only (default)
ShaderRecompiler CS phase end: hash=0xfb3ca6c727da6121 SPIR-V EmitProgram words=20960 wave_size=64 elapsed_ms=16
ShaderRecompiler CS phase end: hash=0x817d9d2f8e73938d SPIR-V EmitProgram words=12171 wave_size=64 elapsed_ms=1
```

The first line is the static announcement of the *policy* in
`core/kyty/graphics/shader/recompiler/backend/spirv/SpirvEmitter.cpp:32-42`
(`Wave32ScopeIsAll()`, env `KYTY_WAVE32_STAGE_SCOPE`, default `compute`).
Whether a given module is actually wave32-isolated is decided at
`SpirvEmitter.cpp:113-117`:

```cpp
const bool wave32_isolated =
    program.wave_size == 32u && host_subgroup_size > 32u && !program.lane_local;
...
effective_profile.guest_wave32  = wave32_isolated && wave32_stage_allowed;
```

Both kernels have guest `wave_size=64` (from the CS registers,
`core/kyty/graphics/shader/shader.cpp:339`
`info.wave_size = regs.cs_regs.wave_size`) and host subgroup 64 on this
RADV device, so `wave32_isolated == false`: **no Wave32 emulation is
occurring in either SPIR-V**. Corroborating evidence:

- `lane_count` stays 1 (`SpirvEmitter.cpp:130-134` only sets 2 when
  guest 64 on host 32); the wave-split path in
  `ShaderRecompiler.cpp:778-807` requires `host_subgroup_size == 32u`
  and is inert on Polaris.
- Ballots are `OpGroupNonUniformBallot %v4uint` (full 64-bit mask pair)
  with scope `%uint_3` (Subgroup) — native wave64 ballots, 30 sites in
  fb3c, 4 in 817d.
- `LocalSize 8 8 1` = 64 invocations = exactly **one wave per workgroup**
  on Polaris for both kernels.

Impact assessment vs. the premise: on Polaris there is no Wave32 to
emulate *into* — GFX8 has no wave32 mode, RADV reports subgroup 64
unconditionally (`minSubgroupSize/maxSubgroupSize = 64`), and ACO's
own wave32 support is a GFX10+ feature that "pretends 32 of 64 lanes
are disabled" on wide subgroups. Forcing guest wave32 here would
half-fill every wave (32 active lanes issued as a 64-wide wave with
the upper EXEC half masked), which on GCN costs the same issue slots
for half the work — strictly worse for these dense kernels. The
existing default (guest 64 → host 64) is already the Polaris-optimal
configuration. §4 lists the exact knobs anyway, as required, with a
"do not use" verdict for these two hashes.

## Kernel 1: fb3ca6c727da6121 (fb3c)

Guest: 364 decoded instructions, max `v21`/`s51` register names
(22 distinct VGPRs, 36 distinct SGPRs), 0× `S_BARRIER`.
SPIR-V: 20960 words / 83840 B, bound 3863, 5 functions, 9 calls,
16× `OpLoopMerge`, 177× `OpBranchConditional`, 463× `OpSelect`,
220× `OpPhi`, 30× `OpGroupNonUniformBallot`, 4× shuffle,
40× atomics (see below), 1× `OpControlBarrier`, 0× `OpMemoryBarrier`.

### What the guest code does

1. **Sentinel/type dispatch (0x00–0x108).** Reads a descriptor word
   (`BUFFER_LOAD_DWORDX4` at 0xb8), extracts a 3-bit type via
   `V_AND_B32 v1, 7, v6` + `V_MOVRELS_B32` (0xd8), rejects type 30/-1
   (`V_CMPX_NE_U32 exec_lo, 30/-1, v6`), branches to the tail at 0x440
   for sentinel rows. Lane selection is done by
   `V_READFIRSTLANE_B32` + `V_CMPX_EQ_U32 exec_lo`.
2. **Loop A — sentinel walk (0x184–0x2dc).** Pointer-chase over a
   `BUFFER_LOAD_DWORDX2` chain (`v21` index++, 0x2c8/0x2d0), each step
   loading 3× `BUFFER_LOAD_DWORDX3` triples and doing 9×
   `V_CMP_EQ_F32` dedup tests + `V_MIN3/MAX3` accumulation into
   `v15/v16/v19` (∞-initialised) and `v4/v5/v6` (−∞). Terminates when
   the loaded type field `!= 7` or the count word `v18 <= 0`.
3. **Loop B — indexed gather (0x2ec–0x390).** `V_READFIRSTLANE` picks
   lane 0's index, rescales by 120, loads row data, `V_CMP_CLASS_F32`
   NaN/Inf screening (6 sites, 0x3a0+), stores a 24-byte AABB record
   (`BUFFER_STORE_DWORDX4/X2` at 0x420/0x428) with clamping (`S_BFM`).
4. **Loop C — ticket + per-lane LDS reduction (0x48c–0x6e8).** A global
   atomic ticket (`BUFFER_ATOMIC_SUB` at 0x4bc, decoded into
   `nibble/count/flag` fields) reserves a slot; then
   `DS_BPERMUTE_B32`×2 (0x4e0/0x4e8) reads per-lane masks; lanes with
   `v17`-derived slot index initialise their own 24-byte LDS slot
   (`DS_WRITE2_B64`+`DS_WRITE_B64` at 0x5c8/0x5d8, stride
   `V_MUL_U32_U24 v14, 24, v<laneidx>`), fold their AABB into it with
   **6× `DS_MIN_F32` + 6× `DS_MAX_F32`** (0x5ec–0x618, offsets 0..20),
   popcount their mask (`V_BCNT_U32_B32`) into a global
   `BUFFER_ATOMIC_OR`, read their slot back and store to the output
   buffer (0x6c8/0x6d4), then loop (0x6d8→0x48c). The popcount/ticket
   structure is exactly a *visibility/compaction* pattern: lanes claim
   output slots and append surviving AABBs.
5. **Tail — final reduction (0x6ec–0x7f8).** Lane(s) with `v15!=0`
   reload the merged AABB from the buffer (`BUFFER_LOAD_DWORDX4/X2` at
   0x764/0x76c), fold into a **second LDS slot at offset 384**
   (6× `DS_MIN_F32`/`DS_MAX_F32`, 0x778–0x7a4, address register zeroed:
   `V_MOV_B32 v6, 0`), and lane 0 (`S_AND_B64 exec_lo, s0, vcc_lo`)
   reads offsets 384..407 back and stores them to buffer offsets
   152/168 (0x7e4/0x7f0).

### SPIR-V translation quality

- **LDS float atomics are CAS-emulated.** The 12 guest `DS_MIN/MAX_F32`
  become 24 IR `SharedAtomicFMin/Max32` sites (two inlined copies),
  which the emitter lowers to **20× `OpAtomicOr` + 12×
  `OpAtomicCompareExchange`** CAS loops (plus 2× `OpAtomicIAdd`,
  1× `OpAtomicISub`, 3× `OpAtomicLoad`, 2× `OpAtomicStore` for the
  global ticket/counter). There is no `OpAtomicFMin/Max` in the
  module at all. On this device `shaderSharedFloat32Atomics = true`,
  so a native lowering exists in the driver; whether ACO folds the
  integer-CAS pattern back into `DS_MIN_F32` is not guaranteed (the
  pattern is a float-bit-exact CAS loop — ACO does recognise some
  NIR atomic-fmin patterns, but the SPIR-V-level CAS loop with
  `OpAtomicOr` pre-loops is a poor starting point). Contention is low
  (per-lane distinct slots at stride 24; only the offset-384 tail slot
  is shared), so this is an instruction-count problem, not a
  livelock risk today — but it is ~2.7× the atomic instruction count
  of the native form in the hottest region.
- **One conditional `OpControlBarrier`** (SPIR-V line 2326, function
  `%245`): guarded by `OpGroupNonUniformBallot`-any-active, immediately
  before the ticket `OpAtomicISub`. It has **no counterpart in the
  guest** (`S_BARRIER` count = 0; IR contains no Barrier op at all —
  `StoreCompletion` at IR block $32 is the likely source). On Polaris
  with 1 wave/workgroup a barrier is nearly free (single wave), so the
  cost is negligible here, but a *divergent* control barrier is
  formally undefined behaviour in Vulkan and should not be relied on
  if the workgroup size ever grows. Flag, don't optimise.
- **Ballot duplication:** 10 IR `Ballot` sites → 30 SPIR-V ballots
  (function inlining ×3). ACO will CSE some; the dead copies still
  cost compile time and register pressure in cold paths.
- **Exec-mask emulation dominates size:** 463 selects / 220 phis /
  187 logical-ands for 364 guest instructions. This is the standard
  cost of translating RDNA EXEC-vectorised control flow (19×
  `S_CBRANCH_EXECZ`) into per-lane SSA. It inflates ACO compile time
  (fb3c is the slow-emit kernel: 16 ms vs 817d's 1 ms) and VGPR
  pressure (see below).

### Barrier verification (DS_MIN/MAX without S_BARRIER)

Guest semantics verified **correct as written; no barrier is intended
or needed at the DS sites**:

1. Phase-1 writes and phase-2 atomic folds target the *same lane's own
   slot* (`addr = 24*laneidx` in both, 0x5c8 and 0x5e4). Same-lane
   program order + atomicity of `DS_MIN/MAX_F32` makes this race-free
   without `S_BARRIER`.
2. The read-back at 0x6ac (`DS_READ2_B64` from slot `24*v19`) is
   guarded by the lane's own mask bits (`v20`/`v9` predicates), i.e. a
   lane reads back the slot it just wrote.
3. The offset-384 tail slot: writers are the lanes passing the
   `v15!=0` + `s0`-mask guard at 0x748; the final read/store at 0x7ac+
   is restricted by `S_AND_B64 exec_lo, s0, vcc_lo` to the same
   distinguished lane. No cross-lane producer→consumer edge passes
   through LDS without either atomicity or single-lane ownership.

Conclusion: the recompiler is faithful (0 barriers in IR, 1 inserted
barrier at the unrelated ticket site). Adding `S_BARRIER` equivalents
at the DS sites would be a pessimisation and, under divergent EXEC,
an actual hazard. The missing-sync risk instead sits in the *global*
ticket (`BUFFER_ATOMIC_SUB`) ordering vs. the loop's next read of the
counter buffer — that is handled by the atomic itself plus
`S_WAITCNT` (31 sites), which the translation preserves.

### Register pressure indicators

No ACO output was produced (no builds/runs per task constraints), so
no post-RA VGPR count can be quoted. Proxies: guest uses ≤22 VGPR
names but the SPIR-V is 41× the guest word count (20960 vs 512 guest
words), with loop-header Phi counts up to 22 (synthetic blocks:
`[0,5,21,8,3,7,0,6,22,9,3,7]`). On GFX8 (256 wave64-VGPR allocation
granularity units per SIMD file of 64KiB; ACO targets occupancy in
units of 8 VGPRs for wave64), even a 2–3× blow-up over guest
allocation would cap occupancy at roughly 4–6 waves/SIMD instead of
10. This must be measured with `RADV_DEBUG=shaders` on a future
approved run before any occupancy claim is made.

## Kernel 2: 817d9d2f8e73938d (817d)

Guest: 140 decoded instructions, max `v29`/`s19` (29 VGPRs).
SPIR-V: 12171 words / 48684 B, 4 functions, 1× `OpLoopMerge`,
144× `OpBranchConditional`, 219 selects, 4 ballots, **0 shared-memory
ops, 0 barriers, 0 shuffles** (`LocalSize 8 8 1` again = 1 wave).

### What the guest code does

1. **Preamble (0x00–0x198).** Validates a header (`S_TRAP` on mismatch
   at 0xa4), then either zeroes 8 output rows with −1/±∞ sentinels
   (13× `BUFFER_STORE_DWORDX4` at 0x128–0x160) or loads 7 rows and
   computes per-row component-wise `V_MIN3/MAX3_F32` AABB merges
   (0x1a4–0x28c). All of this is lane-uniform work executed
   redundantly by every lane of the single wave.
2. **Serial prefix-sum loop (0x294–0x354).** The only loop:
   `count = *(buffer+108)`; `for (i=0, acc=0; i<count; i++) {
   out[i] = acc; acc += in[i]; }` — a classic exclusive scan written
   as a scalar loop (`S_ADD_I32 s0, s0, 1` at 0x330; the running sum
   is a VGPR chain `V_ADD_NC_U32 v1, v3, v1`). In IR: block $12 is
   `LoadBufferU32 → IAdd32 → StoreBufferU32`, predicated on
   `LogicalAnd %13, …` where `%13` is the entry exec/exec-extent
   predicate (36 uses). The loop-guard mark caps it at `0x100000`
   iterations (diagnostic only, from the phase-8 loop-guard work;
   guest bound is the buffer word itself).

So the whole 64-thread workgroup — one wave — executes this loop with
effectively **one active lane**; the other 63 lanes issue masked-off
instructions for the entire dependent load→add→store chain. Latency
per element is a full VMEM round-trip (~hundreds of cycles, nobody
else to hide it with in this wave), i.e. the kernel is latency-bound
at ~1 element per memory latency whenever `count` is large. This is
the worst possible shape for GFX8: a divergent-mask serial loop on a
machine whose only latency hiding is wave occupancy, and this
dispatch provides exactly one wave per CU slot.

Cost note: LDS usage is **zero** — the intermediate `acc` never
touches shared memory; the traffic is a streaming read+write of
`count` dwords through the buffer path, fully serialised.

## Ranked optimizations

Expected effects are order-of-magnitude engineering estimates for
RX 580/GFX8, not measurements (no GPU runs were permitted). "Effect"
quotes the dominant term only.

### fb3c (fb3ca6c727da6121)

| # | Optimization | Expected effect | Risk |
|---|---|---|---|
| F1 | **Native shared float atomics**: emit `OpAtomicFMin/Max` (SPV_EXT_shader_atomic_float_min_max) for the 24 `SharedAtomicFMin/Max32` sites when `shaderSharedFloat32Atomics` is true (it is, on this RADV), instead of the 20×Or+12×CAS loops | −60–80% instructions in the DS regions; removes CAS retry loops; ACO lowers directly to `DS_MIN/MAX_F32` (the exact guest op) | **Low.** Gate on the device feature; float-min/max NaN semantics must match RDNA `DS_MIN_F32` (both quiet-NaN-propagating for the F32 form — verify with the existing `agc_driver_lds_atomics64`-style tests). Contention domains unchanged. |
| F2 | **Subgroup-reduce the offset-384 tail** instead of lane-0 reload+6 DS atomics: `OpGroupNonUniformFMin/FMax` (Reduce) over the lanes passing the 0x748 guard, one ballot + butterfly shuffle (`v_perm`-class on GFX8) | Removes 1 buffer reload (X4+X2) + 6 serial DS atomics from the tail; tail latency ~memory-latency → ~6 shuffle/VALU steps | **Medium.** Must prove the guard at 0x748 admits exactly the lanes whose values the serial form folds (incl. the `s0` distinguished lane); mismatch changes which AABB wins ties. Pattern-match in the recompiler or hash-gated replacement only. |
| F3 | **Provenance-fix the inserted conditional `OpControlBarrier`** (before the ticket atomic): if it derives from `StoreCompletion` lane-pair sync, suppress it when guest wave == host subgroup == 64. Also formally UB-prone under divergence | ~Free on Polaris (1 wave/wg) but removes a latent correctness hazard if dispatch geometry ever changes; tiny per-iteration saving inside loop C | **Low** (suppression is gated on the already-proven 64==64 case). |
| F4 | **Visibility compaction, native replacement** — implement the loop-C semantics directly: ballot bitcount → prefix-sum of live masks → predicated scatter to output slots, replacing ticket-atomic + per-lane readback + loop re-entry | Eliminates the global atomic ticket round-trip per iteration and the redundant per-lane slot readback; work per output drops from O(loop iterations × wave) to O(1) balloted steps | **High.** Loop C is re-entered from the ticket value (0x6d8→0x48c) with state carried in `v13/v5/v2`; a faithful native form needs the loop-B/C dataflow proven equivalent, including the `V_BCNT` popcount side-channel (`BUFFER_ATOMIC_OR` at 0x650) and slot reuse across iterations. This is a rewrite, not a translation tweak. |
| F5 | Sentinel-walk loops (A/B): leave translated. They are dependent-load pointer chases (`BUFFER_LOAD_DWORDX3`×3 per step); no translation-level fix exists without changing semantics (F4 subsumes the only parallelisable part) | — | — |
| F6 | Wave size: **no change** (guest 64 = host 64 already optimal on GFX8; see correction box) | Forcing wave32 would halve effective throughput on this loop-heavy kernel | — |

**Verdict for fb3c:** improving the translation (F1, then F2) beats a
native rewrite. The kernel's cost centres are (a) the CAS-emulated DS
atomics — a pure emitter deficiency with a driver-supported fix — and
(b) latency-bound pointer chasing in loops A/B, which no rewrite can
remove without semantic proof work (F4) disproportionate to its
share. F4 is worth doing only as part of a broader native-backend
visibility pass, not as a fb3c-specific patch.

### 817d (817d9d2f8e73938d)

| # | Optimization | Expected effect | Risk |
|---|---|---|---|
| S1 | **Parallel prefix-sum, native replacement** (one-wave Hillis–Steele/Blelloch scan in LDS): 64 lanes each load one element, `count` split across lanes; intra-wave scan via 6 shuffle stages (`OpGroupNonUniformShuffleXor` ×6, all native wave64 ops on GFX8), block-sum carry via LDS/scalar for `count > 64` | Serial depth O(count × VMEM-latency) → O(count/64 × latency + 6 shuffle steps). At count=1024 that's roughly an order-of-magnitude latency reduction; memory traffic identical (same streaming read/write) | **Medium.** In-place scan requires care: guest reads `in[]` and writes `out[]` (may alias — detect or stage through LDS, 64KiB available, need only `count×4B` capped per block + block sums). Pattern recognition must prove the loop shape (single accumulator, stride-1, exclusive store-before-add) — either an IR pass recognising blocks $11–$12 of this hash, or a hash-gated AnyKu compute replacement. Must be capability-gated: host subgroup 64 + float/int atomics not required. **Unknown: the runtime distribution of `count`** — if count is typically ≤8, S1 buys nothing; instrument before prioritising (counter in the replacement path, no semantic change). |
| S2 | **Hoist `GetBufferResource` out of the loop**: IR rebuilds the same resource twice per iteration (`%229`, `%231` in block $12, 60× `GetBufferResource` in the module) | Removes 2 pseudo-ops/iter; ACO likely CSEs them anyway — small | **Low.** Standard LICM at IR level; verify no aliasing assumption breaks. Do regardless of S1 (helps the fallback path). |
| S3 | Scalarise the preamble's uniform init/merge (26 buffer stores, row loads): these are lane-uniform; ACO's divergence analysis should already SALU-ify most, but the 140-instruction guest preamble expanded to 12171 SPIR-V words suggests limited sharing | Minor instruction-count reduction in a cold path | **Low.** |
| S4 | Wave size: no change (see fb3c F6). The waste in 817d is *serialisation*, not width — 63 masked lanes are a consequence of the loop shape, fixed only by S1 | — | — |

**Verdict for 817d:** the native parallel scan (S1) clearly beats any
translation improvement, because the guest loop is not a translation
problem — it is a serial algorithm inhabiting a 64-wide wave. S2/S3
are worthwhile hygiene but are rounding errors next to S1 *if* count
is large in practice. The single open empirical question is the
count distribution; resolve it before scheduling S1.

### Cross-cutting

- **VRAM:** neither kernel's optimization needs new device allocations
  (S1 uses ≤ a few KiB LDS; F1/F2 use none). Given the 7.36/8.23GB
  pressure point, this is a hard constraint — do not implement S1
  with a global-memory staging buffer.
- **Occupancy measurement debt:** both kernels' ACO VGPR counts are
  unknown (no compile permitted here). fb3c's 41× SPIR-V expansion is
  the largest single unknown; a `RADV_DEBUG=shaders` dump on an
  approved run should precede any occupancy-driven work (e.g.
  `max_workgroup_size` hints). Note GFX8 ACO scheduling heuristics
  were historically tuned *for* Polaris (the 2025 scheduler rework
  explicitly de-tuned them for newer parts), so ACO's register
  allocation targets on this device are occupancy-aware by design.
- **DCC/PRT/SDMA:** not applicable to either kernel (pure compute,
  buffer-only, no images, no host transfers) — checked and excluded,
  not overlooked. The only driver-surface item is F1's float-atomic
  feature gate.

## AnyKu-side code points (identified, NOT edited)

Wave-size selection chain, in data-flow order:

1. `core/kyty/graphics/shader/shader.cpp:339` — CS guest wave size from
   hardware registers: `info.wave_size = regs.cs_regs.wave_size`
   (`ShaderGetStaticInputInfoCS`). **This is where a Polaris-specific
   specialization would have to override** (e.g. force 64) — for these
   two kernels it already yields 64, so no override is needed or
   wanted. (Analogous stage-bit reads: `shader.cpp:525` VS,
   `:533` mesh, `:656/:661` tessellation — same pattern, not relevant
   to compute.)
2. `core/kyty/graphics/host_gpu/renderer/pipeline/pipelineShaderModule.cpp:214`
   and `pipelineCache.cpp:6031,6056,6190` — host subgroup size injected
   via `ComputeHostSubgroupSize()`; on RADV POLARIS10 this resolves to
   64 (matching `vulkaninfo`). A subgroup-size hint would be set here
   if a future kernel needed `VK_KHR_shader_subgroup_extended_types`
   style control — **not needed for fb3c/817d**.
3. `core/kyty/graphics/shader/recompiler/frontend/translate/Translate.cpp:973-975`
   — `lane_local` detection (only when guest 64 on host 32; inert here).
4. `core/kyty/graphics/shader/recompiler/backend/spirv/SpirvEmitter.cpp:32-42`
   — `KYTY_WAVE32_STAGE_SCOPE` env policy + announcement (the log line
   in both probes). `:113-117` the actual `guest_wave32` decision;
   `:130-138` `lane_count` / `lds_last_lane_stores` (the latter could
   matter to fb3c on a wave64 host with LDS — `uses_lds` is true — but
   it only engages when `host_subgroup_size == 64` *and* split hints
   are absent, which is exactly this case; verify it fires for fb3c
   before claiming F1 interacts with it).
5. `core/kyty/graphics/shader/recompiler/ShaderRecompiler.cpp:778-807`
   — wave64→split-across-subgroups path; requires host 32, inert on
   Polaris. `core/kyty/graphics/host_gpu/renderer/waveSplitCheck.cpp:48`
   is its predicate helper.

**Quick-win summary for an implementer (in priority order):**
F1 (native `OpAtomicFMin/Max` emission, gate:
`shaderSharedFloat32Atomics`, emitter site for `SharedAtomicFMin/Max32`
IR ops) → S2 (resource LICM in the scan loop) → F3 (suppress inserted
barrier when guest==host==64) → instrument 817d `count` distribution →
S1 (parallel scan, pattern-matched or hash-gated, subgroup-64 +
LDS-staged, no global scratch) → F2 (subgroup-reduce tail) → F4 (only
within a broader native visibility pass). No wave-size change is
recommended for either kernel on Polaris; forcing wave32 would be a
regression (see correction box).

## RADV/ACO GFX8 specifics (web research)

- RADV hard-codes `cs_wave_size = 64` for all pre-GFX10 parts; wave32
  selection (`RADV_PERFTEST_CS_WAVE_32`) is gated on
  `gfx_level >= GFX10`. GFX8 subgroup properties report
  `minSubgroupSize = maxSubgroupSize = 64`.
  (mesa/mesa `radv_physical_device.c`, via cgit mirror and VirtualBox
  vendored copy in search results.)
- ACO originated on Polaris/GFX8 (XDC 2020 slides: "Started on Polaris
  (GFX8)"); its scheduler heuristics were Polaris-tuned until the
  2025 rework for newer parts (Phoronix, 2025-08-06, citing MR 30720:
  wave_factor/reg_file_multiple/occupancy_factor concepts). Practical
  consequence: ACO VGPR/occupancy decisions on RX 580 are well-trodden,
  but the *SPIR-V we feed it* (CAS loops, 463 selects) is the weak link,
  not the backend.
- GCN4 CU anatomy (AMD whitepapers / GPUOpen occupancy guide):
  4 SIMD units × 64KiB VGPR files, 64KiB LDS/CU, 32 LDS banks with
  hardware conflict resolution, float min/max among the native LDS
  atomic units — i.e. F1 maps to a single-cycle-class hardware op,
  while the current CAS loop does not.
- Wave32-on-wide-subgroup behaviour in the AnyKyty lineage itself:
  upstream issue reports confirm wave32-in-wave64 "holds on RADV"
  (tests pass on RX 580 subgroup 64) — functional, but on GFX8 it pays
  full wave64 issue cost for half-width work; correctness ≠ perf.
- DCC on GFX8: `radv_disable_dcc` exists for GFX8–11.7 color images
  (Mesa 26.2.8 relnotes include GFX8 DCC fixes) — irrelevant to these
  buffer-only kernels; noted only to close the "checked DCC/PRT/SDMA"
  requirement. No PRT surface is touched by either kernel.

## Evidence index

- Guest decode + IR: `/tmp/opencode/fb3c/fb3c.probe.log` (364 guest
  instrs, 102 IR blocks, 384K→151K bytes), `817d.probe.log` (140
  instrs, 30 blocks).
- SPIR-V: `fb3c.spv` 20960 words, `817d.spv` 12171 words; disassembly
  counts quoted above are from `spirv-dis` output generated for this
  audit (`*.spvasm` in the same directory).
- Platform: `vulkaninfo --summary` / full props on this host
  (Mesa 26.2.8, RADV POLARIS10, subgroup 64, shared-float-atomics true).
- VRAM pressure: `/mnt/hdd/anykyty-test/phase8-20261208/STATUS.md`
  (seed-base-9 validation entry: `local 7.36/8.23GB`).
- Code points: `SpirvEmitter.cpp:32-42,113-138`;
  `ShaderRecompiler.cpp:762-807`; `Translate.cpp:973-975,1111-1115`;
  `shader.cpp:339,525,533`; `pipelineShaderModule.cpp:214`;
  `pipelineCache.cpp:6031,6056,6190`; `waveSplitCheck.cpp:48`.

## Open questions (need an approved GPU run; out of scope here)

1. ACO VGPR/occupancy for both modules (`RADV_DEBUG=shaders` dump).
2. Runtime distribution of 817d's `count` word (gates S1 priority).
3. Whether ACO already folds fb3c's CAS loops to `DS_MIN/MAX_F32`
   (disassembly of the compiled binary) — determines F1's true gain.
4. Provenance of the single inserted `OpControlBarrier` in fb3c.
