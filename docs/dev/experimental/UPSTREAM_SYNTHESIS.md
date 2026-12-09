# Upstream / alternative-architecture synthesis for the RAGE-native backend

- Date: 2026-12-09
- Branch: `experimental/native-backend-backend`
- Stream: J (plan §5J). **Synthesis only — no code changes, no new research.**
- Method: skimmed `private research archive00`–`11` plus `M1-2026-12-07.md`,
  `M2-2026-12-07.md`, cross-checked against
  `docs/dev/NATIVE_BACKEND_BACKEND_PLAN.md` (rev 1.0), `NOTICE`,
  `THIRD_PARTY_NOTICES.md`. Report numbers below (`[05]`, `[M1]` …) refer
  to files in private research archive.

## TL;DR

1. The prior research **supports the plan's shape** (frozen PM4 fallback,
   validated-not-blind templates, AOT/precook, capture-replay-first,
   cross-vendor feature detection) but **does not support the implicit
   hope that bypassing PM4 fixes the hang class**: the documented defects
   live in the shared shader recompiler, descriptor/mirror sync, and
   memory policy, which the plan correctly reuses (§1, §3.5) `[00][05][06][M1]`.
2. Only the **GPL-2.0-only AnyPS5 family** (simnJS, boykopovar,
   GTAVI-Recomp) is copyable. Everything Xbox/Switch/GPL-3/DMCA is a
   clean-room *facts-and-behaviour* source at best, and several of its
   headline mechanisms are inverted or absent on GFX8/AGC `[01][02][04][10][11]`.
3. The highest-value borrowables are already identified in `[00]`/`[11]`:
   upstream #499 shader model + precook/pipeline-binary dedup,
   cherry-picked loop/wave/descriptor fixes, `aps5-frame-*` extension
   (largely built in M2) `[M2]`, and Polaris/RADV policy items that must
   still be A/B-validated on the RX 580 `[04][06][07]`.
4. Six plan items are in tension with prior research and need explicit
   resolution before implementation (§5): `ResourceBroker` as a second
   resource registry, Rust scheduler/resource-lifetime candidates,
   shader-catalog keying vs. #499, persisted template keys vs.
   device/stamp invalidation, RAGE hook provenance, and the Phase-2
   pixel-match gate vs. same-class hashing rules.

---

## 1. What genuinely applies to a native/AGC native backend

### 1.1 Recompilation — shader recompilation yes, whole-game recompilation no

- **Shader recompilation (applies, already the architecture).** AnyKyty
  relinks guest code and HLEs PRX libraries; only guest *shaders* are
  recompiled (GCN/RDNA → IR → SPIR-V) `[05][11]`. The upstream "#499
  shader model" is the documented fix for the exact hang class: one
  module per guest program keyed by program + *real* static state
  (wave mode, float mode, export formats), no frozen descriptor
  specialization (V# read at runtime), one fixed bindless image heap,
  three cache layers (stable recipes / disposable SPIR-V /
  content-addressed driver binaries), no in-game compiles `[05][00 §3]`.
  This maps directly onto plan §3.5 — provided the catalog key follows
  #499 (§5, C3).
- **Loop/wave correctness must come with it.** Uniform (workgroup-
  broadcast) guards for barrier-bearing loops, empty-walk bounds
  (4096 / 65536), pointer/range validation and cycle detection — *not*
  per-lane caps, which truncate guest data and then SIGSEGV in guest
  code `[00 §5][05][06][M1 §Why-not-a-loop-cap]`. M1 verified the APR
  fix (`58f6b76f04`) and two sync/helper-lane fixes at unit level, but
  its integration gate stayed non-deterministic because the runaway
  loops live in the old shader model `[M1]` — a native pass layer that
  reuses the same recompiler inherits this until the #499/loop work lands.
- **Divergence/EXEC modelling concepts (clean-room only).** larp and
  Victory model EXEC as per-lane booleans over reduced ordered BDDs,
  wave-wide barrier regions, and LDS disjoint-range proofs
  `[01][02]`. The *ideas* are relevant to auditing plan-covered compute
  passes; the implementations are GPL-3, GFX10→DXIL, and in Victory's
  case the wrong wave direction (wave64→32 folding; GFX8 needs the
  inverse) `[02][01]`. ProjectReCity's "one invocation = one lane,
  EXEC = per-invocation active flag, wave64 needs explicit emulation"
  contract `[03]` likewise describes RDNA2-on-host, not GFX8 (below).

### 1.2 Capture/replay modularity — applies strongly; mostly already built

- M2 extended `aps5-frame-*` (calls v3, now v4) with `PipelineKey`,
  `DescriptorState`, `ResourceState`, `SyncState`, `ShaderCapture`
  records, a self-describing manifest (commit, stamps, device identity,
  settings, expected hashes), `--strict --no-synthesize` replay, and a
  capture-diff tool; host round-trip and shader-differential gates pass,
  live the PS5 title capture is a shader-state record but stops at a guest
  remap `[M2][09]`. Plan streams B/I should **extend this**, not build a
  parallel format — `[09]` and `[00 §6]` explicitly say "extend
  aps5-frame, do not replace with GFXReconstruct".
- External gates stay **process-level**: GFXReconstruct (MIT) at the
  Vulkan layer, RenderDoc (MIT) for first-bad-pixel `[00 §6][09]`.
  GFXReconstruct captures *host Vulkan*, so it validates the frozen
  renderer and (later) native-path output, but cannot see AGC/RAGE
  semantics — that layer needs the `aps5-frame` records plus the plan's
  AGC tap (§3.2 of the plan).
- AGC modularity already on disk — `libSceAgc` packet builders →
  `libSceAgcDriver/Execution` → KytyShim → `core/kyty` — should be kept
  byte-observable (golden TSVs) and only incrementally seam-refactored
  (`TargetProfile`, `ShaderBackend::Prepare/Translate/Compile`) before
  any renderer abstraction `[09][03]`. This is the correct template for
  plan §3.1 layer 2: a tap at the existing Submit seam, not a new
  frontend.

### 1.3 RADV / ACO / NIR lessons — applies, with GFX8-specific inversions

From `[06]` and `[07]` (Mesa 26.2.8 / main, target RX 580):

- GFX8 is **wave64-only** (no wave32, subgroup 64 min=max); RADV lowers
  to structured SPIR-V control flow and ACO reconstructs EXEC per loop.
  Emulator obligations: strict (EXEC-ANDed) ballot, `v_readfirstlane` =
  first **active** lane via `OpGroupNonUniformBroadcastFirst`, subgroup
  scan/shuffle ops (not LDS/atomics), uniform control flow at barriers,
  `NonUniform` on lane-varying descriptor indices, robust/null-descriptor
  zero-fill for OOB guest loads, keep 8/16-bit ops 32-bit (fp16 off by
  default on GFX8) `[06]`.
- **GPL fast-link is suspect on RADV**: upstream ships
  `KYTY_PIPELINE_LIBRARIES=0` on RADV `[11][00 M3]`; `[07]` finds no
  GFX8 confirmation for the fast-link hang but recommends a monolithic
  fallback. Plan §3.5 template/pipeline caching must keep this gate.
- **Pipeline binaries are device/driver/UUID-opaque** (blake3 keys);
  store per device+driver, never share across adapters `[07]`.
- Driver-owned, not emulator-owned: sparse VA mapping, PRT control,
  DCC state, TTM migration/eviction, ring recovery. Known 26.2.8 gaps
  fixed only in 26.3/main relevant here: Polaris SDMA
  FENCE/POLL_REGMEM hangs, MTYPE=UC gang waits, sparse VA/control-bit
  fixes `[06][07]`. No driver patches — upgrade Mesa instead `[06]`.

### 1.4 Memory models — applies as policy, not as mechanism

- **Segmented mirror is mandatory, not a preference.** RADV/GFX8 caps
  `maxBufferSize` at ~4 GiB (0xfffffffc), sparse alignment is 64 KiB,
  and a 40 GiB mirror must be ≥10 sparse buffers with coalesced binds;
  full rebind storms are ~1280 VA ioctls `[07]`. Plan §3.3's "covered
  native resources must not depend on mirror slot adjacency" is
  consistent — but any broker design that assumes one large sparse
  range is illegal on this driver `[07 §Bottom-line]`.
- **GFX8 PRT hazards are device-global**: enabling PRT sets
  `VM_PRT_CNTL` and disables unmapped-access faults GPU-wide, and the
  GFX6–8 NULL-PRT SMEM bug returns garbage instead of zero unless
  RADV's LOW-VA workaround applies `[07][06]`. Consequences for the
  plan: keep sparse/PRT lifetimes short, zero-fill unbound ranges,
  never rely on faults, and test with a second Vulkan app running
  (desktop-stability constraint, plan §2) `[07][00 M3]`.
- **Budget semantics**: `heapBudget = heap_size − global_usage +
  app_usage` (includes desktop/other apps), `heapUsage` is per-process;
  it is advisory and volatile. VMA's `WITHIN_BUDGET` only gates
  *dedicated* allocations — pooled blocks can exceed budget `[07]`.
  Lichii's silent-spill detection (`vmaGetAllocationMemoryProperties`
  after alloc, spilled bytes feed retention) `[04]` and its retention
  controller (follow lowest recent budget, slow raise, 150-frame
  minimum eviction age, burst/host reserves) are the two most concrete
  memory borrowables — as clean-room behaviour, GPL-3 code excluded.
- **Tiering vocabulary from Xbox (policy only)**: classify resources
  critical / scaled-optional / reused / streaming; feedback-driven
  residency (desired LOD vs resident set, clamp sampling, hysteresis —
  an "SFS proxy"); gate heavy features on measured headroom, not just
  capability bits `[08]`. This maps cleanly onto plan §3.3 residency
  tiers and §3.7 reversible reductions. The mechanisms (BCPack,
  hardware tile maps, DirectStorage) do not transfer (§2).

---

## 2. What does NOT apply, and why

| Idea / source | Why it does not apply here |
|---|---|
| Whole-title recompilation (the city/G6Recomp/ReCity lineage) `[03]` | AnyKyty's proven path is relinker + PRX HLE + shader recompilation `[05][11]`; plan §2 mandates reusing it. ReCity is additionally pre-boot (no draws/present) `[03]`. |
| Xbox D3D12.X interception, DXIL SM6.6, GFX10 decoder/IR, root signatures, WDDM residency, `by_hash` rule tables (larp, Victory) `[01][02]` | Wrong ISA (GFX10 vs guest RDNA1/GFX8-host), wrong API, wrong backend (DXIL vs Vulkan/SPIR-V), title-derived tables legally unusable. |
| Wave64→Wave32 folding (Victory), Wave32-on-wider-host extraction (lichii) `[02][04]` | Direction is inverted: GFX8 host is wave64-native; guest wave32 needs pairing/64-bit masks, not folding down `[06][00 §5]`. |
| Native mesh/task shaders, hardware RT/BVH on the target `[05][06]` | GFX10.3+ only in RADV; absent on RX 580. Mesh-as-compute + software BVH walks are the fallback, permanently, on this hardware `[05][11]`. |
| Lichii `radv_offline` fake-device compilation `[04]` | Covers gfx1030+, explicitly not GFX8. |
| RGP profiling `[00][09]` | RDNA2+ only; not available on RX 580. Use RADV trace / frame profiler instead. |
| Xbox SFS hardware formats, BCPack, DirectStorage, exact 8/2 GB split `[08]` | Hardware mechanisms with no Vulkan/AGC equivalent; only the policy (§1.4) transfers. |
| ReCity scale figures (58 GiB pools, 3.8 GiB pipeline caches, 26,503-shader corpus) `[03]` | Self-reported, DMCA-derived provenance, and far beyond an 8 GiB RX 580. |
| Lichii's 9.5→21 FPS DCC claim `[04]` | Single-machine, Switch title. `[00]` requires independent A/B vs `RADV_DEBUG=nodcc` and `VK_EXT_image_compression_control` on this title/card before any adoption. |
| GPL fast-link as a performance assumption `[07][11]` | Kept off on RADV upstream; treat as suspect until locally proven (§5, C4). |
| boykopovar `libSceAgcDriver/Graphics` + old `core/shader` `[11]` | Superseded by the Kyty core; port library-level fixes only, never transplant the old driver. |

---

## 3. Licensing constraints on reuse

Our tree is **GPL-2.0-only** (`LICENSE`, `NOTICE`); GPL-2.0-only files
present in-tree block any GPL-3 relicensing of the combined work `[10]`.

| Tier | Sources | Rule for the native backend |
|---|---|---|
| **Copy / cherry-pick OK** (GPL-2.0-only) | simnJS/AnyPS5 (`AnyKyty` @ `bde2a6a7`), boykopovar/AnyPS5 (`main` @ `f408b1ed`), JamesCicada/GTAVI-Recomp `[11][10]` | Cherry-pick by topic with `-x` + `Cherry-picked-from:` (never full-merge: ~3,423 upstream-only commits) `[00 §11][11]`. Preserve KytyPS5 GPL-2, InoriRus MIT, CC0, shadPS4 notices. GTAVI-Recomp is docs/tests only. |
| **External / process-level OK** | GFXReconstruct, RenderDoc, RMV, RGA (MIT); SwiftShader/lavapipe (process ICDs); Mesa/VMA as runtime deps (MIT components) `[09][10]` | Run as separate processes/tools; do not link into `kyty_gpu` without review. |
| **Linkable with notice / review** | SPIRV-VM (MIT) `[09]`; SPIRV-Tools/SPIRV-Cross (Apache-2.0) `[09][10]` | ⚠️ **Open blocker**: `THIRD_PARTY_NOTICES.md` records that statically linked SPIRV-Tools in `kyty_gpu.prx` is "not yet compatible with GPL-2.0-only" (KI-21) and needs a recorded decision before publication. The native backend must not widen this exposure. |
| **External only** | SPIRV-Interpreter (MPL-2.0); SwiftShader if linked `[09][10]` | Keep out of the binary. |
| **Reference only — no code** (GPL-3.0-or-later) | larp/larp-amd `[01]`, Victory/Hydra `[02]`, ProjectReCity `[03]`, Lichii (GPL-3 whole despite per-file SPDX mix) `[04][10]` | Clean-room facts/behaviour only: no copied code, comments, identifier/table choices, or transliterations `[10]`. Separate-process tools are allowed; in-process linking/integration is not. |
| **Never** | the city/G6Recomp mirrors (404/451/DMCA) `[03]`; Marvisak/VIctory (DMCA) `[02][10]`; no-license and non-commercial repos; Hydra's `bcpack-tables.bin` (outside its own licence) `[02]` | Do not mirror, ingest, or use. |
| **Never, regardless of source licence** | Game-derived data: packages, shader dumps/corpora, per-hash rule tables, binary offsets, keys, captures in git `[01][02][10]`, `NOTICE` | Emulator licences grant no rights to game content. Captures stay private; CI uses synthetic fixtures `[00 §6][09]`. |

Rust note (plan §6): any adopted crate needs a per-crate audit —
MIT/Apache-2.0-only, no GPL-3 crates `[00 §9 rule 3]` (the launcher's
existing Rust deps use the MIT arm of their dual licences,
`THIRD_PARTY_NOTICES.md`).

---

## 4. Concrete borrowable mechanisms (short list)

Form key: **copy** = GPL-2 cherry-pick; **concept** = clean-room
reimplementation from facts/behaviour; **tool** = process-level use;
**A/B** = adopt only after local validation on RX 580.

1. **#499 shader model + three-layer caches** — one module per program
   + real static state, runtime V#, fixed bindless heap, precook with
   zero-compile audit. **copy** (selective) `[05][00][11]`.
2. **boykopovar donor fixes** — APR `58f6b76f04` (done in M1), AJM
   `256b5f3322`, loop/wave/EXEC/LDS/descriptor commits enumerated in
   `[11]` P0/P1 lists. **copy**, cherry-pick only `[11][M1]`.
3. **Pipeline-binary dedup + first-use creation** (`133f62aa12`,
   `b563b628ee`) and precook store (`KYTYCODE`/`KytyPC2`/`KYTYCB2`,
   `kyty_precache`, `kyty_precook_audit.py --require-zero`). **copy**
   `[05][11]`. Directly serves plan §3.5's zero-late-compile gate.
4. **Pipeline journal replay at device creation** (boykopovar
   `PipelineJournal.cpp`) — the legitimate ancestor of plan §3.4
   command templates, *provided* replay rebuilds fresh command buffers
   and revalidates every binding `[03][11]`.
5. **`aps5-frame-*` v4 records + strict replay** (`PipelineKey`,
   `DescriptorState`, `ResourceState`, `SyncState`, `ShaderCapture`,
   self-describing manifest) — extend with AGC-level records for the
   tap (the `SparseBind` record was reserved, not emitted, in v3)
   `[09][M2]`. **own tree, extend.**
6. **GFXReconstruct / RenderDoc as external gates**; first-bad-pixel
   and host-Vulkan regression. **tool** `[09][00]`.
7. **Differential oracles**: SPIRV-VM (MIT, straight-line ALU) +
   `tools/hw-oracle` on Polaris + a seeded independent GCN/RDNA
   ALU/EXEC/LDS interpreter built incrementally (no faithful one exists
   off the shelf). **tool/copy-MIT + own work** `[09][00][05]`.
8. **Silent-spill detection + retention controller** (lichii
   behaviour): post-alloc `vmaGetAllocationMemoryProperties`, feed
   spilled bytes to retention; lowest-recent-budget following, eviction
   age hysteresis, burst reserve. **concept + A/B** `[04]`.
9. **Polaris DCC policy**: A/B colour-compression-off via
   `VK_EXT_image_compression_control` (keep depth), incl. mipmapped
   zero-allocated and SDMA-copy cases. **A/B — do not assume the
   reported gain** `[04][06][07][00 M3]`.
10. **Correct subgroup/loop semantics package**: uniform barrier
    guards, empty-walk bounds, `NonUniform`, strict ballot,
    first-active-lane broadcast, robust loads, `KYTY_WAVE_SPLIT_CHECK`
    A/B on GFX8. **copy (upstream commits) + own tests** `[00 §5][05][06]`.
11. **RADV gates**: `KYTY_PIPELINE_LIBRARIES=0` (no GPL fast-link),
    monolithic fallback, driver-specific pipeline blobs, Mesa ≥26.3
    for SDMA/gang fixes. **copy config + A/B** `[11][06][07]`.
12. **Memory tiering policy**: segmented ≤4 GiB sparse mirror, 64 KiB
    coalesced binds; budget polling + admission reserve protecting the
    desktop; critical/scaled/reused/streaming classes; SFS-proxy
    desired-vs-resident LOD clamp with hysteresis. **concept (Xbox)
    + own implementation on VMA policies from [05][07][08].**
13. **Generation-tagged streamed textures + retained-texture cap** and
    **alias-only-when-shared-pages with undefined-layout barriers**
    (larp behaviour) — relevant to plan §3.3 generation IDs and §3.7
    residency, as *design facts* only. **concept** `[01]`.
14. **Shadow-page/dirty-journal/quarantine eviction** (Victory
    behaviour) as a candidate model for broker eviction — **concept
    only**, and only if it does not duplicate `MemoryTracker` (§5, C1)
    `[02]`.
15. **Mesh-as-compute fallback** (already private in-tree) + bounded
    indirect operands; software BVH-walk emulation for RT-class
    shaders. **own tree, keep** `[11][05]` — the primary path on GFX8,
    not a stopgap.

---

## 5. Conflicts / tensions with the new plan (flagged, with resolution)

| # | Plan item | Prior research | Resolution needed |
|---|---|---|---|
| C1 | §3.3 `ResourceBroker` as a new registry with generations/ownership/residency | `[00 §9]` "preserve C++ `MemoryTracker`/`RegionManager`/`PageManager`; one owner per resource domain; Rust must not create a second allocator/tracker"; `[07]` VMA caveats. A second registry duplicating dirty-bit/fault/lifetime state is the named anti-pattern. | Broker = **facade/adapter over the existing tracker+mirror+VMA**, single owner per domain; no parallel lifetime bookkeeping. State this in Phase 0.5 gate. |
| C2 | §6 Rust candidates include *pass graph/scheduler* and *resource-lifetime policy* | `[00 §9]` explicitly: scheduling → preserve/refactor C++; resource ownership → preserve C++; Rust only for offline tools, behind one batched C ABI, with measured benefit. | Downgrade these two candidates to "evaluate with burden of proof vs. [00] prior decision", or restrict Rust to offline catalog/annotator components (the `[00]`-approved category). |
| C3 | §3.5 catalog keyed by "guest hash + variant + pipeline state" | `[05]` #499: keyed by program + real static state only; **no frozen descriptor specialization**. Freezing descriptor state into the key reintroduces the #314-class staleness. Also any `core/kyty/graphics/shader/**` change invalidates the precook stamp (SHA-256 of `core/kyty/CMakeLists.txt`) `[05][11]`. | Catalog key = #499 key (program + wave/float/export state); descriptor/resource state stays runtime. Template/catalog invalidation must include recompiler + driver stamps (see C4). |
| C4 | §3.4 templates "persisted across sessions", invalidated on driver/device/feature change | Incomplete vs. `[07]`: blobs are vendor/device/`pipelineCacheUUID`/driverVersion-specific; `[05]`: stamp churn invalidates precook; `[11]`: no GPL fast-link on RADV. A persisted template missing the recompiler stamp or served via fast-link on RADV reproduces stale-replay/hang classes. | Key must include: device UUID + driver version, recompiler/precook stamp, feature set, **and** the RADV GPL gate. Plan already requires per-bind revalidation — keep it non-negotiable. |
| C5 | §3.1 layer-1 RAGE hooks from guest-binary signatures/call sites | `[02][03]` reject fixed-offset patches and per-hash/title tables as fragile and legally tainted; `[01]` warns title-specific offsets churn per build. The plan's "only where semantics are reliably known" mitigates this but does not specify provenance rules. | Require: build-hash pinning, signature (not offset) matching, capture/replay-verified semantics, explicit fallback on mismatch, and **no game-derived tables/hashes in git** (§3). Record confidence per interception map (private research archive). |
| C6 | §1 hypothesis: bypassing PM4 avoids churn and "exposes shared defects where they can be fixed once"; §4 Phase-2 gate (SSIM ≥ 0.99, max channel diff ≤ 2) | `[M1]`: hang moves between independent shaders; APR/descriptor-mirror sync/loop semantics are shared and PM4-independent. `[00 §6][09]`: golden hashes valid only within same build/driver/clock class, with thresholds for TAA/particles. A single max-diff ≤ 2 gate may false-fail on legitimate nondeterminism or false-pass on wrong-but-close output. | Keep the hypothesis labelled unproven (plan does); Phase-2 pass criteria should add same-class reference conditions and per-pass-class thresholds, and not attribute hang fixes to the bypass itself. |
| C7 | §3.6 "native mesh shaders when supported" | `[06][05]`: unavailable on GFX8 target; supported only on other vendors' newer GPUs. Risk: covered-pass claims silently assume host support the RX 580 lacks. | State mesh-as-compute as the *primary* target path; native mesh is a cross-vendor bonus behind feature detection (plan §2 already requires this — make §3.6 say so). |
| C8 | §3.3 timeline-semaphore handoffs + residency tiers, §2 desktop stability | `[07]`: GFX8 PRT is device-global (faults disabled GPU-wide, NULL-PRT garbage); budget includes other apps and is volatile; `DISALLOWED_AMD`-style caps convert pressure to hard OOM. Cross-vendor sparse/budget semantics differ `[07 §Desktop/cross-vendor]`. | Phase 0.5 tests must include: second-Vulkan-app coexistence, budget-shrink fault injection, and unbound-read zero-fill checks — as `[00 M3]`/`[08]` validation lists prescribe. |
| C9 | §3.1 layer 2 "must not become a second general-purpose PM4 renderer" | `[09][03]`: the seam already exists (`libSceAgcDriver/Execution` + KytyShim); `[11]`: never transplant boykopovar's old `Graphics` driver. Risk is real: an AGC tap that grows its own PM4-equivalent decoder duplicates the frozen path. | Constrain layer 2 to *record + reconstruct + hand off*; any new decode logic goes through existing seams with golden tests. |
| C10 | §4 Phase 5 gate "zero late compiles (seeded 180 s)" | `[00 M4][05]`: zero-compile is achievable only with precook + stamp stability; any shader-tree edit mid-phase invalidates the seed. `[M2]`: live captures currently stop at guest remap, so "seeded" capture completeness is not yet proven for full frames. | Gate Phase 5 on the precook audit tooling (`kyty_precook_audit.py --require-zero`) and stamp stability, not wall-clock seeding alone. |

**Already aligned (no action):** plan §2 reuse/freeze/cross-vendor/no-Windows-execution
rules match `[00 §2][07]`; §3.4 "never blind replay" matches `[03][09]`;
§3.7 reversible reductions + no stretching of loading art matches
`[08]` budget-gated tiers and `[00]`; §0 FPS semantics correct the
over-claims `[00 §14]` warned about; §6's measured-benefit Rust rule
matches `[00 §9]` except for C2's candidate list.

---

## 6. Implications for streams B–J (one line each)

- **B (AGC tap):** record at the existing Submit seam; emit records
  compatible with `aps5-frame` (§4.5) instead of a new format `[09][M2]`.
- **C (RAGE ID):** signature + semantics + build-hash pin + fallback
  (C5); confidence levels in interception map (private research archive) `[02][03]`.
- **D (hang root cause):** start from `[06]` emulator-vs-driver split
  and `[M1]` evidence (moving failure point); APR class already fixed.
- **E (AOT):** adopt #499 keying + precook audit (C3, C10) `[05][11]`.
- **F (broker/templates):** facade-only broker (C1); full stamp/device
  keying + RADV GPL gate (C4) `[00][07]`.
- **G (mesh/reductions):** mesh-as-compute primary on GFX8 (C7);
  Xbox-style budget-gated tiers `[08]`.
- **H (Rust):** restrict to offline catalog/analysis unless C2 burden
  is met `[00 §9]`.
- **I (capture/replay):** extend v4 format; GFXR/RenderDoc external
  only; same-class pixel gates (C6) `[09][M2]`.
- **J (this stream):** no further upstream reading needed until a
  specific cherry-pick (GPL-2) or A/B (Polaris policy) is proposed.

## Source index (one line each)

- `[00]` Final synthesis: correctness → capture → Polaris validation →
  precook → memory; Rust deferred; cherry-pick never merge.
- `[01]` larp: Xbox/GFX10/GPL-3 — clean-room memory/cache/divergence concepts only.
- `[02]` Victory/Hydra: Xbox/GPL-3/DMCA — EXEC/BDD/LDS concepts only.
- `[03]` the city/ReCity/G6Recomp: DMCA/pre-boot/GPL-3 — compact-IR +
  journal concepts; GPL-2 leads (GTAVI-Recomp, boykopovar) are the takeaway.
- `[04]` Lichii: Switch/GPL-3 — strongest Polaris host-policy source
  (DCC, silent spill, retention); all claims need local A/B.
- `[05]` simnJS upstream: #499 model, precook, memory system; no GFX8 enablement.
- `[06]` RADV/ACO/NIR: wave64/EXEC/ballot/`NonUniform` obligations; no driver patches.
- `[07]` RADV/amdgpu/TTM/VMA: 4 GiB sparse cap, 64 KiB align, PRT-global
  hazards, budget formula, VMA pooled-budget caveat.
- `[08]` Xbox Series S: tiering/feedback-residency *policy* blueprint only.
- `[09]` Capture/replay/modularity: extend `aps5-frame`; MIT tools
  process-level; build independent RDNA oracle; seam-refactor before
  renderer abstraction.
- `[10]` Licensing audit: GPL-2-only tree; reuse boundary table (§3 above).
- `[11]` GPL-2 ecosystem: donor cherry-pick list (P0/P1), migration
  strategy, verified-present/missing inventory.
- `[M1]` APR + sync fixes unit-verified; integration gate blocked by
  old-model runaway loops (→ #499/M4a).
- `[M2]` Capture format v3→v4 + differential gates pass on host;
  live capture is shader-state-complete but remap-truncated.
