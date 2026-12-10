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

## Evidence synthesis — all Class R (2026-12-10, CLASSR-SYNTH, docs only)

Scope: this section synthesizes CLASS_R_DEEPDIVE (above), CLASS_R_PROBE.md,
EVICTION_AUDIT.md (§§0–10), and the phase-8 STATUS ledger tail. It adds no new
runs and changes no verdict above except where a later section supersedes an
earlier one (flagged in §S.5). Three distinct wedger families now sit under
"Class R" and must not be conflated:

- **Family A (draw):** indirect-draw pixel shaders `35062359573ec117`,
  `2599a25246cb7357`, `4c4a4fe9ced97a17`, `02defa99cc8f3d1e`, all paired with
  VS `6f9e978243267b71`, count image `0xfbd7e10000+0xb6d00`.
- **Family B (compute buffers):** `fb3ca6c727da6121` (dispatch-indirect-threads,
  sentinel-walk over input buffers), `817d9d2f8e73938d` (direct, prefix-sum
  over a buffer-loaded count at offset +108), `e7a01e452c8778b7`
  (dispatch-indirect, pointer chase; wedged 4× per STATUS op-ts captures).
- **Class G terminations** (guest watchdog abort stub) are *not* Class R: runs
  dying that way (6435-era, 6737, 6748/6749/6752, 6785–6787 in part) prove
  only that no ring fired before the watchdog, nothing about input data.

### S.0 Provenance and evidence-integrity flags (read first)

1. **Runs 6788 and 6790 are INVALID — stale replays (harness bug).**
   Per the spawning brief, both runs replayed stale state instead of executing
   the intended fresh input/binary; the bug is fixed in the private harness
   but the two runs' outputs stand invalidated. **No conclusion may cite
   6788/6790** — not their tick numbers, not zero/negative transition or
   writer lines, not "no wedge". Lesson, stated as a rule for all future
   Class R evidence: a run directory existing, or a log existing, is not
   proof the intended binary/input ran. Every attribution run must first
   verify (i) fresh stamp dir with advancing mtimes/ticks, (ii) deployed PRX
   revision/hash matching the intended commit, (iii) seed dir identity
   (`seed-base-10`, auto-merge on). Any run failing (i)–(iii) is discarded
   *before* its data lines are interpreted — negative evidence ("zero
   transitions") from a replay is worse than no evidence, because it looks
   like a discriminator result.
2. **STATUS ledger lag.** The STATUS.md on disk ends at 782 lines / run 6782
   (HEAD `06cf8fd4` era). Runs 6784–6791 cited below come from the spawning
   brief's ground truth, marked **[brief]**, not from the ledger file. Where
   [brief] and the ledger overlap they agree; 6784+ detail should be
   transcribed into STATUS by its owner before being quoted as ledger fact.
3. **Writer-attribution commit identity.** The brief cites `608a0415`
   (writer-candidate attribution built, no writer lines captured yet, 6791
   pending). `608a0415` is **not a valid object in this repo's history**
   (`git cat-file` fails); the local equivalent is `cfdf7c0dc9`
   "writer-candidate attribution for watched buffers" (+ `6b5b9b4256` watch
   mutex fix, + `1045b2ee12` D/E extraction widening). Until main confirms
   `608a0415` ≡ `cfdf7c0dc9` in another tree, quote the local hashes.
4. **Duplicate 6782 sedimentary entries.** STATUS carries two 6782 entries
   with different "next discriminator" text (deferred-replay/P6-pin vs
   P6-refuted). The later entry supersedes on P6 (see §S.5); both agree on
   the facts (SRT +56/+72 register, zero host transitions, wedge tick 54934).

### S.1 (a) Confirmed facts

| # | Fact | Evidence (run / tick / shader) |
|---|---|---|
| F1 | Pre-validation, an invalid count word `0xffff0000` (start 0, bound 65535 → 65,536 iterations) in PS 3506's outer loop is a proven ring mechanism. Runtime INVALID observed for 3506 and 02de (`0 → 0xffff0000 → 0` flips); no runtime word ever observed for 2599/4c4a. | r5 (pre-validation); live run 124220, shader-capture §2.2; count-source §0 |
| F2 | On the validated build, **all three** family PS (3506/2599/4c4a, both production variants each) carry exactly **+20 SPIR-V words** vs r5 — one validated site each. A loop-guard build adds ~+479 instead, so +20 is the validator's signature. | E1c `input-0x65316334` game.log:7945,8246,8263,28988,29279,29282 vs r5 :7853,8157,8166,28942,29218,29220 |
| F3 | Offline probe: the validator's single site **is** the count loop in all three PS — `resource=` 26/27/22 = `si=`/capture slot of the sole `Uint/3D` image, `source_pc` = that image's `IMAGE_LOAD` PC (0x1e24/0x1f8c/0x1248), `dimension=4`, `validated=1`; canonical matcher shape (ULE32, header phi, preheader bound, `SubgroupUMaxU32`); 2599's 143 blocks are straight-line body code, same 3-loop nest. | CLASS_R_PROBE §2–§4 (branch `45b36976c9`, Dec-8 cross-check identical CFG/IR) |
| F4 | E1c freeze is instance-data-dependent, not shader-intrinsic: the 2599/4c4a pair succeeded at tick 31305 (sub 34206, ~11.4 s earlier) and again after recovery (ticks 34364, 45651, 54334, 55269); 3506 succeeded at tick 31745 on the validated build; freeze at tick 31748, sub 34650, TC3 VM fault `0x433B06B` at 00:48:14, ring 00:48:16 seq 841243/841245. | DEEPDIVE §2 (kernel.txt, bc-…0100/0101/0102 byte-identical) |
| F5 | Count-image producer `1c55d7dcf0bd821d` **did run** ~0.73 s / 129 submissions before the E1c freeze (tick 31619, sub 34521); a correct `1c55` clamps both word halves ≤11, so `high16=0xffff` at z=0 implies a lifetime defect, whatever the proximate loop. | DEEPDIVE §2/§4a; shader-count §1.2 |
| F6 | Family A reproduced with hang-snapshot naming: wedged op = draw-indirect VS `6f9e978243267b71` / PS `02defa99cc8f3d1e`, submission 2666 / op 471210 begun-not-finished (completed 471208), tick 53828; ~75 family draws in sub 56624 (tick 53826) then fatal sub 56625. | `input-0x70726f6736`, wall 03:18:55 ring + soft reset |
| F7 | The 6736 fatal datum is proven garbage indirect args at `0x106c007b80`: count `3129026584 (0xba812818)`, instances `1061678867 (0x3f47ef13)`, float-like, logged twice (3506 then 02de, same slot), interleaved with RADV CS-cancel/GPUVM fault. That run had **6865 skipped ops** + 540 `kyty-sync-budget` lines. | 6736 game.log:48367-48368,48372-48373,48375; frame-profile.txt:1; E3 audit above |
| F8 | Sanity-**clamping** garbage to 2^24 × 2^16 and emitting it is itself a wedge. Fix implemented (skip-not-clamp in `EmitValidatedIndirectDraws` + tessellation instances skip, `renderDraw.cpp` only, built exit 0, not run by E3). Across all phase-8 logs the only sanity-clamp firings anywhere are the two 6736 commands — no legitimate draw ever exceeded the caps. | E3 audit above; full-log search therein |
| F9 | E2 captures (when family draws occurred at all): args sane — count=180, instances=1, stride=16 (PS 3506/02de/d2167b); all three PS `validated=1` at compile. Runs `0x65326432` (300 s) had zero family draws; `0x65326433` (600 s) died via Class H pre-fix. | DEEPDIVE "E2 outcome" (2026-12-10) |
| F10 | Zero-skip wedge exists: seed-9 run 6741 (`input-0x70726f6741`, 600 s) — `exhausted=0`, 26 skipped ops, one ring at tick ~44853 (04:56:02) — with VRAM pressure active: local peak 7,359,827,968 vs target 7,152,934,912 (~460 MiB over), 11 age-eviction passes / 4,962 blocks (64 KiB), and **0** refault notices, 0 spoiled, 0 starvations, 0 unbound reads, 0 give-backs. | STATUS 6741 entry; EVICTION_AUDIT §0 (parsed [kyty-mem]/[kyty-mirror]) |
| F11 | Op-ts ground-truth wedgers (record-time breadcrumbs alone misnamed them; 6741 hang markers "unreliable, last-finished 817d"): `fb3ca6c727da6121`, `817d9d2f8e73938d`, `e7a01e452c8778b7` (4×). | STATUS op-ts entries (6741–6765 era) |
| F12 | 817d's legitimate runtime counts are tiny: ≤8 measured (6765, download-first probe). Its wedge therefore needs corrupted input, not legitimately large work. | STATUS 6765; EVICTION_AUDIT §2 |
| F13 | Host-transition watches on fb3c inputs have repeatedly seen **nothing**: main input buffer untouched t37947→t41103 (6755) with sane backing peeks at wedge bind (6756); SRT +56/+72 ptr-targets register correctly (Base48 fix `dd28b8a4`) with ZERO upload/download/evict/forget transitions before wedge tick 54934 (6782); D/E ptr-targets registered (descriptor-encoded sub-struct +8/+16 fields, `1045b2ee12`) with ZERO host transitions before wedge (6784 **[brief]**). | STATUS 6755/6756, 6777/6779, 6782; [brief] 6784 |
| F14 | SRT layout on the main struct (`src 0x101b2b66e8`, 6781 dump): repeating 64 B sub-structs; +56 (C ticket) and +72 (S staging) are valid pointers; **+88 = 0, +96 = 1.0f** — not D/E pointers. D/E (`0xb4150c9880`/`0xfbd21d9070`-pattern VAs) live in descriptor-encoded fields at sub-struct +8/+16, requiring Base48 descriptor decode, not raw-qword range checks. | STATUS 6781/6782; `1045b2ee12` diff comment |
| F15 | fb3c wedges persist after every coherence fix landed so far: after F2b (`bb908d85`) at tick 51055 (6767); after B4 taint + B4b BDA producer ranges (`9c778b218f`, `03ce95be5a`) in 6778/6779 — producer **not registered as skipped** even with BDA ranges; after wave-1 integration (B2/F2/F2b/F3/L3-SCAN3, `3118c8fddd`). | STATUS 6767, 6778/6779, wave-1 entry |
| F16 | Direct-dispatch dep-blocking is causally harmful and was reverted: dep-on → guest CPU crashes 6759/6761 (null-vtable tree-rebuild, PC `0xc099b0`); dep-off (6762, B3 `3c68bc1dbc`) → ring returns, no guest crash. Indirect dep-block retained. | STATUS B2/B3 entries |
| F17 | Watchdog deaths / fb3c wedge at tick ~40118 in 6785–6787 **[brief]**; zero-ring 600 s runs exist (6748/6749/6752, 6767–6769 era) ending via watchdog/guest faults, so ~half of flood-regime runs wedge and half don't — run-to-run timing/pressure variance is itself data. | STATUS 6748–6769; [brief] 6785–6787 |
| F18 | No amdgpu devcoredump available in this environment; per-op GPU timestamps do not exist — op-ts (submission-timestamp attribution hooks) is the only wedger-naming mechanism, and hang-marker files alone are unreliable (F11). | STATUS 6741 entry |

### S.2 (b) Refuted hypotheses (with the refuting evidence)

| # | Hypothesis | Refuted by |
|---|---|---|
| R1 | **R2-a1**: validator rewrote a *different* `<=` loop in 2599/4c4a. | Probe identity chain (F3): one site, it is the count loop's own comparison block (CFG 47/53/39), `source_pc`/`resource`/`dimension` all agree three-way. No second candidate exists in these bodies. |
| R2 | **R2-a2**: sibling count loop is matcher-invisible (LT form / phi outside header / bound inside loop / non-U32). | Probe §2 matcher-rule audit: all rules ✓ in all three PS; LT form is the scalar loop (≤255 by `>>24`), `!=` is the mask loop (≤32) — neither can reach 10 s. |
| R3 | "Producer never ran" (E1c count image). | F5: `1c55` at tick 31619, 0.73 s before freeze. Only "ran then image recycled/re-uploaded/overwritten" survives, as upstream mechanism under L1/L3 below. |
| R4 | PS-intrinsic / always-hangs shader defect. | F4: same pair succeeds before and after the freeze on the same build. |
| R5 | **R2-c**: systematic args layout/stride mismatch. | Same draws succeed before/after (F4/F9); a per-packet constant stride error would fail every instance, not one in seven groups (DEEPDIVE §4c). |
| R6 | "Huge indirect args" as the *universal* Class R mechanism. | True and proven for 6736 (F7) — but F9 captured sane 180/1 family draws, F12 caps 817d legit counts at ≤8, and fb3c/e7a01 wedges are buffer-data loops whose grids are clamped downstream. Huge-args is one arm (Family A, skip-era), not the class. Conversely **clamp-to-cap as a safe fix is refuted** by F8. |
| R7 | Budget-skip-only upstream ("skipped producer → stale args" as sole cause; E3 audit's original ranking). | F10: 6741 wedged with `exhausted=0`/26 skips. F15: fb3c wedges in 6778/6779 with producer not registered skipped under B4/B4b. The skip arm is proven only for the 6736-era draw path (F7). |
| R8 | P3 spoiled-bind reads (sparse-unbound = zero) as the 6741 mechanism. | F10 counters: 0 starvations, 0 spoiled in 6741. P3 remains a proven *class* at higher pressure (loud signature in other runs), excluded for 6741 specifically. |
| R9 | P4 BDA first-read-zero as 6741's sole mechanism. | 0 refault HackNotices in 6741 (1 in 6745 proves the class exists but is rare). Excluded for 6741; F3-era fixes (F5 drain ordering) target it regardless. |
| R10 | P6 window move/drop corrupting fb3c inputs. | 6782 (later entry): window moves in the wedge run are startup-only, unused windows; EVICTION §10 also shows direct moves gated to unbound windows. The F3 residency-repair fixes a real latent hole, but P6 is refuted *for fb3c* (F13). |
| R11 | Missing GPU barrier / flush-reset on the validated draw path (E3 hypothesis iii); GPU-side direct-indirect bypass (ii) for Family A. | E3 audit: `ReadMemory` fence-wait discharges producer→draw host-side; the 6736 clamp log lines themselves prove the validated path ran. EVICTION F8: failures are record-time upload ordering, not `pipelineBarrier` gaps. |
| R12 | TrimCompleted / pipeline-release freeing in-use buffer data (P8). | Audited clean (EVICTION §3 P8): completion-gated resets, pinned stream handles. |
| R13 | D/E pointers at raw SRT +88/+96 (VISIBILITY.md offsets for this layout). | F14: +88=0, +96=1.0f in the 6781 main-SRT dump. Superseded by descriptor-encoded +8/+16 (F14, `1045b2ee12`). |
| R14 | "Legitimately long data-dependent loop" for 817d. | F12: measured legit counts ≤8. A wedge at 817d requires corrupted count/input bytes (or a corrupted pointer chain), not workload. (For fb3c's sentinel walk this remains formally open until the list head/length is peeked sane at the wedging bind — see L5.) |
| R15 | Direct-dispatch dep-blocking as a safe mitigation. | F16 A/B proof: it converts rings into guest CPU crashes. Reverted in B3. |

### S.3 (c) Remaining live hypotheses, ranked

Ranking is for the *currently wedging* population (fb3c persistent, 817d/e7a01
recurrent, Family A dormant since the skip-not-clamp fix). "Kill" = experiment
whose negative result eliminates the hypothesis; "confirm" = its positive
signature.

| # | Hypothesis | For / against | Discriminator (kill / confirm) |
|---|---|---|---|
| **L1** | **Device-side slot divergence without host transition**: producer's BDA writes land in mirror slot A; consumer bind reads slot B (deferred-replay rebind, window rehoming after record, slot reuse — `GuestMirror::Bind` never clears, `guestMirror.cpp:1699-1711`). Host upload/download/evict logs are silent because no host copy ever moves. | For: F13 (three separate zero-transition observations incl. 6784 D/E), sane backing peeks (6756) alongside corrupted GPU reads, persistence after F1/F2/F2b/F3/B4 (F15). Against: none direct — it is precisely the "invisible to host logs" remainder. | **Confirm**: `[kyty-watch] peek…diverged=1` (device≠backing) on a D/E/fb3c target at a bind shortly before a wedge tick, with zero transition lines on that range. **Kill**: peek shows `diverged=0` with sane values at the last bind before *every* observed wedge (≥2 runs) — then the bytes were right and the loop is legit (→L5) or corruption is after bind (→L4). |
| **L2** | **Transitive producer corruption**: the immediate producer runs (not skipped, F15) but itself reads stale inputs one level up; B4 taint missed it because taint starts at *registered skips*. | For: F15 (producer executes, unregistered), F13. Against: no named chain yet — writer attribution has never captured a line (6791 pending [brief]). | **Confirm**: writer-candidate lines name producer P at tick T < wedge tick, and P's own input peek is diverged/garbage at T. **Kill**: named writer's inputs peek sane and its output range peeks sane post-execution, across ≥2 wedge runs. |
| **L3** | **P1 dual-dirty page re-upload** (EVICTION prime for 6741): a CPU-dirty 4 KiB page shared with producer output is uploaded over GPU bytes at consumer bind; silent, zero-skip, zero-refault. | For: uniquely fits 6741's full counter set (F10) and F7's float garbage in the skip era. Against (fb3c D/E specifically): 6784/6782 zero upload transitions on watched targets (F13) — but exact 817d +108 page and fb3c *input-buffer heads* were never watchpointed at upload granularity. | **Confirm**: `KYTY_BUFFER_WATCH` transition log shows an upload copy intersecting the watched page with `WriteTicks.Latest` after the page's CPU-dirty epoch and no eviction between. **Kill**: watched-range uploads carry only pre-producer epochs across wedge runs (→L1/L2). Fix if confirmed: EVICTION F1 (download-before-upload arbitration + union downloads; partly landed, re-audit coverage of the exact page). |
| **L4** | **P2 residual eviction loss**: incomplete download-on-evict / no-download give-back, incl. writes executed against unbound slots (bytes dropped by hardware, fault bitmap only — unrecoverable by bookkeeping). | For: 6741 age-evicted 4,962 blocks under permanent `Over>0`; F2b notes executed-unbound bytes stay lost. Against: F1/F2/F2b/F3 landed and wedges persist (F15); give-back/evict transitions absent on watched fb3c targets (F13). | **Confirm**: evict/give-back line on a watched range with `download_bytes < gpu_modified_bytes`, or `[kyty-mirror] download faulted in…` + `pinned…age eviction` lines correlating with wedge ticks. **Kill**: zero evict/give-back intersections on watched ranges across wedge runs under `Over>0`. |
| **L5** | **Shader-internal loop on legitimately long data** (fb3c sentinel walk / e7a01 pointer chase over a genuinely long/corrupt-at-source guest list). | For: sentinel/pointer semantics can wedge at *plausible* values; 817d's ≤8 cap (F12) does not bound fb3c's list. Against: backing peeks sane (6756) — but peeks sampled heads only. | **Kill**: download-peek of the full input head (first 64 B+ per EVICTION §6) at wedging bind shows a short/sane list. **Confirm**: peeked list is genuinely long with `diverged=0` — then the defect is guest-data-side (engine writes it) and host coherence is exonerated for that run. |
| **L6** | **P5 stream-memo stale small args** (≤16 KiB memo fast path serving pre-producer backing; fb3c args are 12 B at `renderCompute.cpp:1415`). | For: memo keys miss deferred BDA writes (EVICTION P5). Against: memo only feeds the *grid clamp*, which bounds work — cannot by itself wedge a data loop; F6 (authoritative-set check) already landed. | **Confirm**: memo-hit log on watched args with stale generation preceding a wrong-grid dispatch. **Kill**: no memo hits on watched ranges in wedge runs. Contributor at most; never sufficient alone. |
| **L7** | **P3/P4 at the pressure ceiling** (spoiled binds, first-read-zero) in later >7.9 GB runs. | For: proven classes with loud signatures (EVICTION P3/P4); F3/F5 fixes are recent. Against: excluded in 6741 (R8/R9) and no such lines reported in 6782/6784 wedge windows (F13). | **Confirm**: `could not allocate`/spoiled summary or refault HackNotice intersecting watched ranges before a wedge. **Kill**: wedge runs at high pressure with all three counters zero (as in 6741). |
| **L8** | **Family A recurrence by a non-validated path** (thin arm literal `0,0` bounds; tessellation instances; Table XPR unvalidated arm). | For: E3 audit coverage table — thin arm was sanity-only, Table XPR has *no* host validation (latent). Against: F8's fix covers normal+thin via the shared helper; no Family A ring reported since 6736 in STATUS tail. | **Confirm**: a Family A ring whose hang snapshot names a thin/XPR arm, or a `skipped indirect command…sanity` line absent where garbage args were emitted. **Kill**: 600 s seed-10 run with family draws present, zero rings, and only helper-path `skipped…sanity` lines. |
| — | E1c tick 31748's specific corrupted datum (count word vs args). | Unobservable in retrospect: E1c set neither `KYTY_DIAG_COUNT_WORD` nor args logging (DEEPDIVE §3/§6). F3+F7 make args prime by analogy, but analogy is not measurement. | Only a recurrence under the E2 regime (`KYTY_DIAG_COUNT_WORD=1` + pre-clamp args log + `KYTY_HANG_SNAPSHOT_DIR`) decides it. Treat E1c itself as closed-by-analogy, datum permanently unmeasured. |

### S.4 (d) Instrumentation gaps — what we still cannot observe

1. **No writer attribution in evidence yet.** Writer-candidate logging exists
   (`cfdf7c0dc9`, local) but 6791 is pending and has produced no lines
   **[brief]**. Worse, the hooks sit only at DispatchDirect /
   DispatchIndirectThreads / DispatchIndirect prepared-binding sites
   (`renderCompute.cpp` `NoteWatchWriterCandidate`, ≤512 lines, ≥1 tick/shader
   throttle) — PS draws, thin-resolved binds, and raw BDA/DMA writes via
   `NoteGpuWrites` are not writer candidates. Absent lines will *not* prove
   "no writer".
2. **No routine device-vs-backing compare at consumer bind.** `PeekWatchRange`
   exists with a `diverged` flag (download-then-peek), and was decisive where
   used (6756 sane backing), but peeks are change-detected, head-only
   (first 8 dwords), and sampled — L1's confirming signature may simply not
   have been sampled yet.
3. **Host transition logs stop at the host boundary.** Upload/download/evict/
   forget/give-back are logged; device-side slot identity (which physical
   32 MiB chunk slot a bind actually resolved to at execute time), deferred
   replay rebinds, and writes dropped against unbound sparse slots are not.
   This is exactly L1's hiding place.
4. **No per-op GPU timestamps; hang markers unreliable** (F11/F18). Op-ts
   naming is a hook-based workaround covering compute dispatch sites; draw
   and thin paths have thinner coverage.
5. **Pointer-target extraction was wrong for most of the campaign.** Wrong
   offsets (+88/+96, R13), a 128 GiB heap ceiling that excluded real D/E VAs,
   and relaxed extraction admitting float-bit false positives (6782) mean
   several "zero transitions" results (6777/6779 era) watched the wrong
   ranges. Only post-`1045b2ee12` observations (6784 **[brief]**) watch the
   descriptor-encoded +8/+16 D/E fields. Pre-fix zero-transition claims must
   be re-earned, not inherited.
6. **Observer effect is documented and large.** DIAG/logging regimes changed
   the outcome (6737: 24,061 skipped ops, all-zero args; 6432: family draws
   never occurred). Absence of a wedge under instrumentation is weak
   evidence; presence with instrumentation is strong.
7. **Ledger/provenance lag** (§S.0.2–3): STATUS ends at 6782 on disk;
   6784–6791 and the `608a0415` identity rest on the brief. Synthesis
   conclusions that need 6784+ (F13's D/E leg, F17) are marked **[brief]**
   and should be re-verified against primary logs before being used to kill
   L3/L4.
8. **Small-control-buffer watchpoints were never at page granularity.**
   817d's count lives at buffer offset +108; no run has yet logged
   `SynchronizeRange` upload copies vs `WriteTicks` for that exact page
   (EVICTION §6 Phase 2, still unimplemented as specified).

### S.5 Contradictions and supersessions between documents

| # | Tension | Resolution |
|---|---|---|
| C1 | DEEPDIVE §0 ranks R2-b (huge args) prime *for E1c*; E3 proves huge-args for 6736 only (F7). | E1c's datum was never measured (§S.3, last row). F7 confirms the mechanism for its own run; do not retro-claim tick 31748. |
| C2 | DEEPDIVE §6 decision table leaves (a1)/(a2) open pending probe; PROBE closes both offline (R1/R2). | Probe supersedes. §6's E2 table rows 2–3 are moot for 2599/4c4a. |
| C3 | E3 validation recipe expects zero rings on re-running 6736; STATUS later reports rings persisting (dispatch-indirect variants, CS `05dc60d7`/`8c003955`/`b1cb4fc`, 6739-era). | Not a contradiction of the fix: skip-not-clamp covers the draw-indirect validated arm only. Later rings are Family B / other arms (L8). |
| C4 | EVICTION §2 ranks P1 prime for 6741 and P3/P4 "excluded for 6741, live class at higher pressure"; §10 then implements P3/P4/P6 fixes. | Compatible: exclusion was run-scoped (F10 counters), fixes are class-scoped. Misquoting either scope is the error. |
| C5 | STATUS 6781: D/E "likely +104/+120/+128 heap patterns"; 6782: descriptor-encoded +8/+16; `1045b2ee12` implements +8/+16. | 6782 supersedes 6781. The +104… candidates remain in the scan list as false-positive-prone fillers. |
| C6 | STATUS duplicate 6782 entries: "remaining = deferred-replay window move hazard / pin windows" vs "P6 move hazard refuted for fb3c". | Later entry supersedes on P6 (R10); L1 survives in the narrower slot-divergence form (rebind-to-different-slot ≠ window move of a bound window). |
| C7 | Brief: writer attribution `608a0415`; local git: `cfdf7c0dc9` (+`6b5b9b4256`). §S.0.3. | Unresolved provenance; quote local hashes until main equates them. |
| C8 | Brief cites 6784–6791; STATUS on disk ends at 6782. §S.0.2. | [brief]-marked facts are secondary until transcribed. |
| C9 | "817d counts ≤8" (6765) vs "garbage-but-plausible count at +108" (6741 analysis). | Compatible: legit ≤8; wedge values are corrupted-but-plausible (not necessarily huge). Sentinel/pointer loops wedge at plausible values; hugeness was never required outside Family A. |

### S.6 (e) Recommended next three experiments (in order)

All three presuppose the §S.0.1 integrity gate (fresh stamp, PRX hash =
intended commit, `seed-base-10` auto-merge) — the 6788/6790 lesson applied
prospectively. Runs 6785–6787's shapes (watchdog death, fb3c wedge ~tick
40118) are the recurrence targets.

**Experiment 1 — 6791 as planned: writer-candidate attribution on fb3c + D/E.**
600 s, seed-base-10, `KYTY_BUFFER_WATCH_SHADER=fb3ca6c727da6121` (hex;
`renderCompute.cpp:659`), PS/watchdog profile identical to the 6785–6787
runs, binary including `cfdf7c0dc9`+`6b5b9b4256`+`1045b2ee12` (or the
`608a0415` equivalent once equated).
Expected signatures, in decision order:

- `[kyty-watch] writer-candidate shader=0x… tick=… addr=0x…` lines (≤512,
  ≥1 tick/shader throttle) naming the last same-{addr} writer before a wedge
  tick (~40118 shape) → join with that run's peek lines: writer identified +
  `diverged=1` peek on the same range ⇒ **L1 confirmed at that range**;
  writer identified + sane/`diverged=0` peeks throughout ⇒ producer wrote
  garbage itself ⇒ **L2**, and the next watch target is the writer's inputs.
- Writer lines present but the wedging consumer's D/E targets never appear
  as any candidate's addr ⇒ writer path uncovered (gap §S.4.1) — escalate
  hooks to `NoteGpuWrites`/thin binds before drawing conclusions.
- No writer lines at all ⇒ either no dispatch-site writer exists (device-side
  or draw/DMA writer) or the run is a 6788-class replay — check the §S.0.1
  gate first, then treat as L1 evidence, not as a null result.

**Experiment 2 — device-vs-backing divergence at the wedging bind (817d, then
fb3c).** Two 600 s seed-10 runs, `KYTY_BUFFER_WATCH_SHADER=817d9d2f8e73938d`
and `…=fb3ca6c727da6121` respectively (single-hash env, so one run each),
with the existing `PeekWatchRange` download-then-peek active on watched
ranges. Expected signatures:

- `[kyty-watch] peek addr=… diverged=1 vals=<device> pre=<backing>` on
  817d's count buffer / fb3c's input head **before** the wedge tick, with
  zero transition lines on that range ⇒ **L1 confirmed** (bytes correct in
  backing, wrong on device, nobody moved them) → fix direction becomes
  slot-identity/replay-rebind audit + EVICTION F7 zero-fill safety net
  reconsidered.
- `diverged=0` with sane short values (817d count ≤8 per F12) at the last
  bind before the wedge ⇒ **L1 killed for that target**, L5 (legit long
  loop) or post-bind corruption (L4 replay window) remains.
- `diverged=1` *and* a preceding transition line on the same range ⇒ L3/L4,
  and Experiment 3's logs already name which.

**Experiment 3 — page-granular P1/P2 watchpoints on 817d's count page (+108)
and fb3c input heads** (EVICTION §6 Phase 2, implemented minimally inside
`BufferCache`): log, for watched ranges only, every `SynchronizeRange`
upload copy (`{tick, is_written, copy addr/size, cpu-dirty?, in
gpu_modified_ranges?, WriteTicks.Latest}`) and every
`EvictBlocks`/`GiveBackBlocks` intersection (`{reason, download_bytes,
gpu_modified_bytes}`), plus memo-hit lines (P5). 600 s, seed-base-10,
`KYTY_BUFFER_WATCH_SHADER=817d9d2f8e73938d`. Expected signatures:

- Upload-over-watched-page **after** the producer's write tick, no eviction
  between ⇒ **P1/L3 confirmed** → EVICTION F1 arbitration is the fix (audit
  why landed F1 didn't cover this page: resident vs stream-memo path).
- Eviction intersection with `download_bytes < gpu_modified_bytes` ⇒
  **P2/L4 confirmed** → F1 union + F2 pin re-audit on that path (give-back
  no-download arm first).
- Memo hit with stale generation ⇒ **L6** (contributor; fix F6 coverage).
- None of the above across a wedge ⇒ host-side paths exonerated at page
  granularity; L1/L2 (Experiments 1–2) carry the remaining weight, and the
  fix budget moves device-side (slot identity, replay rebind, F7).

Explicitly **not** in the top three: re-running the E3 6736 validation
(skip-not-clamp is committed; a Family A recurrence would be caught by L8's
kill criteria in normal seed-10 runs), and any 6788/6790-style replay —
discarded per §S.0.1 before interpretation.

### S.7 Evidence pointers for this synthesis

- DEEPDIVE §§0–7 + E2/E3 outcomes above (E1c tick 31748, 6736 tick 53828,
  6737 mirror zeros, 6432/6433/6435 E2 runs, clamp-fix build log
  `integration/classr-e3-build.log`).
- CLASS_R_PROBE §2 (loop inventory, PCs 3506/2599/4c4a), §3 (site identity,
  validator rules), §6 (probe-specialization caveat).
- EVICTION_AUDIT §0 (6741 counters), §2–§3 (P1–P8), §5 (F1–F8 designs),
  §6 (watchpoint spec), §§8–10 (F2/F2b/F3 implementations).
- STATUS ledger: 6741 (seed-9 zero-skip), op-ts entries (fb3c/817d/e7a01),
  6755/6756, 6759/6761/6762 (B3 A/B), 6765 (817d ≤8), 6767 (post-F2b fb3c
  tick 51055), 6778/6779 (B4/B4b), 6781/6782 (SRT dump, +56/+72, tick 54934).
- [brief]-only: 6784 (D/E +8/+16 registered, zero transitions), 6785–6787
  (watchdog deaths, fb3c ~tick 40118), 6788/6790 (invalid stale replays,
  harness fixed privately), 6791 pending (writer lines).
- Code: `renderCompute.cpp` (`BufferWatchShaderHash:659`, `PeekWatchRange`
  diverged flag, `NoteWatchWriterCandidate`, gates `:1058-1064` 817d /
  `:1478-1491` fb3c in EVICTION-era numbering); `bufferCache.cpp`
  (`AddBufferWatch`/`WatchIntersects` `cfdf7c0dc9`, `SynchronizeRange`,
  `CollectDownloadCopies`, `EvictBlocks`/`ForgetBlocks`/`GiveBackBlocks`);
  `renderDraw.cpp:2663` (`EmitValidatedIndirectDraws`, skip-not-clamp);
  `CountWordDiagnostic.cpp:83-214`; commits `1045b2ee12`, `cfdf7c0dc9`,
  `6b5b9b4256`, `dd28b8a4`, `03ce95be5a`, `bb908d85`, `3c68bc1dbc`.
