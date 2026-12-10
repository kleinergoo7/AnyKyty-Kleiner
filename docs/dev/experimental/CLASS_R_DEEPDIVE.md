# Class R deep dive — E1c indirect-draw ring (PS 2599a252… / 4c4a4fe9…)

**Status:** offline analysis only. No code changed, no GPU/game run by this stream, nothing committed.
**Repo/branch:** `/home/reng/arch-work/AnyKyty-Kleiner`, `experimental/engine-native-backend` (line refs to this tree; `renderDraw.cpp` interim clamp is an uncommitted dirty-tree change, see §5).
**Evidence:** `gameplay/input-0x65316334/` (E1c: `game.log`, `bc-*.txt`, `kernel.txt`, `frame-profile.txt`, `result.txt`); `ring-timeout/REPORT.md` + `ring-timeout/runs/r5-bcsamples/` (r5, pre-validation); `m4a/` (count-image bindings/producer captures, ISA loop dumps, REPORT); `shader-count/REPORT.md`; `count-source/REPORT.md`; seed cache `pipeline-reliability/seed-base-8/` (read-only; `.kpm` is text # lines, parsed directly).

## 0. Ranked hypotheses

| # | Mechanism | Verdict |
|---|---|---|
| **R2-b** | **Indirect-draw vertex/instance count huge** (GPU-written args stale/garbage at that one instance; vertex-fetch OOB → TC3 VM fault, then 10 s lockup) | **Prime.** Only mechanism consistent with all three facts: validated PS (below), hang on a validated build, and the same shader pair succeeding ~11 s earlier and repeatedly after recovery. No direct args readback exists in E1c — that is exactly what E2 (§6) adds. |
| **R2-a** | PS count-loop with invalid bound, sibling loop **not** rewritten by the validator | Demoted, not excluded. The outer `<=` loop *was* rewritten in both PS (+20 SPIR-V words, §3). Residual forms: **(a1)** validator matched a *different* `<=` loop in these bodies (143/129 blocks vs 3506's 128); **(a2)** their count loop differs in shape (LT form, phi not in header, bound inside loop, non-U32) and was skipped by the matcher. No ISA dump for 2599/4c4a exists in evidence to exclude these offline. |
| **R2-d** | Residency/sync: count/args image read before producer completed, recycled, or CPU-re-uploaded over GPU bytes | Plausible as the **upstream data defect** feeding R2-b (and the r5 invalid word), weak as a proximate mechanism: producer `1c55` *did* run ~0.73 s / 129 submissions before the freeze (§2). The `count-source` recycled-image / CPU-invalidation candidates remain open and are on the E3 path, not E2. |
| **R2-c** | Args layout/stride mismatch | Unlikely. Same draws succeed before/after; stride is a per-packet guest constant, a systematic mismatch would fail every instance, not one in seven groups. No stride values were logged in E1c, so this is ranked on the success pattern, not on a measurement. |

R5's proven mechanism (invalid 16-bit count word `0xffff0000` in PS 3506's outer loop, pre-validation build) is **not** sufficient to explain E1c as-is: E1c ran the validated build, 3506 itself completed at tick 31745 in the same group sequence, and both hung PS variants carry the validation instructions (§3).

## 1. Identity: 2599/4c4a vs r5's 3506 — same family, distinct guest shaders

All three are **pixel shaders paired with the same VS `0x6f9e978243267b71`** (VS: 4 blocks, 0 loops). Evidence:

- **Seed manifest** (`seed-base-8/PPSA38500_01.002.001.kpm`, text): each PS appears in two module rows (plain `gg` and specialized `si=`):
  - `35062359573ec117`: lines 674–675 (`ld`s=512, `si=` 39 entries, single `n:Uint/d:3D` at index **26**)
  - `2599a25246cb7357`: lines 472–473 (`lds=768`, `si=` 40 entries, single `n:Uint/d:3D` at index **27**)
  - `4c4a4fe9ced97a17`: lines 911–912 (`lds=768`, `si=` 36 entries, single `n:Uint/d:3D` at index **22**)
  - `6f9e978243267b71`: lines 1285–1286 (VS).
  The `si=` 3D slot index in each row equals the descriptor index in the capture bindings below — the slot-number difference (26 vs 27 vs 22) is the *only* count-image difference.
- **Descriptor bindings** (`m4a/capture-count-image-producer.txt`, 400 s capture): each PS binds the **identical three images with identical descriptor words** — count image `0xfbd7e10000+0xb6d00` (`fbd7e100,c1400000,00164027,a0500204,0000000c,…`, R32_UINT 160×90×13 3D per `shader-count/REPORT.md` §1.1), plus `0xfbd7d10000+0x384000` and `0xfbd7280000+0xe40000`. Ordinals are 5 apart within the group (`…146178` 2599, `…146183` 4c4a; 3506 at `…146058`, first in the group), repeated identically every group. `capture-count-image-bindings.txt:195,219,220` counts 189 bindings each.
- **`.use` order** (`seed-base-8/*.use`): VS at line 678, 3506 at 679 (adjacent), 2599 at 703, 4c4a at 704 (adjacent), repeating in blocks — two subgroups of one draw sequence.
- **Recompiler structure** (E1c `game.log`): all three PS are **3 loops / 3 back-edges** (`CFG BuildGraph … loops=3`), Structurize 150/164/150 blocks → IR 151/165/151 blocks. 3506 and 4c4a have near-identical CFG sizes (128/129); **2599 is larger (143 blocks)** — the one structural outlier, relevant to R2-a1/a2.
- They are **distinct guest code** (the hash *is* the code hash; these are not three specializations of one body), but the same template family: same VS pairing, same three images, same 3-loop shape, issued as consecutive draws in one sequence with the same VS and `flags=0x442` (Indirect|PixelShader|ImageHeap, non-indexed indirect, `dim=0x0x1 inst=0` = CPU-unknown GPU-written vertex count).

## 2. E1c timeline (what actually froze)

- Start `00:45:32`, end `00:51:54`, `rc=0` (`result.txt`); 2559 frames presented, run **continued after the ring** (soft reset, `device wedged, but no recovery needed`).
- Kernel (`kernel.txt`): **VM fault at 00:48:14** (+162 s) — `VM_CONTEXT1_PROTECTION_FAULT_ADDR 0x0433B06B`, status `0x0E0C4001`, **read from 'TC3'**, page 70496363 (= `0x433B06B`); **ring gfx timeout at 00:48:16** (+164 s), `signaled seq=841243, emitted seq=841245`, then successful soft reset. The 2 s fault→ring gap is new vs r5 (r5 had no VM fault): the faulting access is part of the hang, not incidental (§4).
- Breadcrumbs: snapshots `bc-1796860100/0101/0102.txt` are **byte-identical** (sha256[:12] `076034acdfc9`, 512 entries, last `tick=31748 sub=34650`) — a ≥2 s freeze straddling the ring; `bc-…0103` resumes at tick 32784. Last ops (entries 510–511): `DRAW flags=0x442 dim=0x0x1 inst=0 sh=6f9e978243267b71/2599a25246cb7357` then `…/4c4a4fe9ced97a17`, preceded by `SUBMIT sub=34650` (entry 509). There is **no device-loss report file in this evidence dir** (no `hang/`), so unlike r5 the hung op is *bounded* to the last submitted batch, not named by a GPU marker. In r5's snapshot, CPU recording continued ~200 ms of draws *after* the hung op was submitted; here recording stops immediately after the pair, consistent with the execute thread blocking on submit/wait with 2599 first in the uncompleted batch — but a preceding draw in sub=34650 (e.g. `7b7fa0c9…` at tick 31747) cannot be excluded from CPU breadcrumbs alone.
- Immediately before: tick 31745 `3506` draw (entry 483) and ticks 31746–31747 (~24 same-VS draws, ~1–2 ms record each) all recorded normally — on the **validated** build. The same 2599/4c4a pair had already succeeded at **tick 31305, sub=34206** (~11.4 s earlier, steady-ms 2834082 → 2845489) and again after recovery (ticks 34364, 45651, 54334, 55269; merged unique breadcrumb lines across all snapshots: 7 instances each of 2599/4c4a/3506). **The hang is instance-data-dependent, not shader-intrinsic.**
- Producer proximity: count-image producer `1c55d7dcf0bd821d` ran at **tick 31619, sub=34521** (`DISPATCH Compute dim=20x12x1`, steady 2844734 ms) — ~0.73 s and 129 submissions before the freeze. Plane-walk `01a41c887b7d7b42` does not appear in the window (it only rewrites mask planes z=1..high, never z=0, per `shader-count/REPORT.md` §1.2). So "producer never ran" is refuted for the count image; "producer ran, then image was recycled/re-uploaded/overwritten before tick 31748" is not (R2-d, E3).
- Memory at freeze: `[kyty-mem]` seconds=146 board 6.68 GiB (line 32740), seconds=174 board 7.69 GiB, `heap_texture` system-tier 1.58 GiB/15657 entries (line 33012) — amplifier only, per CLASS_RG R4.

## 3. Validator coverage: both PS variants *were* rewritten (+20 words)

`CountWordDiagnostic.cpp` (this tree) unconditionally validates count-shaped loops (`:83–84`): for each `loop_header` block (`:97`) it finds `ULessThanEqual32`-family comparisons (`:108–117`) whose induction is a **phi in the header** (`:120–122`), with an entry operand from before the header (`:126–137`), bound **not** computed inside the loop (`:139–140`), and bound/start tracing to an image read via transparent ops or a `UMax`/`SubgroupUMax` (§ `:152–176`); it then ANDs the comparison with `bound<=11 && start<=11` in the preheader (`:189–214`, `site.validated=true`). Compile-time logging of exactly this (`validated=%d` per site) exists at `ShaderRecompiler.cpp:682–695` but only under `KYTY_DIAG_COUNT_WORD=1` — **not set in E1c** (no `count word diagnostic` lines in `game.log`), so coverage must be inferred from word counts. The inference is strong:

| PS | Pre-validation (r5 `game.log`:7853,8157,8166 / 28942,29218,29220) | Validated (E1c `game.log`:7945,8246,8263 / 28988,29279,29282) | Δ |
|---|---|---|---|
| 3506…c117 | 130371 / 116475 | 130391 / 116495 | **+20 / +20** |
| 2599…7357 | 141579 / 127417 | 141599 / 127437 | **+20 / +20** |
| 4c4a…7a17 | 115207 / 109632 | 115227 / 109652 | **+20 / +20** |

Both variants (generic ~130–141k and ~110–127k branches) of all three hashes grew by **exactly the same +20 words** (4 inserted instructions ≈ 20 SPIR-V words) that CLASS_RG already established for 3506. A guarded build instead adds ~+479 (r6-guard16384 logs), so +20 is the validator's signature, not the loop guard's. E1c compiles also show **no PS loop-guard lines** for these hashes (only CS guards exist in the log), i.e. no guard mark fired.

A tree-wide search of all phase-8 evidence found **no** `count word diagnostic` / `KYTY_DIAG_COUNT_WORD` lines for 2599 or 4c4a in any log; the only runtime INVALID observations in evidence are for 3506 and 02de (`word=0xffff0000 … bound=65535 … INVALID`, live run 124220 — `shader-capture/REPORT.md` §2.2, including 02de flipping `0 → 0xffff0000 → 0` between draws). Family-level support for the invalid-word datum, but nothing sibling-specific — another reason E2 must produce the first 2599/4c4a-runtime words.

Consequences:

- **R2-a in its simple form ("sibling not covered by the matcher") is refuted for the outer count loop**: if an invalid word (`high16=0xffff`) reached the bound, `bound_ok` is false and the loop exits on its first test. 3506 completing at tick 31745 on this build is the same statement empirically.
- What +20 does **not** prove: *which* `<=` loop received the rewrite. Each body has 3 loops; the other two are structurally bounded regardless — scalar `s45 < (s39>>24)` (≤255 by construction; `LT` form, invisible to the `<=`-only matcher at `:108–117`) and the 32-bit mask waterfall (≤32, `S_CMP_LG`). Neither can reach 10 s per pixel unless the outer loop or the pixel count explodes. **R2-a1** (wrong loop matched in the 143-block 2599 body) and **R2-a2** (count loop in LT/phi-outside-header/non-U32 form, skipped at `:97,108–122,140,189`) remain formally open because **no ISA/IR dump for 2599 or 4c4a exists in evidence** (only `isa-{3506,02de,0d33,4b11}-loops.txt`). Closing this offline is cheap and GPU-free: `kyty_rt_probe --cache <seed .code> --hash 2599a25246cb7357/4c4a4fe9ced97a17 --wave 32 --stage pixel --dump` (the same probe already used for 3506 in m4a/shader-count), then grep the dump for the `S_CMP_LE_U32 start,bound` site and check its phi/bound provenance against the matcher rules above. Recommended to main agent *before* E2.
- Even under R2-a1/a2, an invalid bound reaching ~0xffff makes the record-buffer byte index `(s44<<9)+(s45<<5)+160` with `s44≈(0xffff<<5)+31` ≈ **1.07 GB past the record buffer** (`0x106c180000+0x30000`, `shader-count` §1.3) — an unmapped-page read fully consistent with the TC3 VM fault. Under R2-b, a huge `vertexCount`/`firstVertex` likewise walks vertex fetch off the end of its buffer. The fault therefore **supports "an OOB data-driven read" but does not by itself discriminate (a) from (b)** — E2 must log both quantities in the same run (§6).

## 4. Mechanism-by-mechanism against the E1c artifacts

**(a) PS count-loop, invalid bound (sibling of 3506).**
For: same count image, same VS, proven r5 mechanism in this exact family; upstream invalid word (`0xffff0000`) independently observed in sibling diagnostics (`count-source/REPORT.md` §0), and a correct producer can never emit `high16>11` (clamped to ≤11 in `1c55` at `0x0144/0x0148`, `shader-count` §1.2) — so *some* lifetime defect puts garbage in z=0 at least transiently. Against: +20-word rewrite in both variants (§3); 3506 succeeded 3 ticks earlier on the same validated build with the same image; the pair succeeded at tick 31305. Residual: R2-a1/a2 above.

**(b) Indirect vertex/instance count huge.**
For: the draws are GPU-indirect (`dim=0x0x1 inst=0` — count exists only in the args buffer; guest path `graphicsRun.cpp:3177–3241` emits one `DrawAuto` with `{args_addr, max_count, stride}` and, when a count buffer is present, `drawIndirectCount` at `renderDraw.cpp:2653`, which clamps the *command* count but never the per-command `vertexCount`). A validated PS loop does not bound total work if `vertexCount` is garbage: work scales with generated vertices × per-pixel cost. The TC3 fault fits vertex-fetch walking OOB. The one-instance-in-seven pattern fits a stale args record (args ring at fixed base with advancing `data_offset`, cf. r5 REPORT §5) read before its producer dispatch completed or after recycling. Input38 (same validated era) already proved implausible guest indirect data exists in this window (`renderCompute.cpp:1182,1481` refusal path; CLASS_RG R2). Against: **no args values were logged anywhere in E1c** — `vertexCount` for tick 31748 is unmeasured, and a huge vertex count with mostly-clipped triangles could in principle fault fast rather than grind 10 s (the 2 s fault→ring gap and soft recovery fit either).

**(c) Args layout/stride mismatch.**
Against (above). Also: `args_buffer` is obtained with size `(count-1)*stride + sizeof(command)` (`renderDraw.cpp:3256–3260`; thin twin `renderThin.cpp:1381–1395`), and a stride error would corrupt *every* record read at that stride, including the six successful groups. No positive evidence; keep only as a logging field in E2 (log `stride` + address per draw).

**(d) Residency/sync.**
As upstream cause: count-source §1.5/§0 leaves two live defects — recycled `VkImage` read before initialization (`CreateImage` pool reuse without clear) and CPU invalidation re-uploading stale guest bytes over GPU-written image (`TextureCache::InvalidateLocked` partial path disabled while `IsGpuModified`). Either could corrupt z=0 (→R2-a) or an args record (→R2-b) at one instance. As proximate mechanism it is weakened by: producer ran 0.73 s prior in-order; storage→sampled barrier is emitted on this path (`count-source` §1.3); board pressure is an amplifier (rings at 2.97–7.99 GiB across runs). The `imageTrace` instrumentation in `count-source` §2 (env-gated, records serial/recycled/barrier/readback per bind) is the E3 discriminator for *which* lifetime defect — deliberately excluded from E2 to avoid timing perturbation (CLASS_RG §3.1 principle).

## 5. Exact fix (beyond the interim host-side clamp now in tree)

The dirty-tree interim clamp (`renderDraw.cpp:3844–3924`, mirroring the tessellation pattern at `:3766–3842`) is a useful stopgap but has four specified gaps; the durable fix is:

1. **Move validation into the shared emit point and bound by real geometry, not sanity constants.**
   - Coverage gap: the clamp lives only in `ExecutePreparedDraw`; the thin path calls `EmitIndirectDrawPrimitives` directly (`renderThin.cpp:1494`) with **no validation at all**. E1c's own thin summary shows indirect draws 0% thin, so this is not the E1c mechanism — but any fix placed only in the full path will be bypassed. Put a single `ValidateIndirectCommands(...)` helper beside `EmitIndirectDrawPrimitives` (`renderDraw.cpp:2644`) and call it from both `ExecutePreparedDraw` (:3844 block) and `CommitThinDraw` (`renderThin.cpp:1491–1496`), or thread the validation into `EmitIndirectDrawPrimitives` itself (it currently receives only `vk_buffer, buffers, count, stride` — extend its signature with the `BufferCache&`/address/limits it needs).
   - Bound gap: interim bounds are `vertexCount ≤ 2^24`, `instanceCount ≤ 2^16` (`:3874–3875,3909–3918`) — far above any legitimate draw here (mesh readback in the same log: `groups=92 max_primitives=128 capacity_vertices=384`, `game.log:32687`) and still able to exceed 10 s at this PS's per-pixel cost. Replace with the tessellation-style bound (`:3830–3836` clamps to a *known* `tess_max_indices`): for non-indexed draws clamp `vertexCount` so that `firstVertex + vertexCount` fits every bound vertex buffer — `(buffer_size(first binding) − firstVertex×stride)/stride` computed from the already-prepared `vertex_bindings` (`renderDraw.cpp:3243–3248`; thin twin in `CommitThinDraw`), and for indexed draws clamp `firstIndex + indexCount` against the index buffer analogously. Zero/oversized ⇒ skip command, logged.
   - Durable form (preferred, per CLASS_RG §4.1): **GPU-side clamp pass** over a stream-buffer copy of the args, mirroring `IndirectThreadPass` for dispatches (`renderCompute.cpp:1179–1186,1199–1311` — slot-acquired clamp buffer, push-constant limits, deferred finish notice). `vkCmdDrawIndirectCount` cannot clamp per-command `vertexCount`, so the pass must rewrite the args copy (`vertexCount=min(vertexCount, bound)`, `instanceCount=min(…, cap)`, zero ⇒ `vertexCount=0`) and the draw then reads the clamped copy. This removes the per-command `ReadMemory` stall the interim clamp pays on the execute thread (visible in E1c profile as readback/`wait_gpu` dominance).
2. **Validator observability (one-line class of fix, prevents the next blind sibling):** in `ShaderRecompiler.cpp:682–697`, when the stage is Pixel and the program has 3 loops but `InstrumentCountWordDiagnostics` validated **zero** sites, log a warning naming the hash. `InstrumentCountWordDiagnostics` already returns per-site `validated` (`CountWordDiagnostic.cpp:214`); only the zero-site aggregate is missing. Do **not** extend the matcher to the scalar `LT` loop — its bound (≤255 by `>>24`) is legitimate and a ≤11 clamp there would corrupt shading; extension, if the probe (§3) shows a genuine LT-form count loop, is to add `ULessThan32` with bound−1 semantics only for sites tracing to the same 3D image read.
3. **Upstream lifetime (assign before changing lifetime code):** run the existing `KYTY_IMAGE_TRACE` (§4d) as E3 once E2 names the corrupted datum (count word vs args record). No lifetime code change is justified until then.

## 6. E2 — one run that discriminates (a) vs (b)

Identical to E1c (bench harness, fresh `seed-base-8` copy, fresh stamp, 300 s, breadcrumbs + 1 s copies + kernel capture) **plus**, and only plus:

1. `KYTY_HANG_SNAPSHOT_DIR=<run>/hang` (E1c lacked a preserved device-loss report; `gpuBreadcrumbs.cpp:192` gates the report on `PerOperation() && StallSnapshot::Enabled()` — with both set, the report names the exact hung op + tick, closing E1c's residual "2599 vs preceding draw" ambiguity).
2. `KYTY_DIAG_COUNT_WORD=1` — compile-time per-site `validated=` lines for 2599/4c4a/3506 (`ShaderRecompiler.cpp:689–694`) and runtime `KYTY_DIAG_COUNT_WORD shader=… word=… INVALID…` lines on word change (`faultManager.cpp:221–241`, `FormatCountWordDetail` at `CountWordDiagnostic.cpp:231–245`).
3. Unconditional (pre-clamp) args logging for this family only, at the interim-clamp site (`renderDraw.cpp:3876–3908`): when `VS=6f9e978243267b71`, `LOGF` one line per command *before* any clamp/skip: tick/submission, PS hash, args address, stride, count_address value if present, raw `vertexCount/instanceCount/firstVertex/firstInstance` (indexed fields analogously). Family draws occur in ~24-draw groups a few times per run — bounded output. Logging the **raw** values is essential: with the interim clamp in tree the hang may not reproduce, but the corrupted datum is still recorded.

Decision table (first ring, or first anomalous log line if no ring):

| Observation in E2 | Conclusion | Fix |
|---|---|---|
| Raw `vertexCount`/`instanceCount` huge (≫ bound vertex buffer, e.g. ≥2^24 pre-clamp) on tick-31748-equivalent draw; all count-word lines valid ≤11 | **(b) confirmed**, (a) excluded | §5.1 (geometry-bounded clamp, both paths; GPU-side pass preferred) |
| Args sane (fits vertex/index buffers); `KYTY_DIAG_COUNT_WORD … INVALID` (`0xffff…`) for 2599 or 4c4a; compile log `validated=1` | **(a1)**: rewrite applied to a different loop than the one consuming the word, or bound re-derived inside loop | Probe dump (§3) to identify the unvalidated site; matcher fix at `CountWordDiagnostic.cpp:97–176` per missing rule |
| Args sane; count word valid; compile log `validated=0` for the hung PS | **(a2)**: matcher gap (LT form / phi / provenance) | Probe dump; targeted matcher extension (image-traced sites only) |
| Args sane; count word valid; `validated=1`; no INVALID line ever for the hung PS | Neither (a) nor (b) as stated → re-examine TC3 fault address against vertex/record buffers (corrupt descriptor specialization: many `shader resource specialization failed` lines exist in E1c log for *other* hashes) or R2-d barrier/recycle at that tick | E3 `KYTY_IMAGE_TRACE` run |

Falsifiability: if E2 logs a huge raw vertexCount *and* an INVALID count word on the same draw, upstream lifetime (R2-d) corrupted both buffers in one window — escalate directly to E3 image/args trace; ranking between (a)/(b) as proximate cause then follows whichever device-loss tick names.

## 7. Evidence pointers (exact)

- E1c freeze: `bc-1796860100.txt` lines 483–511 (3506 at tick 31745; 2599/4c4a at tick 31748, sub=34650); `bc-…0101/0102` byte-identical; producer `1c55…` at tick 31619 in `bc-1796860099.txt` window (merged-snapshot unique lines).
- Kernel: `kernel.txt` — fault `00:48:14` TC3 page `0x433B06B`, ring `00:48:16` seq 841243/841245.
- Word counts: E1c `game.log:7945,8246,8263,28988,29279,29282`; r5 `ring-timeout/runs/r5-bcsamples/game.log:7853,8157,8166,28942,29218,29220`.
- Seed: `seed-base-8/PPSA38500_01.002.001.kpm` lines 472–473, 674–675, 911–912, 1285–1286; `.use` lines 678–679, 703–704.
- Family bindings: `m4a/capture-count-image-producer.txt` (ordinals 146058/146178/146183 and repeats), `m4a/capture-count-image-bindings.txt:9,33,34,195,219,220`, `m4a/count-image-descriptor-summary.txt`.
- Loop semantics: `m4a/isa-35062359573ec117-loops.txt`; `shader-count/REPORT.md` §1.2–1.3 (producer clamp ≤11, record buffer `0x106c180000+0x30000` stride 512 × 384); `count-source/REPORT.md` §0–1.5 (invalid word, barrier emitted, recycled/re-upload candidates).
- Code: `CountWordDiagnostic.cpp:83–84,97,108–122,139–140,152–176,189–214`; `ShaderRecompiler.cpp:682–695`; `faultManager.cpp:221–241`; `renderDraw.cpp:2644–2661,3256–3267,3766–3842,3844–3924` (interim clamp, dirty tree); `renderThin.cpp:1381–1395,1491–1496`; `graphicsRun.cpp:3177–3241`; `renderCompute.cpp:1179–1186,1199–1311,1471–1499`; `gpuBreadcrumbs.cpp:192,238,321`.
- Prior synthesis: `docs/dev/experimental/CLASS_RG_DIAGNOSIS.md` §0 R1/R2, §4.1/§4.3; `ring-timeout/REPORT.md` §3,§5,§7.
- Runtime invalid-word observations (3506/02de only; none for 2599/4c4a anywhere in phase-8 evidence): `shader-capture/REPORT.md` §2.2.

## E2 outcome (2026-12-10, two runs)

- Run 0x65326432 (300 s, DIAG on): family draws never occurred (zero E2DIAG
  lines); all three family PS report validated=1 at compile. Clean completion.
- Run 0x65326433 (600 s): ended by Class H (pre-fix build); no family draws.
- Run 0x65316435 (300 s, post-H2-fix): family draws captured — args SANE
  (count=180, instances=1, stride=16) for PS 3506/02de/d2167b; run ended via
  Class G watchdog trap (guest abort stub), not a ring. Hypothesis (b)
  huge-args is refuted for captured draws; (a) refuted offline by probe.
  Remaining: E1c's specific 2599/4c4a draws uncaptured (timeline-dependent);
  E3 image/count-word lifetime trace is the next discriminator if it recurs.

## Class R reproduced with breadcrumb evidence (2026-12-10, run input-0x70726f6736)

- Kernel: `ring gfx timeout` + soft reset at wall 03:18:55.
- Hang snapshot `device-lost-...-tick53828.txt`: wedged op = draw-indirect
  VS=0x6f9e978243267b71 PS=0x02defa99cc8f3d1e, submission 2666 / op 471210,
  begun-not-finished while completed=471208.
- Breadcrumbs tick53826: burst of ~75 family draws (same VS, many PS
  variants) in submit sub56624, then fatal SUBMIT sub56625.
- Follow-up E2-regime rerun (input-0x70726f6737, DIAG on): no ring; all
  E2DIAG family draws read count=0/instances=0/geometry_bound=0 (producer
  args never written — 24061 skipped ops under logging perturbation), died
  via guest watchdog stub. Prime hypothesis now: producer compute skipped
  (frame budget) while consumer indirect draw still emitted against a
  stale/unwritten args buffer -> GPU-side garbage counts -> wedge. Audit
  E3 delegated (indirect emit paths + producer/consumer sync).

## E3 audit outcome (2026-12-10, workstream E3)

**Ranked root cause — two defects in series, both in owned `renderDraw.cpp`:**

1. **Upstream (data): producer-side args never written / stale slot read.**
   The wedge run's own log proves the fatal datum:
   `game.log:48367-48368,48372-48373` — `clamped indirect command 0 count
   3129026584 (0xba812818) -> 16777216`, `instances 1061678867 (0x3f47ef13)
   -> 65536`, emitted twice (the 3506 draw then the wedged 02de draw, same
   args address, cf. E2's shared `0x106c007b80` slot), interleaved with the
   RADV CS-cancel/GPUVM fault and the device-loss report at `:48375`.
   The values are float-like garbage, not a previous valid command
   (`180/1` in E2) and not zeros (6737's mirror state). Wedge run had
   **6865 skipped operations** (`frame-profile.txt:1`; `no-pipeline`
   dispatches incl. `a2c2ef490b824ac3`, `286c7bdec0ac9ddb`) and 540
   `kyty-sync-budget` lines — the frame-budget machinery skips producer
   dispatches (`pipelineCache.cpp:5020-5023` "draw/dispatch skipped this
   frame") while the consumer draw, whose pipeline is ready, still emits.
   `ReadMemory` (`bufferCache.cpp:1029-1050`) only waits on a
   *pending-guest-write fence for that range*; a skipped producer leaves no
   fence, so the host validates whatever stale bytes the mirror slot holds.
   6737 (24061 skipped ops) read zeros through the same code path → skipped
   as zero-count (`renderDraw.cpp:2748`), hence no wedge there. Which exact
   dispatch writes `0x106c007b80` was not identifiable from breadcrumbs
   (no addresses recorded); tick 53824 shows the preceding dispatches
   (`dfb6…/af6e…` 160×90, ComputeIndirect `27ee…/bbaa…`, plane-walk
   `01a4…`) — producer identity is not needed for the fix below.
2. **Proximate (validation): sanity *clamp* emits a wedging draw.**
   `EmitValidatedIndirectDraws` (`renderDraw.cpp:2663`) host-reads every
   command and re-emits it as a direct `vkCmdDraw` — host validation *does*
   run on this path this submit. But with `geometry_vertex_bound==0` (all
   6120 E2DIAG family lines in 6737; family VS binds no stride-sized vertex
   buffers, `renderDraw.cpp:3980-3987` yields 0) and `index_capacity==0`,
   the only remaining bounds were the sanity caps, applied as *clamps*:
   garbage was rewritten to 2^24 vertices × 2^16 instances and emitted —
   a guaranteed ring timeout at this PS's cost. `geometry_bound=0` means
   **unbounded** in this helper (`:2727` guards `bound != 0`), not
   clamp-to-zero. Across *all* phase-8 gameplay logs, the only
   sanity-clamp firings anywhere are these two wedge commands — no
   legitimate draw ever exceeded the caps.

**Emit-arm coverage audit** (all indirect arms):

| Arm | Site | Host-validated? |
|---|---|---|
| Normal indirect (family) | `renderDraw.cpp:3988-3996` → `EmitValidatedIndirectDraws` | Yes — ReadMemory + direct re-emit; geometry bound usually 0 for this VS → sanity-only (defect 2, fixed) |
| Thin indirect | `renderThin.cpp:1502-1503` | Yes, same helper, but geometry/index passed as literal `0,0` → sanity-only (covered by the same fix; thin needs its own bound plumbing — follow-up) |
| Tessellation indirect | `renderDraw.cpp:3900-3987` | Yes — count clamped to real `tess_max_indices`, but **instances never bounded** (fixed: sanity skip added) |
| Mesh-as-compute | `renderDraw.cpp:3776` `drawIndirect` | GPU-side, but args written by the same-submit writer compute with barrier at `:3747-3754`, count = host `record_count`; not the family path (no Mesh breadcrumb flag) — accepted |
| Mesh-task | `renderDraw.cpp:3872-3881,3541-3550` | Host count `min(emit.count, ReadMemory(count_address))` — validated |
| Table XPR | `tableXpr.inc:1999-2003` `drawIndirect{,Indexed}` | **No host validation at all** — direct GPU indirect on mirror args. Not reachable for this wedge (family is non-indexed → "unstorable: not indexed" at `renderDraw.cpp:4071-4075`; and the wedge log shows validated-path clamp lines). Latent unvalidated arm for its owner — do not extend table eligibility to this family without validation |
| `EmitIndirectDrawPrimitives` | `renderDraw.cpp:2644-2661` | Unvalidated GPU indirect (`drawIndirectCount` etc.) but **dead code** — no caller in tree. Owner should delete |

Barrier/flush hypothesis (iii) excluded for the validated path: the
producer→draw dependency is discharged host-side by `ReadMemory`'s
fence wait/flush (`bufferCache.cpp:1038-1050`), and H2's replay rebind
covers the bind/draw split a flush can introduce (CLASS_H §9). Hypothesis
(ii) (GPU-side direct indirect bypassing clamp) excluded for the family
by the clamp log lines themselves. Hypothesis (iv) mirror staleness is
real but downstream: the mirror faithfully returned stale slot contents
(floats vs zeros across runs = different slot histories); PaceGuestMirror
eviction (`bufferCache.cpp:4741`) only changes *which* stale bytes are
seen. Residual risk after the fix: garbage that happens to fall *within*
the sanity caps (e.g. count=10^7, instances=1) still emits — host-side
validation cannot distinguish it from a legitimate large draw; the
durable upstream fix is G2–G5 NOT skipping producer dispatches whose
output is consumed by a later draw in the same tick (or tracking
args-range provenance in BufferCache), which is that workstream's file
set, not E3's.

**Fix implemented (owned file only, `renderDraw.cpp`):**
- `EmitValidatedIndirectDraws` (`:2752-2771`): commands exceeding the
  sanity caps are now **skipped + logged** instead of clamped to the caps,
  when no real geometry/index bound clamped them first (geometry-bounded
  commands unaffected; instances cap applies unconditionally — no real
  instance bound exists in this helper). Covers normal + thin arms.
- Tessellation arm (`:3975-3984`): added the same instances sanity skip.

No change to `renderThin.cpp`: its defect was the same helper's clamp;
its literal `0,0` bounds remain a noted follow-up (panic-free: now
sanity-skipped rather than wedge-clamped).

**Build:** `kyty_gpu_bundle` only, noble flock on
`noble-linux-pristine/build.lock`, binds `AnyKyty-Kleiner:/work/src` +
`noble-linux-pristine:/work/linux-pristine` + `noble-ccache:/ccache`:
**exit 0** (`renderDraw.cpp` recompiled, 5/5 steps; one pre-existing
warning at `:2553`, untouched). Log:
`/mnt/hdd/anykyty-test/phase8-20261208/integration/classr-e3-build.log`.
Not committed/pushed; no GPU/game run by E3.

**Validation recipe for main:** deploy the rebuilt PRX and re-run the
wedge input `input-0x70726f6736` (same profile/env as the original run).
Expect: the tick-53826-equivalent burst logs
`GPU: skipped indirect command 0 count 3129026584 (exceeds sanity bound
16777216, no geometry bound; stale/unwritten args?)` (and/or the instances
variant) for the 3506/02de pair, **zero `ring gfx timeout` in the kernel
log**, no device-loss hang file, and the run continues past the burst
(guest watchdog/frame-profile termination as in 6737 is acceptable —
that is Class G, not Class R). Control: `input-0x65316435` (E2, sane
args 180/1) must be unchanged — no `skipped indirect command … sanity`
lines for the family and identical E2DIAG counts.
