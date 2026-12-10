# Class R probe — sibling PS loop/validator coverage (2599 / 4c4a / 3506)

**Status:** offline analysis only. No GPU/game run, no full-tree build, nothing committed.
Small host-tool build in `/tmp/opencode` only (see §1). Seed cache read-only.
**Repo/branch:** `/home/reng/arch-work/AnyKyty-Kleiner`, `experimental/engine-native-backend` @ `45b36976c9` (binary reports `45b36976c98f+modified`; the `+modified` is the pre-existing dirty `3rdparty/jxrlib`/`3rdparty/tracy` submodules — this probe edited no repo file except this report).
**Question (§3 of `CLASS_R_DEEPDIVE.md`):** RG residuals **(a1)** — did the count-word validator rewrite a *different* `<=` loop than the one consuming the 3D count image in 2599/4c4a? **(a2)** — is their count loop in a matcher-invisible shape (LT form, phi outside header, bound inside loop, non-U32)?

## Verdict (up front)

| Residual | Verdict | Basis |
|---|---|---|
| (a1) wrong loop validated | **Closed offline — refuted.** In all three PS the validator's single site *is* the count loop: diagnostic `resource=` equals the `si=`/capture slot of the single `Uint/3D` image (26/27/22), `source_pc` is that image's `IMAGE_LOAD` PC, `dimension=4` (Dim3D), `image=1`, `validated=1`; the IR guard is ANDed into that loop's own `ULessThanEqual32` comparison; SPIR-V shows the same single guard pattern. | §3, §4 |
| (a2) count loop in matcher-invisible shape | **Closed offline — refuted.** All three count loops are canonical matcher shape: `ULessThanEqual32`, induction `Phi` in the header block, entry operand from the preheader, bound computed in the preheader (outside the loop), U32, and bound both image-traced *and* a direct `SubgroupUMaxU32` result (both matcher paths hit independently). The LT/`!=` loops are the scalar (≤255) and mask (≤32) loops, not count loops. | §2, §4 |

Consequence: **R2-a in all its forms is excluded as the E1c proximate mechanism** (subject to the specialization caveat in §6, which E1c's own +20-word deltas on both production variants already corroborate). What remains open is exactly DEEPDIVE's E2/E3 question — *which datum was corrupted upstream* (count word vs indirect args) — which no offline probe can answer. See §5.

## 1. Method / provenance

- Guest code extracted from `seed-base-8/PPSA38500_01.002.001.code` (`KTYCODE1`, per `RtProbeCache.cpp`: `u64 hash, u32 words, u32 zstdBytes` records) with a throwaway Python script (`/tmp/opencode/probe/extract_code.py`, `compression.zstd` + the repo's `shader_catalog.py` XXH3 port). All three hashes found among 15,978 records; decompressed length and XXH3-64 == record hash verified for each.
- SPIR-V/IR produced with the existing tool, built from this branch as the sanctioned small host tool: `cmake -S . -B /tmp/opencode/probe-build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON -DANYPS5_KYTY_DLL=OFF -DANYPS5_LTO=OFF -DKYTY_TESTS_IN_PRX=ON -DANYPS5_ENABLE_SPIRV_TOOLS=ON` (g++), then `cmake --build … --target kyty_rt_probe`. One upstream CMake quirk: this branch's `kyty_rt_probe` link line omits SPIRV-Tools (`RtSurvey.cpp` uses it unconditionally; `core/kyty/CMakeLists.txt:344-353` links it PRIVATE into the bundle `kyty_gpu`, which does not propagate here), so the final link was re-run manually with the already-built `libSPIRV-Tools{,-opt}.a` appended. No source edited.
- Per hash (`--user 19 --lds` from the `.kpm` row, wave 32):
  `KYTY_DIAG_COUNT_WORD=1 kyty_rt_probe --cache <seed .code> --hash <h> --wave 32 --stage pixel --user 19 --lds <512|768> --dump --emit --spirv /tmp/opencode/probe/<h>.spv`
  (`RtProbe.cpp:442-449` `--cache/--hash` path; `Probe()` returns 2 for non-BVH shaders — expected, SPIR-V/dump still emitted. `--emit` drives `CompileProgram`, where the validator runs unconditionally for Pixel, `ShaderRecompiler.cpp:682-707`; the post-compile `--dump` section at `:770-773` is therefore *post-validator* IR.)
- Cross-check: the pre-existing Dec-8 binary `/mnt/hdd/anykyty-builds/linux-gcc/tests/kyty_rt_probe` (`fe0dfcc96e1b+modified`, no validator) reproduced identical CFG counts and identical pre-tracking IR inst counts, confirming the structural analysis is vintage-independent; it was not used for validator claims.
- SPIR-V scanned with a throwaway Python parser (opcode walk; `3rdparty/SPIRV-Headers/include/spirv/1.2/spirv.h` numbers). No `spirv-dis` on this host.

## 2. Loop inventory (all three PS, branch probe)

Nesting in all three: **count ⊃ mask ⊃ scalar** (mask header is the count body's successor; scalar header sits inside the mask body). Guest-ISA anchors below are from the probe's decoded dump.

| PS | Loop | ISA header / cond PC | Back-edge latch | IR header → cond block | Comparison (IR) | Induction entry (phi) | Bound source |
|---|---|---|---|---|---|---|---|
| 3506 | count | `0x2094` / `S_CMP_LE_U32 s16,s0 @0x209c` | `0x4324→0x2094` | cfg46/IR$47 → IR$48 | `ULessThanEqual32 %phi,%bound` | `%5245=Phi[%5174,$46],[%5250,$136]` | `SubgroupUMaxU32 %5195` (preheader IR$46), traced to 3D `ImageRead` (IR$45) |
| 3506 | mask | `0x215c` | `0x42fc→0x215c` | cfg49/IR$50 → IR$51 | `INotEqual32 0,%mask` | mask SGPR phi in header | constant 0 test; latch XOR-clears one bit (`FindILsb32` body) |
| 3506 | scalar | `0x2424` | `0x2468→0x2424` | cfg57/IR$58 → IR$59 | `ULessThan32 %phi,%bound` | `%5733=Phi[0,$57],[+1,$60]` | `ShiftRightLogical32 >>24` of const-buffer word (`ReadConstBuffer %5418`) |
| 2599 | count | `0x22ac` / `S_CMP_LE_U32 s1,s0 @0x22b4` | `0x4974→0x22ac` | cfg52/IR$53 → IR$54 | `ULessThanEqual32 %phi,%bound` | `%5752=Phi[%5686,$52],[%5757,$150]` | `SubgroupUMaxU32 %5701` (preheader IR$52), traced to 3D `ImageRead` (IR$51) |
| 2599 | mask | `0x2364` | `0x4964→0x2364` | cfg55/IR$56 → IR$57 | `INotEqual32 0,%mask` | mask phi in header | constant 0 test |
| 2599 | scalar | `0x25f0` | `0x2634→0x25f0` | cfg63/IR$64 → IR$65 | `ULessThan32 %phi,%bound` | `%6211=Phi[0,$63],[+1,$66]` | `>>24` of const-buffer word (`S_LSHR_B32 s45,s39,24 @0x25c8`) |
| 4c4a | count | `0x158c` / `S_CMP_LE_U32 s1,s0 @0x1594` | `0x3c68→0x158c` | cfg38/IR$39 → IR$40 | `ULessThanEqual32 %phi,%bound` | `%3352=Phi[%3286,$38],[%3357,$136]` | `SubgroupUMaxU32 %3301` (preheader IR$38), traced to 3D `ImageRead` (IR$37) |
| 4c4a | mask | `0x1644` | `0x3c58→0x1644` | cfg41/IR$42 → IR$43 | `INotEqual32 0,%mask` | mask phi in header | constant 0 test |
| 4c4a | scalar | `0x18dc` | `0x1920→0x18dc` | cfg49/IR$50 → IR$51 | `ULessThan32 %phi,%bound` | `%3815=Phi[0,$49],[+1,$52]` | `>>24` of const-buffer word (`S_LSHR_B32 s46,s39,24 @0x18b4`) |

Bound origin (ISA, identical shape in all three; PCs shown for 2599, others in §7):

```text
0x1f8c IMAGE_LOAD v8 (3D, z=0 range word)   0x207c V_LSHRREV v37,16,v8   ; high16
0x2090 V_AND v38,0xffff,v8                  ; low16
... READLANE 15/31 → S_MIN_U32 s1           ; start = min(low16)         @0x2270
... DPP V_MAX chain → READLANE 15/31 → S_MAX_U32 s0 ; bound = max(high16) @0x22a0
0x22ac header; S_CMP_LE_U32 s1,s0 @0x22b4
```

(3506: load `0x1e24`, `>>16 @0x1ecc`, min/max @`0x204c/0x2088`, header `0x2094`. 4c4a: load `0x1248`, `&0xffff @0x12ac`, `>>16 @0x12cc`, min/max @`0x1550/0x1580`, header `0x158c`.) A second 3D `IMAGE_LOAD` sits *inside* the count body in each (3506 `0x20ec`, 2599 `0x22fc`, 4c4a `0x15dc`) — per-record data path, not the bound; the bound/start pair is computed once in the preheader, which is exactly where the validator places its checks.

**Executed-bound semantics.**
- *Count:* iterations = `bound−start+1` if `start ≤ bound` else 0 (first `ULE` test). Valid producer word ⇒ both halves ≤11 (`1c55` clamps, `shader-count` §1.2) ⇒ ≤12 iterations. Malformed `0xffff0000` ⇒ start=0, bound=65535 ⇒ 65,536 iterations of a body containing the other two loops.
- *Mask:* `popcount(mask)` iterations, ≤32 by construction (one bit cleared per turn via `FindILsb32`+XOR latch).
- *Scalar:* bound is a byte extraction (`>>24`), ≤255 by construction; `<` form with phi start 0 ⇒ ≤255 iterations.
Only the count loop can reach the 10 s scale per pixel, and only via the 16-bit halves.

## 3. Validator coverage — the single site is the count loop

Branch-probe diagnostic (`KYTY_DIAG_COUNT_WORD=1`, per-site lines from `ShaderRecompiler.cpp:698-705`), verbatim pattern ×3:

| PS | Site line (abridged) |
|---|---|
| 3506 | `requested sites=1 … block=45 comparison_block=47 bound_pc=0x1e3c source_pc=0x1e24 resource=26 dimension=4 format=0 image=1 validated=1` |
| 2599 | `requested sites=1 … block=51 comparison_block=53 bound_pc=0x1fa0 source_pc=0x1f8c resource=27 dimension=4 format=0 image=1 validated=1` |
| 4c4a | `requested sites=1 … block=37 comparison_block=39 bound_pc=0x125c source_pc=0x1248 resource=22 dimension=4 format=0 image=1 validated=1` |

Identity chain, per row: `comparison_block` is the count loop's condition block (CFG 47/53/39 = the blocks at PCs `0x2094/0x22ac/0x158c` above); `source_pc` is the preheader 3D `IMAGE_LOAD` (`0x1e24/0x1f8c/0x1248`); `dimension=4` is `Decoder::ImageDimension::Dim3D` (`ShaderDecoder.h:865-874`); `resource=` (26/27/22) equals both the `.kpm` `si=` index of the sole `n:Uint/d:3D` entry and the capture descriptor index (`m4a/capture-count-image-producer.txt`: 3506 `image[26]`, 2599 line 81 `index=27`, 4c4a line 84 `index=22`, identical descriptor words `fbd7e100,c1400000,…`). Exactly **one** requested site per shader, `validated=1`, and no `count word validator: zero validated sites` warning (the `ShaderRecompiler.cpp:685-693` guard) in any log.

Caveat on the diagnostic format: `descriptor=4294967295` in every row. `CountWordDiagnostic.cpp:160-162` reads `image.descriptor_index`, which no IR pass sets before SPIR-V emit (only `spirvEmitterModule.cpp:430` assigns it, on the emitter's copy; `ResourceTracking.cpp:5660-5673` never initializes it). This is a diagnostic-display quirk only — matching (`:170-176`) uses `traced_image`/`max_like`, and identity here rests on `resource`+`source_pc`+`dimension`, all of which agree with the manifest/capture slots.

Post-validator IR (branch logs, `post-compile IR` section) shows the rewrite in the count loop's own blocks, e.g. 2599: preheader IR$52 `%5383=ULessThanEqual32 %5382,0xb`, `%5384=ULessThanEqual32 %5367,0xb`, `%5385=LogicalAnd`; cond IR$54 `%5438=ULessThanEqual32 %5437,%5382`, `%5439=LogicalAnd %5438,%5385`. (3506: `%4891/%4892/%4893`, `%4945/%4946`; 4c4a: `%3020/%3021/%3022`, `%3075/%3076`.) Four inserted IR instructions per shader — the `CountWordDiagnostic.cpp:189-214` pattern, placed in the phi-entry block with the guarded comparison rewired in place.

SPIR-V (probe emits) corroborates structurally, exactly once per shader: one `OpConstant 11`; two `OpULessThanEqual(x,11)` feeding one `OpLogicalAnd` (the `valid` term) in the preheader; one further `OpLogicalAnd(cmp,valid)` in the header immediately before the first `OpLoopMerge`. Word offsets: 3506 checks @50196, guarded AND @50688, first LoopMerge @50675 (112,243 words total); 2599 @54089/@54588/@54575 (124,000); 4c4a @36030/@36529/@36516 (106,085). (`OpLoopMerge` count is 4 per shader — the emitter's layout of the 3 guest loops; the guard pattern's position before the first header is the count loop's, per block order. Probe SPIR-V word counts are probe-specialization-specific, §6, and are not compared to production counts here.)

Matcher-rule audit (`CountWordDiagnostic.cpp`, count loop in each PS):

| Rule | 3506 | 2599 | 4c4a |
|---|---|---|---|
| `loop_header` + continue + merge (`:97`) | ✓ cfg46 | ✓ cfg52 | ✓ cfg38 |
| `ULessThanEqual32` family (`:108-117`) | ✓ | ✓ | ✓ |
| induction is `Phi` in header (`:120-122`) | ✓ IR$47 | ✓ IR$53 | ✓ IR$39 |
| entry operand from block before header (`:126-137`) | ✓ pred $46 | ✓ pred $52 | ✓ pred $38 |
| bound not computed inside loop (`:139-140`) | ✓ bound in $46 | ✓ bound in $52 | ✓ bound in $38 |
| traced to `ImageRead` via transparent ops (`:152-176`, `FindImageReadSource`) | ✓ `image=1` | ✓ `image=1` | ✓ `image=1` |
| `max_like` (bound is `SubgroupUMaxU32`/`UMax32`, `:173-175`) | ✓ direct | ✓ direct | ✓ direct |
| bound/start U32 (`:189`) | ✓ | ✓ | ✓ |

The other two loops fail the matcher for principled reasons (mask: `INotEqual32`, not in the `<=`/`>=` family; scalar: strict `ULessThan32`), and both are intrinsically bounded (§2), so there is no second candidate site: with exactly one `validated=1` site and exactly one matcher-shaped loop per body, (a1)'s "different loop" does not exist in these bodies, and (a2)'s shape variants are absent. This also explains E1c precisely: +20 SPIR-V words on *both* production variants of 2599 and 4c4a (verified here against r5 pre-validation counts 141579/127417 and 115207/109632 → E1c 141599/127437 and 115227/109652) is one validated site — necessarily this one.

## 4. 2599 outlier vs 4c4a/3506

| Metric | 3506 | 2599 | 4c4a |
|---|---|---|---|
| Guest words (extracted, XXH3-verified) | 4,780 | 5,236 | 4,392 |
| `.kpm` `lds=` / `si=` entries | 512 / 39 | 768 / 40 | 768 / 36 |
| BuildGraph blocks / loops | 128 / 3 | **143 / 3** | 129 / 3 |
| Structurize blocks | 150 | **164** | 150 |
| Pre-tracking IR insts | 13,000 | 14,628 | 12,246 |
| Count-header phis | 50 | 51 | 51 |
| Comparisons (IR, pre-tracking) | 22 | 22 | 20 |
| Probe SPIR-V words (branch build) | 112,243 | 124,000 | 106,085 |

The extra ~14 CFG blocks in 2599 are straight-line body code (its count header sits at cfg52 vs cfg46/cfg38, i.e. more pre-loop blocks; +~1,600 IR insts of shading math), not loop structure: same 3 loops, same nesting, same cond forms, same bound-origin idiom (DPP-max + readlane 15/31 + `S_MAX`), same phi counts in headers (51 vs 50/51), same single validated site. Nothing about the outlier touches matcher inputs — which is why 2599 validates identically despite being the largest body. 4c4a is the mirror case: smallest guest code, loops packed earliest (count header PC `0x158c`), identical semantics.

## 5. What this closes, what it does not

- **(a1)/(a2): closed offline.** No E3 trace is needed for loop coverage; the DEEPDIVE §3 probe recommendation is executed above with a definitive answer for all three hashes.
- **R2-a as E1c mechanism: excluded** (modulo §6). An invalid word reaching the bound now exits the count loop on its first test in 2599 and 4c4a exactly as in 3506. Per DEEPDIVE §0 ranking, this leaves **R2-b (indirect args huge)** as prime and **R2-d (lifetime corruption)** as its possible upstream cause.
- **Not decidable offline:** whether the corrupted datum at tick 31748 was the count word or the args record, and which lifetime defect (recycle vs CPU re-upload) produced it. That is DEEPDIVE §6 E2 (`KYTY_DIAG_COUNT_WORD=1` runtime lines + raw args logging + hang snapshot) and, if needed, E3 `KYTY_IMAGE_TRACE`. Note E2's count-word runtime observation is still runtime-only by nature (`CountWordMark`/`faultManager` path) — this probe proves the *static* coverage, not the *dynamic* word value at the freeze.
- **Zero-site observability** (DEEPDIVE §5.2, already in tree at `ShaderRecompiler.cpp:685-693`): none of the three triggers it here; with (a1)/(a2) closed it remains a tripwire for future bodies, not a live gap for this family.

## 6. Caveats

- Probe specialization: `RtProbe.cpp:224-231` emits with every image `numeric_class=Float`, whereas production `si=` marks the count image `Uint/3D` (and most others `Float`). Validator matching does not consume `numeric_class` (tracing uses `memory_info` kind/resource from `TrackResources`, `CountWordDiagnostic.cpp:154-166`), and the probe still traces `image=1` — but the strict production-specialization proof is E1c's +20 on both variants (§3), with this probe supplying the site identity. Probe SPIR-V word counts (112,243 / 124,000 / 106,085) are therefore not production counts.
- Probe parameters `--user 19 --lds 512/768` follow the `.kpm` rows (`ud=6 cur=19`); pixel `input_num=8` is the probe default (as in the m4a 3506 dump, which reproduced E1c CFG counts exactly). Loop structure is insensitive to these; absolute SPIR-V sizes are not claimed comparable.
- The branch binary required a manual relink (§1) and reports `+modified` from pre-existing submodule dirt. CFG/IR counts agree bit-for-bit with the Dec-8 cross-check binary and with E1c production logs, so the manual link did not alter translation semantics.
- Descriptor identity relies on `resource=` (IR image index) equalling the guest slot; verified three-way (manifest `si=` index = capture `index=` = probe `resource=`) for all three hashes.

## 7. Evidence pointers

- Probe outputs (throwaway, `/tmp/opencode/probe/`): `<hash>.probe.log` (decoded ISA + pre/post IR dumps + diagnostic lines), `<hash>.spv`, `<hash>.old.log/.spv` (Dec-8 cross-check), `extract.json`, `run_probe.sh`, `analyze_dump2.py`, `analyze_spv.py`, `isa_slice.py`. Branch build: `/tmp/opencode/probe-build/tests/kyty_rt_probe` (version `45b36976c98f+modified`).
- Diagnostic lines: `35062359573ec117.probe.log` (`block=45 comparison_block=47 bound_pc=0x1e3c source_pc=0x1e24 resource=26 … validated=1`), `2599…` (`block=51 comparison_block=53 bound_pc=0x1fa0 source_pc=0x1f8c resource=27`, log line 19461), `4c4a…` (`block=37 comparison_block=39 bound_pc=0x125c source_pc=0x1248 resource=22`).
- Guest code: words 4780/5236/4392, sha256[:16] `4ea95979fa75c928`/`1699ebdad8594bf6`/`abeb8942a5af6b8a` (XXH3 == hash, verified).
- Manifest: `seed-base-8/PPSA38500_01.002.001.kpm` lines 472-473 (2599, `si[27]=n:Uint/d:3D`, 40 entries), 674-675 (3506, `si[26]`, 39), 911-912 (4c4a, `si[22]`, 36); `.use` 678-679/703-704.
- Capture slots: `m4a/capture-count-image-producer.txt` lines 80-84 (2599 `index=27` line 81; 4c4a `index=22` line 84); 3506 `image[26]` in `m4a/capture-probe-out.txt`.
- Production word counts: E1c `gameplay/input-0x65316334/game.log` (3506: 130391/116495 @7945/28988; 2599: 141599/127437 @8246/29282; 4c4a: 115227/109652 @8263/29279) vs r5 `ring-timeout/runs/r5-bcsamples/game.log` (130371/116475, 141579/127417, 115207/109632) — +20 each, both variants.
- Code: validator `CountWordDiagnostic.cpp:81-226` (matcher `:97-176`, rewrite `:189-214`, `CountWordMaxPlane=11` in `.h:59`); call site + zero-site warning + diagnostic logging `ShaderRecompiler.cpp:682-707`; IR dumps `:402-405,:489-493,:770-773`; `descriptor_index` never set pre-emit (`ResourceTracking.cpp:5660-5673` vs `spirvEmitterModule.cpp:430`); probe `RtProbe.cpp:142-238,433-450`.
- Prior synthesis: `CLASS_R_DEEPDIVE.md` §1-3, §6; `m4a/isa-35062359573ec117-loops.txt`, `m4a/REPORT.md` §7; `shader-count/REPORT.md` §1.2-1.3.
