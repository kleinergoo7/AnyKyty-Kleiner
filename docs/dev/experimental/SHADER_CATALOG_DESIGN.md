# AOT shader catalog design (workstream E, plan §3.5)

**Status:** design + offline prototype (`tools/rage-native/shader_catalog.py`,
18 stdlib tests passing). No existing pipeline/shader code modified; no
commit/push. Production integration into `core/kyty/graphics/rage_native/
shaderCatalog` is future work gated on streams B/F interfaces.

**Binding semantics (plan §0):** all FPS numbers below are
loading/presentation throughput unless explicitly *actual rendered* FPS.
This catalog targets compile stalls, not gameplay FPS by itself.

---

## 1. Evidence inspected

| Source | Finding used here |
|---|---|
| `pipeline/pipelineManifest.h`, `pipelineManifestFormat.cpp:1191,1230` | `ManifestModuleIdentity` / `ManifestPipelineIdentity` are the existing canonical identities (below). |
| `pipeline/pipelineSeed.h:9-32` | Seed contract: title/APP_VER-scoped names only; normal cache authoritative; seed consulted only when normal file absent; existing (even corrupt) normal file never silently replaced. |
| `pipeline/pipelineStoreTypes.h:20-54`, `pipelineShaderOptions.h` | `ShaderProgramKey{stage,hash,user_data_count,static_state,guest_traversal}`, `ShaderModule{id,info,specialization,spirv_words,…}`; key switches (`TableShaderKeyMarker`, `RuntimeBuffersKey`, `GenericGraphicsKey`, `RuntimeSamplersKey`, lane-pairs) appended to `static_state`. |
| `pipelineCache.h:355-385`, `pipelineState.cpp:37-39,196-198` | `GraphicsPipelineKey{stage_ids[4], rendering, vertex_input, static_params}`, hashed with XXH3-64 over the whole struct; equality is `memcmp`. |
| `pipeline/pipelineLate.h`, commit `b3e5de348e` | Bounded late-module prep: pipeline-referenced → mesh-as-compute → `.use` rank → smaller code; default cap 2048 (`KYTY_PIPELINE_LATE_PREPARE`), optional word budget (`_MB`). Root cause of the original late compiles: 752 exact stages superseded by generic forms had their guest code dropped, and 503 mesh records were filtered when native mesh was off. Result with learned seed: 0 late translations/compiles, idle at 46.2 s — but ring persisted, i.e. compiles ≠ ring fix. |
| Commit `24f47fa475`, `pipelineManifest.cpp:87,1467-1485` | Large compute (`spirv_words > 50'000`, `LargeSpirvWords`) queued on the manifest large-compute FIFO instead of a 4.9 s foreground `vkCreateComputePipelines` (`compute-sync`); dispatch skipped with exact log + `SkipLog::LostAfterLookup(Dispatch)`. Examples: `0xa2c2ef49…` (503,783 words, black-screen overlay), unserved `0xb504de5b…` (109,119 words). |
| input38 (`MODERNIZATION_PLAN.md:806-818`) | seed-base-8, 240 s: zero mirror refusals, **six late pixel-only graphics compiles**, ring at ~240 s. Those six pixels are the regression shape for the Phase-5 gate (§8). |
| `shaders.cpp:129-173,300-700` | Driver-compile audit (`KYTY_PIPELINE_COMPILE_AUDIT=1`, `eFailOnPipelineCompileRequired` probe in `CreateAuditedPipeline`); pipeline-binary files keyed by `ComputeBinaryDeviceKey` (vendor/device/driverVersion/driver_id + `pipelineCacheUUID`) and per-pipeline binary keys, validated magic/device/pipeline/count/checksum on restore. |
| `shader/recompiler/ShaderRecompiler.h:22-141` | Recompiler entry: `PrepareShaderSource → TranslateProgram → CompileProgram(…, specialization, push_data_start)`. `CompileOptions` (wave/subgroup, profile, table mode, generic/no-rt/runtime/table/plain-mip-stats switches, input info, back code) all change output and must enter the stamp (§3). |
| seed-base-8 (read-only listing, `<data-disk>/anykyty-test/phase8-20261208/pipeline-reliability/seed-base-8/`) | `GAME00000_01.002.001.kpm` 3.4 MiB (2,952 `M` module lines, 3,225 `P` pipeline lines), `.code` 115 MiB, `.use` 213 KiB / 12,881 lines, `GAME00000.bin` 97 MiB (driver cache), `.renderer.bin` 85 KiB, `…compute-v1/` 2,807 per-compute `.bin`, `….linked-v1/` 283 linked `.bin`. Total ≈673 MiB. Private cache: never commit. |

Existing schedulers reused, not reinvented: `compileScheduling.h`
(`PlanCompileWorkers`: 1–16 workers, 512 MiB/worker memory bound,
`CompileTracker` dedupe/cancel/metrics), `foregroundCompile.h` (bounded
foreground offload with abandon-on-shutdown), manifest workers +
`manifestStartup.h` admission.

---

## 2. Catalog key: guest hash + variant + pipeline state

Three nested keys. A row is *usable* only when all three match the current
run; matching only the guest hash is a known defect class (generic-form
serving and late exact specialization came from conflating these).

### 2.1 Module key (one shader stage variant)
Mirrors `ManifestModuleIdentity(module, static_state)` exactly in field
selection (`pipelineManifestFormat.cpp:1195-1206`):

```
stage, ProgramHash = (back_hash==0 ? code_hash : XXH3(code_hash,back_hash)),
user_data_count, push_data_cursor, ResourceSpecialization,
modes(runtime_buffers|runtime_samplers<<1|generic_graphics<<2) if !=0,
static_state (BuildStageStaticKey + RT key + key switches),
XXH3(function_code) if linked function code present
```

Note `ProgramHash()` (`pipelineProgramHash.cpp:7-13`) hashes the two
64-bit code hashes, not the code bytes; the `.code` store is keyed by the
same hashes (guest code bytes are content-addressed upstream).

### 2.2 Pipeline key (one graphics pipeline assembly)
Mirrors `ManifestPipelineIdentity` (`:1230-1240`): stage **indices**
(not module ids) + `plain_pixel`, then `GraphicsPipelineKey` verbatim with
`stage_ids` zeroed (rendering formats, vertex-input bindings/attributes,
`PipelineStaticParameters`), plus `"prlib"` marker for
pre-rasterization-library forms. Float modes are recorded per stage
(`ManifestFloatModes`, `ReadManifestFloatModes`) and must be part of the
row: same stage ids + same key with different float modes is a different
pipeline. In the current code float modes travel alongside the key
(`Pipeline::float_modes` + generation); the catalog must not drop them.

### 2.3 Catalog key (the §3.5 key)
```
catalog_key = H( scope, module_key, pipeline_key )
```
with `pipeline_key = ∅` for module-only/discovery rows (compute modules
have no graphics pipeline assembly; their "pipeline state" is the compute
input info inside `static_state` + specialization). Scope is
`title_id + APP_VER` stem (e.g. `GAME00000_01.002.001`) — enforced by
`ManifestSeedNameAllowed`; a row from another APP_VER is rejected, never
merged (existing contract, keep).

Prototype (`shader_catalog.py`): same field selection, canonical JSON +
SHA-256 domain-separated digest. **Digests are not wire-compatible with
the C++ XXH3 identities** (prototype has no xxhash dependency and must not
feed `PipelineCache`); production must call the existing C++ identity
functions and store their 64-bit results. Changing `static_state`
serialization in C++ therefore invalidates by construction — desired.

Additional stamp fields folded into usability, **not** into identity
(they invalidate saved binaries, they do not create new guest variants):
device digest (vendor/device/driverVersion/driver_id/pipelineCacheUUID +
feature flags — same inputs as `ComputeBinaryDeviceKey`), compiler stamp
(`CompileOptions`-equivalent: profile, wave/subgroup sizes, table/generic/
runtime/plain switches, RT mode, sampler limit), catalog format version.

### 2.4 Row contents (prototype `CatalogEntry`)
Scope, stage, guest/back hash, variant blob, pipeline-state blob, user-data
count, push cursor, float modes, plain/library flags, device digest,
compiler stamp, `spirv_words`, `code_words`, source, optional pass id,
`referenced_by_pipeline`, `mesh_as_compute`, `.use` rank, binary reference
(relative path + size + checksum, owned by normal cache), lifecycle state
(`discovered→queued→translated→compiled→binary_saved→verified`, or
`failed`/`stale` with reason). Binary blobs themselves stay in the normal
cache / driver cache / compute-v1 / linked-v1 stores — the catalog is an
index + schedule + coverage ledger, not a second blob store.

---

## 3. Discovery sources (in priority order)

1. **Manifests (primary, already built).** Shipped/recorded `.kpm`
   modules+pipelines, `.code` guest-code store, `.use` rank order.
   Loaded via `AddManifestRecords`/`MergeLoadedManifest`; seed selection
   `KYTY_PIPELINE_MANIFEST_SEED` with `ManifestSeedNameAllowed` scoping;
   variants `.shared.kpm`/`.compute.kpm`/`.graphics.kpm` merged with
   identity dedupe. This is the seed-base-8 shape (§1) and already reaches
   0-late on the learned-seed run when paired with late-module prep.
2. **Recording captures.** `Config::PipelineManifestRecord()` sessions
   record exact modules/pipelines actually created (incl. exact
   specializations that startup generic forms supersede — the `b3e5`
   lesson: the catalog must record the *exact* variant a pass will demand,
   not only the generic form that served startup). Recording writes the
   normal manifest; promotion to a shipped seed is an explicit offline
   step (§5).
3. **Known pass shaders (streams B/C).** AGC-tap pass inventory and
   RAGE-level identified passes add `pass_id` + expected module/pipeline
   sets *before first execution*. Until a pass signature is proven
   (plan §3.1 decision rule), its rows stay `source=capture|manifest`
   with `pass_id=""` — the catalog must not invent coverage.
4. **Runtime-learned (normal cache only).** First-use creations append to
   the normal manifest/driver/compute/linked stores and are reported as
   *late events* against the gate (§8), then become catalogued for the
   next run. This closes the loop that produced seed-base-6→7→8.
5. **Offline inventory.** `WriteShaderInventory` (exhaustive `.kpm` scan,
   packaged-manifest accounting) and `tools/graphics-precache/` style
   analysis can pre-populate rows from assets without running the title.
   Lower trust than (1)–(3): rows start `discovered`, never `verified`.

Dedupe/conflict rule (prototype `Catalog.add`): same catalog key +
identical payload = dedupe; same key + different payload = hard conflict
(logged, both kept out of scheduling until resolved). Silent overwrite is
how wrong-variant binaries get reused.

---

## 4. AOT compile scheduling — zero late compiles for covered passes

Two phases, mirroring what already works (startup manifest + bounded
late-module prep), generalized from "modules the manifest happens to
know" to "rows the catalog has verified for a pass":

**Phase A — catalog load & filter (before first present).**
Load normal-cache rows first, then seed rows (read-only, §5). Drop rows
failing scope/device/stamp validation → mark `stale` with reason (§5).
Build pipeline→module dependency edges. Any pipeline row whose module
rows are missing/invalid is *uncovered* — reported up front, not
discovered at first draw (this is the input38 failure mode: six pixel
variants existed as binaries in seed-base-8's family but arrived late).

**Phase B — bounded background preparation.**
Queue in the existing manifest/compile workers (never the render thread):

1. Pipeline-referenced exact graphics modules (all stages of verified
   pipeline rows), then mesh-as-compute modules (native mesh off still
   runs them as compute — `Hold::Late` lesson), then `.use` rank, then
   smaller code — i.e. `SelectLateModules` order, which the prototype's
   `schedule_aot` reproduces.
2. Translate via `PrepareShaderSource/TranslateProgram/CompileProgram`
   with the catalogued specialization; create pipelines through the
   driver cache with lookup-first semantics (the
   `eFailOnPipelineCompileRequired` probe): a *lookup* hit is the
   success path; `compile_required` during Phase B is counted as an
   AOT compile, during gameplay as a **late compile**.
3. Save binaries to the **normal** cache (driver cache, compute-v1,
   linked-v1, shader store) and flip rows to `binary_saved→verified`
   only after restore-without-compile is proven (audit probe succeeds).
4. Retain guest code for superseded exact modules while any catalogued
   pipeline references them (`retain_superseded_code`, `b3e5de348e`);
   dropping code early is what forced render-thread retranslation.

Budgets: reuse `LatePrepareLimit` defaults (2048 modules, env
`KYTY_PIPELINE_LATE_PREPARE[_MB]`), `PlanCompileWorkers` memory bound,
and `CompileTracker` queue limits. Over-budget rows stay `discovered`
and are listed in the startup report — never silently dropped, never
compiled on the render thread to "catch up".

**Late-compile definition (for the gate):** any translation, graphics
compile, or compute compile whose first execution is triggered by a draw/
dispatch of a *covered* pass after Phase B (equivalently: after first
present, when the row was catalogued for that pass). Compiles during
Phase B and during the startup manifest window are not late. The
descriptor-stage mismatch (`descriptors.cpp:5581`) and the ring are
**not** catalog problems and are not hidden by this definition — a
covered pass that aborts on stage mismatch fails its own gate (stream D/F).

---

## 5. Binary persistence & invalidation

**Authority (existing contract, unchanged):**
- Normal cache (per-title pipeline cache dir: driver `.bin`, renderer
  store, `.kpm`/`.code`/`.use`, `compute-v1/`, `linked-v1/`) is
  authoritative and is the only thing written at runtime.
- Seed (directory of `.kpm`, `.bin`, `compute-v1/`, `linked-v1/` copied
  from a learned run) is read-only: `SelectBinarySeedPath` returns the
  normal path whenever the normal file exists — even if corrupt — and
  the seed path only when normal is absent (`pipelineSeed.h:24-32`).
  A corrupt normal file must surface as corrupt (recompile into normal),
  never be silently masked by the seed. Seed promotion (normal → seed
  snapshot) is an offline, explicit, versioned act (seed-base-7→8 was
  exactly this, incl. merging the six new pixel binaries).

**Validation on use** (all must pass, else treat as miss → Phase B queue):
scope title/APP_VER; module + pipeline identity match; device digest
match (magic/device/pipeline/count/checksum as in
`RestorePipelineBinary`, `shaders.cpp`); compiler stamp match; binary
size/checksum; lookup-only creation succeeds
(`eFailOnPipelineCompileRequired` probe returns success).

**Invalidation triggers** (row → `stale`, binary ignored, recompile in
Phase B into normal cache): catalog/store format version bump;
recompiler or SPIR-V profile change; subgroup/wave size change; device/
vendor/driver change (incl. `pipelineCacheUUID`); feature-flag change
(mesh, RT, table mode, generic-graphics, runtime descriptors — all are
already key switches, so they usually create a *new* variant row rather
than invalidating the old one); float-mode recording change; title
APP_VER change (scope mismatch, row rejected outright).

**Retention:** normal driver-cache save policy (budget/rotation,
`KYTY_PIPELINE_CACHE_*`) stays as-is; the catalog only *references*
binaries, so eviction must flip rows back to `compiled`/`discovered`
rather than leaving dangling `verified` claims. Prototype persistence:
JSONL rows + header line with format/count/SHA-256; any corruption,
count mismatch, or key mismatch fails the whole load (fail-closed,
mirroring "corrupt normal stays authoritative" — fall back to no catalog,
not to a half catalog).

---

## 6. Large-compute FIFO policy

Adopts `24f47fa475` verbatim as catalog policy:

- Threshold: `spirv_words > 50'000` (`LargeSpirvWords`) ⇒ large.
- Large compute never compiles on the render/foreground thread. A demand
  for a missing large compute enqueues it on the separate FIFO
  (`state.large_compute`, deduped via `large_compute_running` /
  claimed/pending sets), logs the exact reason
  (`[kyty-demand] … queued in the manifest; this dispatch is skipped…`),
  records `SkipLog::LostAfterLookup(Dispatch)`, and the dispatch is
  **skipped for that frame** — never fabricated, never replaced with a
  dummy dispatch.
- Worker scheduling within the FIFO: demanded jobs first
  (`NextWantedJob`), else strict FIFO (`front()`/`pop_front()`) — the
  prototype keeps discovery order for the non-demanded tail. Workers may
  only take large jobs when `allow_large || (startup && !Playing)` or
  during `Playing` admission windows (`pipelineManifest.cpp:4675-4746`),
  so background large compiles cannot starve foreground translations.
- Small compute (≤50k words) keeps the existing few-ms foreground path;
  it is still counted by the gate if it is *late* for a covered pass.
- Catalogued large compute changes the timing only: Phase B enqueues
  these rows on the FIFO at startup (they are excluded from the graphics
  late-prepare queue — preparing an exact compute stage there would
  create its pipeline eagerly and large ones take seconds each,
  `b3e5de348e` comment), so by first use they are `binary_saved` and
  restore by lookup. The `0xa2c2ef49…` case (503,783 words, no recipe,
  no authoritative binary) is the canonical uncovered-row report: the
  catalog must list it at startup, not discover it as a black screen.

---

## 7. Prototype (`tools/rage-native/`)

`shader_catalog.py` (stdlib only): canonical catalog/module/pipeline keys,
entry validation, dedupe+conflict, invalidation classification, AOT
scheduling (graphics order + large-compute FIFO split + word budget), gate
evaluation, checksum-guarded JSONL persistence.
`test_shader_catalog.py`: 18 tests — key stability/sensitivity (variant,
back-hash, pipeline-state), dedupe/conflict, covered-state semantics,
persistence round-trip + corruption, invalidation (device/stamp/scope),
scheduling order and FIFO split, and gate shapes for the six-late-pixel
(input38) and foreground-large-compute (4.9 s stall) regressions.

Run: `cd tools/rage-native && python3 -m unittest test_shader_catalog -v`
(18/18 OK, verified). This is a format/scheduling prototype only — it does
not read seed-base-8, call the recompiler, or talk to Vulkan.

---

## 8. Measurable gates

| Gate | Measurement | Pass condition |
|---|---|---|
| G-E1 key correctness | Unit tests (prototype + future C++ identity parity tests vs `ManifestModuleIdentity`/`GraphicsPipelineKeyHash`) | Variant/back-hash/pipeline-state changes change exactly the intended key; scope/device/stamp changes invalidate |
| G-E2 discovery coverage | Startup catalog report: catalogued modules/pipelines vs manifest inventory (seed-base-8 scale: 2,952 M / 3,225 P rows, 2,807 compute + 283 linked binaries) | 100% of *covered-pass* rows `verified` before first present; uncovered rows listed by hash+stage+pass |
| G-E3 zero late (Phase 2/5) | `KYTY_PIPELINE_COMPILE_AUDIT=1` + frame profile over seeded 180 s run: late translations, late graphics compiles, late compute compiles, foreground large compiles — counted per covered pass | **All zero** for covered passes; any uncovered pass named explicitly (not counted as pass). input38 shape (six late pixel compiles) must fail this gate |
| G-E4 large-compute | Foreground `vkCreateComputePipelines` time; `[kyty-demand]` queue logs; `compute-sync` overlay waits | 0 foreground large compiles; every skipped dispatch has exact logged reason + `LostAfterLookup`; FIFO drains in background, next dispatch restores by lookup |
| G-E5 persistence | Cold run (empty normal cache + seed) vs warm run; corrupt-normal-file run | Cold seeded run reaches G-E3 with 0 late after Phase B; corrupt normal stays authoritative (error surfaced, no silent seed substitution — `SelectBinarySeedPath` contract test) |
| G-E6 startup cost | Wall time to catalog idle (cf. `b3e5` learned-seed idle at 46.2 s, 2,952 modules) | Reported cold/warm separately; no regression vs manifest-only baseline at equal coverage |
| G-E7 no correctness/I/O regression | Pixel comparison vs reference (plan Phase 2: SSIM ≥0.99, max channel diff ≤2) on covered passes; fallback unchanged when catalog disabled | Catalog on/off pixel-identical (reductions off); disabling catalog reproduces current behavior |

Explicit non-gates: this workstream does not claim to fix the ~240 s ring,
the descriptor stage mismatch, the stale count-image source, or gameplay
FPS. G-E3 passing with a ring is a *successful* E result and a failed
Phase-6 gate — report both numbers, per plan §7.

---

## 9. Risks & open questions for integration (stream owners)

1. **Exact-vs-generic serving:** startup may serve a generic form while a
   covered pass later demands the exact variant. Catalog rows must prefer
   exact variants for covered passes and say so explicitly (stream F/D to
   confirm the serving decision belongs to catalog or to `PipelineCache`).
2. **Float modes** ride outside `GraphicsPipelineKey` today; if they drift
   from the key in production C++, catalog and cache will disagree. Needs
   a parity test (G-E1).
3. **Library pipelines** (`prlib`, `GraphicsLibraryLayoutKey` parts) split
   one pipeline into raster/fragment pieces; catalog rows need part-level
   keys or must exclude library forms from G-E3 until handled.
4. **Linked/table modules** (`linked-v1/`, table-mode marker, lane-pairs
   key) change identity across equivalent-looking rows; verify
   `function_code` digest is in the production module key for every path
   that can set it.
5. **Pass coverage** depends on streams B/C pass inventory confidence;
   until then "covered" = manifest-recorded pipelines, and G-E3 scope must
   be stated as such in every report.
6. **Rust candidate** (plan §6): catalog index/discovery is listed as
   Rust-evaluable; decision requires measured benefit vs this Python/C++
   baseline — record in `RUST_EVALUATION.md`, do not pre-commit.
