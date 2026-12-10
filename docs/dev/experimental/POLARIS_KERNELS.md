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

---

## Runtime optimization analysis from existing logs — 2026-12-10 (POLARIS-OPT)

Read-only analysis append. No code was edited, no build, no GPU/game run,
no commit/push for this section. Evidence is limited to pre-existing logs
(`/mnt/hdd/anykyty-test/phase8-20261208/gameplay/input-0x70726f67*/game.log`
and `frame-profile.txt`, plus the adjacent `kernel.txt`/`result.txt`/
`window.txt` in the same run directories, all read-only via grep/python)
and the three source docs named in the tasking (`POLARIS_KERNELS.md`
above, `CLASS_G_LOOKUP.md`, `PM4_COUNTERS.md`). Every number below was
recomputed from those files for this append; hashes quoted are short
prefixes of the game.log/frame-profile values.

### Corpus and exclusions

Runs 6784–6791 were inventoried. **6788 and 6790 are excluded as stale
replays**: their `game.log` is byte-identical to 6787
(SHA-256 prefix `4985971db49c`, 3,341,522 B in all three) and their
`frame-profile.txt`/`bench.log` summaries repeat 6787's numbers verbatim
(3169 frames, max 129870.464 ms). **6789 does not exist** in the
directory. The valid corpus is therefore 6784, 6785, 6786, 6787, 6791.
6785 is retained only as a cold/presentation control (see below); the
four gameplay runs are 6784/6786/6787/6791.

| Run | Presented frames / profiled s | Frame 1 (startup) | Post-startup § | GPU busy median | Blocking compiles | Skipped ops | Outcome |
|---|---|---|---|---|---|---|---|
| 6784 | 2761 / 223.6 s | 85.29 s (38.1%) | p50 33.97, p90 54.37, p99 74.04 ms; 14 f >100 ms (27.23 s), 2 >1 s | 6.29 ms (mean 7.22, max 1060.51) | 350, 20.91 s | 3313 | ring timeout → device-lost |
| 6785 | 410 / 89.8 s | 59.60 s (66.4%) | p50 33.36, p90 33.56, p99 39.22 ms; 3 f >100 ms (0.89 s), 0 >1 s | 0.62 ms (mean 0.64, max 2.58) | 0 | 0 | guest SIGSEGV (tail of game.log) |
| 6786 | 4175 / 360.1 s | 118.67 s (33.0%) | p50 33.86, p90 52.24, p99 82.38 ms; 19 f >100 ms (70.13 s), 4 >1 s | 5.93 ms (mean 6.74, max 1218.63) | 585, 47.31 s | 32291 | ring timeout → device-lost |
| 6787 | 3169 / 294.9 s | 129.87 s (44.0%) | p50 33.56, p90 53.93, p99 67.03 ms; 16 f >100 ms (31.42 s), 3 >1 s | 5.87 ms (mean 6.30, max 984.58) | 345, 18.08 s | 2183 | ring timeout → device-lost |
| 6791 | 4246 / 389.7 s | 116.77 s (30.0%) | p50 35.20, p90 63.42, p99 99.48 ms; 42 f >100 ms (94.37 s), 8 >1 s | 7.14 ms (mean 8.23, max 1072.57) | 687, 65.71 s | 8494 | VM faults + ring timeout → device-lost |

§ Post-startup line is frame-profile's own "after it …" line (excludes
frame 1, includes the terminal flood frames). Two methodological warnings
apply to every table in this section:

1. **Presentation FPS is not gameplay FPS.** `window.txt` shows the
   title-bar counter pinned at 29.97 for most presented frames in every
   run, and wall p50 is 33.4–35.2 ms in all five runs including the
   truncated 6785 — i.e. a ~30 Hz presentation/flip cadence. The
   frame-profile banner itself states for 6784/6786/6787/6791 that
   "FPS does not demonstrate a rendering improvement" because rendering
   failed (skipped ops). Post-startup "fps" (16.02–21.05 in the four
   gameplay runs, 28.91 in 6785) is a wall-clock mean over presented
   frames that includes multi-second flood frames; it must not be quoted
   as gameplay throughput. Steady-state claims below use p50/p90 and
   GPU-busy medians, not fps.
2. **"Costliest shader" ≠ GPU op duration.** Frame-profile's costly/
   worst-frame attributions are CPU-thread stage times (the flipping
   thread waiting in a stage named for a shader); e.g. in 6784 frame 357
   the costliest draw `dd676f6833d36e5b` is charged 513.7 ms while the
   whole frame's GPU busy is 161.0 ms. The only true GPU-timestamp
   evidence in these logs is the `gpu by category`/`gpu top` aggregation
   (over a detailed sample of 91–141 frames per gameplay run, 13 in
   6785) and the single `[kyty-op-ts]` wedge line per run.

### 1. Frame-time breakdown: cold vs warm vs steady vs terminal

- **Cold (frame 1).** First presentation takes 59.6–129.9 s and is
  30.0–66.4% of all profiled frame time. During it GPU busy is
  1.2–2.2 ms of a 5.2–9.3 ms detailed span, the flipping thread is
  ~100% `idle`, and `window.txt` shows "Preparing pipelines" advancing
  to ~5363 pipelines. Startup is CPU/compile-and-wait work, not GPU
  work. Any whole-run mean that includes frame 1 (e.g. overall fps
  4.57–12.35) is dominated by this phase and is meaningless as a
  steady-state metric.
- **Warm/steady (post-startup median frame).** Wall p50 33.6–35.2 ms
  with GPU busy p50 only 5.9–7.1 ms: GPU duty inside the median frame
  span is **17.5–20.3%** (6785: 1.9%, which is why it is not gameplay —
  53 dispatches total vs 25,937–46,957 in the other runs, and it ends
  in a guest SIGSEGV at presented frame ~410). The flipping thread's
  stage totals are inflated by frame 1 and the unpresented terminal
  frame; subtracting frame 1's ~100%-idle span (derived, approximate)
  leaves ~25–30% post-startup wall in `idle`, 12–25% in `compile_wait`,
  8–13% in `wait_copies`, 12–22% in `wait_gpu`, 13–27% in `callback`.
  The guest thread itself spends 120–249 s of wall in `wait_label`
  (149,719–292,806 waits) — the steady frame is **guest/label-paced**,
  presented at the game's ~30 Hz cadence while the GPU is idle ~80%
  of the span. Submit volume is modest steady-state (13.8–14.8 submits
  per presented frame, dominated by `guest_flush`+`eop` ≈ 55–65% of
  submits by reason) and explodes only in flood frames (400–1444
  submits, hundreds of them `readback`).
- **Terminal flood (the tail that kills every gameplay run).** Frames
  >100 ms are 14–42 per run but carry **20.6% (6784), 30.8% (6786),
  20.9% (6787) and 35.6% (6791) of post-startup wall time**; frames >1 s
  are 2–8. They concentrate at the very end: 6791 frames 4241–4246 are
  9.1–20.4 s each (207–246 blocking compiles and 900–3265 skipped ops
  *per frame*), 6786 frames 4187–4189 are 18.4–22.9 s, 6787 frame 3268
  is 21.4 s, 6784 frame 2761 is 20.5 s. Mid-run spikes also exist
  (e.g. 6784 frame 2359, 6786 frame 3497, 6791 frames 3329/4072) and
  are typically `image_heap`/`compile_wait`+`wait_gpu` mixtures with
  GPU busy 0.46–0.57 s. Each gameplay run ends with one unpresented
  frame (8.0–16.0 s in profile) that never presents.

### 2. Per-op GPU durations and wedge candidates

Sampled GPU time by category (detailed frames only; per-op = aggregate
÷ operations in that category):

| Run | Detailed fr | Copy | Draw | Barrier | Dispatch | Top draw ops |
|---|---|---|---|---|---|---|
| 6784 | 91 | 494.38 ms (75.8%), 11.4 µs/op (hash 0) | 86.92 ms (13.3%) | 62.36 ms (9.6%), 1.4 µs/op | 5.56 ms (0.9%) | `1aae1e1b…` 71.6 µs/op; `96103224…` 121.8 µs/op |
| 6786 | 135 | 694.61 ms (75.5%), 15.1 µs/op | 143.52 ms (15.6%) | 67.63 ms (7.4%), 1.4 µs/op | 9.35 ms (1.0%) | `1aae1e1b…` 88.2 µs/op; `96103224…` 121.5 µs/op |
| 6787 | 101 | 480.70 ms (75.1%), 11.7 µs/op | 91.19 ms (14.2%) | 59.43 ms (9.3%), 1.4 µs/op | 5.50 ms (0.9%) | `1aae1e1b…` 72.5 µs/op; `96103224…` 118.6 µs/op |
| 6791 | 141 | 857.80 ms (75.8%), 10.6 µs/op | 144.26 ms (12.8%) | 115.40 ms (10.2%), 1.4 µs/op | 9.09 ms (0.8%) | `1aae1e1b…` 83.4 µs/op; `96103224…` 123.0 µs/op |

(6785's 13-frame sample, total 8.5 ms, is a presentation-only workload
and is excluded from these shares.) Three facts stand out: **copy is
~75–76% of sampled GPU time in every gameplay run** at 10.6–15.1 µs per
op over 40k–80k sampled ops (≈400–570 copy ops per detailed frame);
**dispatch is ≤1.0% of sampled GPU time** (5.5–9.3 ms over ~100 frames);
and the two named top draws recur in all four runs at a stable
72–88 µs/op (`1aae1e1b31660ca6`) and 119–123 µs/op (`9610322441735e79`)
— these are recurring per-op costs, not one-off spikes, but at
~0.5–6 ops per detailed frame their aggregate is second to copy.

The only per-op GPU timestamp lines in the corpus are the wedge
candidates — exactly one per gameplay run, none in 6785:

| Run | `[kyty-op-ts]` wedge candidate | Corroboration |
|---|---|---|
| 6784 | pair 22107, `dispatch-indirect-threads` shader `fb3ca6c727da6121` tick 34674, xyz=0x0, end pending 1605 ms | frame 2762 (unpresented): "open dispatch shader fb3ca6c727da6121 for 725 ms"; ring timeout in kernel.txt; device-lost at game.log tail |
| 6786 | pair 36960, `dispatch` shader `817d9d2f8e73938d` tick 54557, xyz=1x1x1, end pending 1605 ms | frame 4190 (unpresented): "open dispatch shader 0000000000000000 for 10017 ms", execute `wait_gpu` 12.7 s in readback; ring timeout; device-lost |
| 6787 | pair 21131, `dispatch-indirect-threads` shader `fb3ca6c727da6121` tick 40118, xyz=0x0, end pending 1604 ms | frame 3269 (unpresented): "open dispatch shader 43dae8792ebde7af for 8351 ms"; ring timeout; device-lost |
| 6791 | pair 28591, `dispatch-indirect-threads` shader `fb3ca6c727da6121` tick 57131, xyz=0x0, end pending 1604 ms | frame 4247 (unpresented, open dispatch only 4 ms); 21× kernel VM faults at page 0 (`TC4`) then ring timeout; device-lost |

Interpretation, with the caveat stated up front in §5: the pending
durations cluster at 1604–1605 ms in all four runs, which is the
detector's threshold, not a measured kernel runtime — these lines prove
"end timestamp still pending ≥1.6 s after start", nothing more precise.
What is load-bearing is the *identity* pattern: the two hashes named
are exactly the two kernels audited above — fb3c (sentinel-walk,
indirect-threads dispatch, loops A/B are dependent-load pointer chases
with no translation-level parallelism; §Kernel 1) in 3 of 4 runs, and
817d (the serial exclusive prefix-sum, ~1 element per VMEM latency on a
single wave; §Kernel 2, S1) in the fourth. Both runs' other terminal
frames name different still-open dispatches (`43dae879…` in 6787,
hash-0 in 6786), so "the named hash is the wedged kernel" is a
hypothesis corroborated by the audit's structural analysis, not proven
by the timestamp alone. In all four runs the device-lost/ring-timeout
occurs within the final ~60 lines of game.log after the op-ts line, on
the unpresented terminal frame — i.e. the wedge is a **terminal**
event in this corpus, never observed mid-run in steady state. Both
hashes recompile identically in every run (fb3c: 30741 words,
wave_size=64, emit 0–1 ms; 817d: 27292 words, wave_size=64, emit 0 ms),
so the wedge is not a translation-time or wave-size anomaly.

### 3. Compile-stall attribution (lookup segments are absent — say so)

`CLASS_G_LOOKUP.md`'s G7 segment timers (`[kyty-lookup-segments]`) do
**not** appear in any of the five logs (0 lines each; §7 there records
the change as UNBUILT, and §6's validation recipe had not been run).
Likewise `[kyty-pm4-elim]` (`PM4_COUNTERS.md` §2) appears 0 times —
`KYTY_SUBMIT_STATS` was evidently off, so PM4-elimination attribution
cannot be used for these runs; submits-by-reason from frame-profile is
the available substitute. Any claim of the form "lookup time is mostly
queue scans / mutex contention / drains" would be fabrication for this
corpus. What the logs do support:

- **Blocking compiles are the largest single attributed stall class in
  the tail.** Totals: 350 compiles/20.91 s (6784), 585/47.31 s (6786),
  345/18.08 s (6787), 687/65.71 s (6791), 0 (6785); averages 52–96 ms,
  but maxima are 0.57–5.84 s (`[kyty-gpl]` final lines agree:
  6791 stalls 679 total 62.818 s max 5.841 s, 21 stalls ≥0.5 s; 6786
  585/47.311 s max 0.761 s). The single worst compile in the corpus is
  a *graphics* library compile in 6791 frame 4244 (draw `c69ba6eb…`,
  5841 ms, "graphics-cache library-missing:pipeline"); the worst
  compute-side costliest entries are 1.0–2.5 s in single flood frames
  (`709a4595…` in 6784/6786/6787/6791 terminal frames). Recompiler
  SPIR-V emit itself is small (fb3c/817d above; in-game translation
  total 0–8.5 ms in counts) — these stalls are driver (RADV/ACO)
  pipeline creation waits, recorded as `execute.compile_wait … in
  pipeline_lookup`.
- **Two different "lookup" numbers must not be conflated.** The
  flipping-thread stage share named `pipeline_lookup` is small
  (0.48–1.61% of stage wall; 1.07–6.27 s), while `compile_wait` —
  recorded *in* pipeline_lookup on the execute thread — is 18.08–65.71 s
  (12–25% of post-startup wall, §1). The first is the flipping thread's
  own lookup execution; the second is time spent blocked waiting for
  compiles triggered from lookups. G7's segments are precisely what is
  needed to split the wait into queue-scan vs nap vs foreground-compile
  (§5 of CLASS_G_LOOKUP); until a run with
  `KYTY_PROFILE_LOOKUP_SEGMENTS=1` exists, compile-stall *composition*
  is unattributed and only its total is measured.
- **`[kyty-sync-budget]` lines are a symptom counter, not a stall
  total.** Counts are 699 (6784), 932 (6786), 597 (6787), 514 (6791),
  0 (6785), but the summed `waited` field is only 195–551 ms per run
  because most lines report `waited 0 ms … frame budget exhausted`
  (frame_waited 9008–16004 ms against the 8000 ms frame budget): once a
  flood frame has consumed its budget on early compiles, every later
  lookup in that frame logs a line and its draw/dispatch is skipped
  that frame. Line count therefore measures flood-frame lookup volume,
  not seconds lost. The skips it causes are real (§4).

### 4. Skipped operations by category

Frame-profile failure breakdown (authoritative totals; `game.log`
`GPU: skipped …` lines are a logged subset: 487/2909/282/2423 lines in
6784/6786/6787/6791, 0 in 6785):

| Run | Skipped total | dispatch no-pipeline | draw no-pipeline | Other |
|---|---|---|---|---|
| 6784 | 3313 | 2496 (75.3%) | 817 (24.7%) | 1 graphics-compile DEFECT |
| 6786 | 32291 | 28763 (89.1%) | 3528 (10.9%) | — |
| 6787 | 2183 | 1589 (72.8%) | 594 (27.2%) | — |
| 6791 | 8494 | 7166 (84.4%) | 1328 (15.6%) | 2 graphics-compile DEFECTs |

Null images are 0 in all runs. In game.log the dominant skip *reason*
lines are dependency cascades (`dependency-blocked: producer skipped,
stale/unwritten producer data?` — 471 lines in 6784, 2277 in 6786,
266 in 6787, 1470 in 6791, counts derived by reason-string) and
`skipped zero-count indirect command` (613 in 6786, 887 in 6791): most
skipped work is downstream of a no-pipeline producer skip, so the
dispatch/draw totals above are mostly *cascade* volume, not distinct
root causes. `[kyty-skip]` 10 s summaries tell the same story at low
rate in steady periods (e.g. 6791: 24 dispatches/169 frames ≈0.14 per
frame for `ef211317…` no-pipeline) — the large totals arrive in the
terminal flood frames (6786 frame 4187 alone: 21,320 skipped;
6791 frame 4246: 3265). Fallbacks are a separate, stable population:
64–65 in every run except 6786 (280 ≈ 64 divergent-`S_BARRIER` fallbacks
screening the same 8 hashes ×2–11 each, plus 213 +others from the
indirect-dispatch-refused hash `ed687a79…`). None of the fallback
hashes is fb3c or 817d.

### 5. Challenge: GPU-bound, CPU/compile-bound, or sync-bound?

Three hypotheses were tested against the numbers above; none survives
as a sole explanation, and the boundaries between regimes matter more
than a single label.

- **H-GPU ("steady frames are GPU-throughput-bound") — REJECTED for
  steady state, TRUE only of the terminal wedge.** Median-frame GPU
  duty is 17.5–20.3% (§1); sampled GPU time is 75–76% copy, 13–16%
  draw, <1% dispatch (§2). A GPU-bound steady state cannot have the
  GPU idle ~80% of the median span while the guest thread waits on
  labels. GPU execution *is* the binding constraint only in the
  terminal frames, where a single op's end timestamp stays pending
  ≥1.6 s and the ring times out (4/4 gameplay runs).
- **H-CPU/compile ("frames stall on pipeline compilation") — TRUE for
  the tail, FALSE for the median frame.** Blocking-compile waits are
  18–66 s per run and dominate flood frames (60–88% compile_wait in
  the worst frames), and the 15 compile threads accumulate
  205–297 CPU-s per run. But the median post-startup frame (p50
  33.6–35.2 ms) contains no compile stall at all in most frames
  (345–687 blocking compiles spread over 2760–4245 presented frames,
  concentrated in ≤42 flood frames), and `pipeline_lookup`'s own
  execution share is ≤1.6%. Compiles explain the tail and the skips,
  not the steady cadence.
- **H-sync ("frames serialize on copies/labels/submits") — TRUE for
  steady state, and the connective tissue of the tail.** Steady:
  guest `wait_label` 120–249 s of guest-thread wall, flipping-thread
  `wait_copies`+`upload` ≈11–16% of post-startup wall, `record.
  wait_copies` in replay 20.5–35.9 s and `execute.wait_copies` in
  upload 12.0–32.7 s on other threads, and a host-copy volume of
  **8.08M jobs/119.1 GB (6784), 12.78M/179.4 GB (6786), 8.76M/123.1 GB
  (6787), 15.47M/211.0 GB (6791)** — 2765–3644 jobs and 38.8–49.7 MB
  *per presented frame* at an average job size of only ~14 KB.
  `[kyty-write-blocks]` windows corroborate the upload side
  independently (4.19M–8.21M guest write faults and 115–203 GiB of
  buffer uploads summed over windows per run; peak windows of
  832k faults and 16.1 GiB uploads in 11 s ≈1.5 GiB/s, with only
  ~0.05% of faults opening their 64 KiB block in those peak windows). In flood frames the
  same machinery appears as hundreds of `readback` submits.
  Verdict: **steady = sync/copy-paced at a 30 Hz guest cadence with
  an idle GPU; tail = compile-flood-triggered, ending in a GPU wedge
  on a serial guest kernel.** Optimizations must be ranked per regime.

### 6. Ranked Polaris/RADV optimization candidates for the G1 path

Ranking criterion: measured wall-time at stake in this corpus first,
correctness (avoiding the guaranteed terminal device-lost) second.
"Win class" distinguishes frame-time (steady/tail latency) from
correctness (not losing the device / not skipping work).

1. **Cut the host-copy chain (redundant uploads/downloads) — the
   F1-class transfer path.** Evidence: copy = 75–76% of sampled GPU
   time at 10.6–15.1 µs/op (§2); 119–211 GB and 8.1–15.5M host-copy
   jobs per run at ~14 KB/job (§5); `wait_copies`/`upload` on three
   threads; write-block faults dominated by "buffer of the cache" +
   "other" owners with ~0.05% block opens in the peak windows. On Polaris/RADV the cost is
   not raw PCIe bandwidth (avg 43–50 MB/frame presented is well under
   link rate) but *serialization*: ~3.6k small jobs/frame force
   submit+wait chains (`guest_flush`/`eop`/`readback` submits) that
   keep the GPU idle between 6 ms bursts. Candidate work: coalesce/
   batch the ~14 KB uploads, avoid download-then-reupload round-trips
   of the same buffer within a frame, and widen the block-open path
   that currently opens only ~0.05% of faulted blocks in peak windows. **Win class:
   frame-time, steady and flood.** Risk: **medium-high** — mirror
   coherence bugs silently corrupt guest-visible data; must be gated
   per-buffer-lifetime and validated against the write-blocks owner
   accounting already in the logs. No new persistent VRAM should be
   assumed (peaks already 6.3–7.3 GiB of a ~7.7–7.8 GiB budget).

2. **Defuse the busy-compile flood (blocking compiles + budget
   skips).** Evidence: 345–687 blocking compiles, 18–66 s, maxima to
   5.84 s (§3); >100 ms frames carry 21–36% of post-startup wall and
   are 60–88% `compile_wait` (§1); each flood frame skips 900–21,320
   ops via the sync-budget cascade (§§3–4), which is also where the
   run-ending frames live. The flood is a *new-scene* phenomenon
   (hundreds of first-use pipelines in consecutive frames), so the
   Polaris-relevant lever is RADV/ACO compile throughput and timing,
   not kernel code: earlier/background precompilation of the manifest
   set (the runs already build ~5363 pipelines during startup), and
   shaping the 8000/4000 ms budgets so a flood frame degrades by
   deferral rather than by skipping 84–89% dispatch work. **Win
   class: frame-time tail + correctness (skipped ops).** Risk:
   **medium** — moving compiles earlier trades startup/label time
   and RSS/VRAM (already 14.9–16.9 GiB RSS, pipelines to 647) for
   tail latency; it does not reduce total compile work. Prerequisite
   measurement: a G7 segment run (§3) to learn what fraction of
   `compile_wait` is foreground compile vs queue-scan/nap — optimizing
   the queue before that data exists would be guessing.

3. **Bound the sentinel-walk kernel fb3c (`dispatch-indirect-threads`)
   — wedge hardening first, translation second.** Evidence: named in
   the op-ts wedge line in 6784/6787/6791 (§2), each time at the end
   of the run; structurally it is a dependent pointer-chase (loops
   A/B, ~9 compare/min-max ops per step) plus a ticket-atomic
   compaction loop on a single wave (§Kernel 1). The audit's F1
   (native `OpAtomicFMin/Max` for the 24 CAS-emulated DS sites,
   `shaderSharedFloat32Atomics=true` on this RADV) and F2
   (subgroup-reduce tail) remain the right *translation* fixes and are
   low/medium risk, but they do not bound the walk: if the guest chain
   is long or cyclic, no emitter fix prevents a multi-second kernel.
   Candidate work in order: (a) instrument/derive the walk-length
   distribution (the logs contain no counter for it — the same debt
   class as 817d's `count`); (b) a guest-count sanity bound analogous
   to the existing 0x100000 loop-guard mark, with a defined
   skip-and-log behaviour instead of a ring timeout; (c) F1, then F2.
   **Win class: correctness (device-lost avoidance); steady
   frame-time win small** (dispatch is ≤1.0% of sampled GPU time, so
   even eliminating fb3c's sampled cost is <1% steady — its value is
   that it currently ends every run). Risk: **medium** for (b)
   (a bound that fires on legitimate long walks changes output);
   low for F1 behind the feature gate.

4. **Parallelize or bound the serial prefix-scan 817d.** Evidence:
   named in the 6786 wedge (§2); structurally ~1 element per dependent
   VMEM round-trip with 63 of 64 lanes masked (§Kernel 2), i.e. the
   worst GFX8 shape — one wave, no latency hiding. At the audit's
   0x100000-iteration guard cap, a pathological `count` is a
   multi-second kernel by construction. Candidate (audit S1): native
   one-wave scan via 6 subgroup shuffle stages + LDS block carries,
   subgroup-64-gated, no global staging buffer (VRAM constraint,
   §Kernel 1 cross-cutting); plus S2 (hoist `GetBufferResource` out
   of the loop) which helps the fallback path regardless. **Win
   class: correctness at the tail; frame-time win unquantifiable from
   these logs** because no log line records 817d's runtime `count`
   distribution or its per-dispatch GPU time — if typical count ≤8,
   S1 buys nothing (audit §817d verdict). Risk: **medium**
   (aliasing `in[]`/`out[]` must be staged; pattern-match must prove
   the exclusive store-before-add shape). Instrument `count` before
   scheduling S1; do not schedule it ahead of items 1–2 on speculation.

5. **Audit guest-wave32 execution on subgroup-64 hardware — measure,
   do not "fix" by forcing wave32.** Evidence: every run logs
   888 guest-wave_size=32 SPIR-V emits vs ~2155–2160 wave_size=64
   emits (§2 method: regex over game.log), while fb3c/817d themselves
   are wave64 in all runs (30741/27292 words). On GFX8 there is no
   wave32 hardware mode: a guest-wave32 program that is wave32-
   isolated runs half-masked in a 64-wide wave and pays full issue
   cost for half the lanes (audit correction box). The emit counts
   are *translation* counts, not execution counts — these logs carry
   no per-hash dispatch counts, so the executed share of guest-wave32
   work is unknown and this candidate is ranked last deliberately.
   Candidate work: per-hash dispatch/GPU-time accounting for the 888
   wave32 hashes (the detailed-frame sampler already in frame-profile
   is the natural vehicle), and only then consider whether
   lane-local/non-isolated handling applies. **Win class: frame-time,
   size unknown.** Risk: **high if done blind** — forcing wave32 on
   the audited kernels would be a regression (§Kernel 1 F6/S4), and
   changing isolation scope (`SpirvEmitter.cpp:113-138` chain) affects
   correctness of EXEC emulation, not just performance.

Explicitly not ranked: DCC/PRT/SDMA and any image-path work (buffer/
compute-only evidence here; audit cross-cutting exclusion stands);
forcing wave32 for fb3c/817d (regression on GFX8, audit F6/S4);
PM4-elimination tuning (no `[kyty-pm4-elim]` lines exist in this
corpus to rank it by, §3).

### 7. What these logs cannot decide (measurement debts, in order)

1. Lookup-segment composition of `compile_wait` — needs the G7
   validation run (`KYTY_PROFILE_LOOKUP_SEGMENTS=1`, CLASS_G_LOOKUP
   §6) which has not happened for any run here.
2. fb3c walk-length and 817d `count` runtime distributions — gates
   candidates 3–4 above; neither is logged.
3. Per-hash GPU durations beyond the ~3% detailed-frame sample and
   the single op-ts wedge line — gates candidate 5 and any claim
   that fb3c/817d cost anything measurable in steady state.
4. ACO VGPR/occupancy for fb3c/817d (`RADV_DEBUG=shaders`) — still
   open from the audit §Open questions; unchanged by this corpus.
5. Whether the terminal wedge *causes* the ring timeout or merely
   reports a queue already stalled behind the compile flood — the
   op-ts line, the still-open dispatches in the unpresented frames,
   and the device-lost all coincide within the final seconds of every
   gameplay run; separating cause from symptom needs a run that
   reaches the same scene transition without the flood (or with the
   flood but with candidates 1–2 applied) and observes whether the
   op-ts line still fires.
