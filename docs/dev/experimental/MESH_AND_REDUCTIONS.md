# Mesh/task fallback + reversible reductions (Workstream G)

**Status:** research/design only. No runtime code changed by this document.
**Scope:** `docs/dev/NATIVE_BACKEND_BACKEND_PLAN.md` §3.6–3.7, Phase 6 gate.
**Baseline inspected:** branch `experimental/native-backend-backend` at
`e79ca78584` (frozen reference `559b861423`).

Sections 1–2 describe what exists today, with file:line evidence.
Sections 3–5 are the proposed native-backend design. Anything proposed is
labelled as such; nothing below claims it is implemented.

---

## 1. Mesh-as-compute as it exists today

### 1.1 When it is selected

Fallback is a *device-capability* decision, made once at device creation and
then re-derived per pipeline/draw:

- `graphics.mesh_shader_enabled = mesh.meshShader && mesh.taskShader`
  (`core/kyty/graphics/presentation/window/vulkanWindow.cpp:725`), i.e. both
  `VK_EXT_mesh_shader` feature bits; if either is missing the mesh properties
  struct is unlinked (`vulkanWindow.cpp:735-737`) and the feature struct is
  unlinked at device creation (`vulkanWindow.cpp:989`). Limits are logged
  when enabled (`vulkanWindow.cpp:798-804`).
- Per pipeline: `mesh_as_compute = mesh && !graphics.mesh_shader_enabled`
  (`shaders.cpp:1250`, `GraphicsPipelineState`).
- Per draw: `mesh_as_compute = mesh_active && !mesh_shader_enabled`
  (`renderDraw.cpp:2808-2809`).

The guest mesh program is compiled as GLCompute
(`.mesh_as_compute = !graphics.mesh_shader_enabled`,
`pipelineShaderModule.cpp:154`). The program's IR stage remains
`ShaderType::Mesh` — this fact is the root of the §3 precondition.

### 1.2 Pipeline construction (`PrepareMeshFallback`)

`shaders.cpp:1670-1726` (`PrepareMeshFallback`, called only from
`CreatePipelineInternal`, `shaders.cpp:1735-1752`):

1. Acquires the guest mesh module via `ShaderModuleUse` (a spilled/released
   module has only a stored SPIR-V blob, so the raw handle may be null;
   `shaders.cpp:1676-1681`).
2. Creates `pipeline.mesh_compute_pipeline` as a compute pipeline from that
   module, with `VkPipelineShaderStageRequiredSubgroupSizeCreateInfo` when
   `compute_subgroup_size_control_enabled` and the wave size is within
   [min,max] subgroup size (`shaders.cpp:1686-1692`).
3. Emits a generated readback vertex shader from the mesh outputs
   (`EmitMeshReadbackVertex(outputs, negative_one_to_one)`). If that output
   set is unsupported the SPIR-V is empty: the compute pipeline is destroyed
   and the draw will be skipped, with a log line (`shaders.cpp:1704-1712`).
4. Derives the readback graphics key: vertex input cleared, primitive
   restart off, topology from corner count (1=point, 2=line, else triangle)
   (`shaders.cpp:1716-1724`). The caller then builds the readback graphics
   pipeline and destroys the temporary readback module
   (`shaders.cpp:1740-1751`).

Routing restriction (load-bearing): the whole-pipeline and graphics-pipeline
library paths would build an invalid mesh pipeline from the GLCompute
module, so mesh-as-compute is explicitly excluded there
(`shaders.cpp:1736-1738` comment; `pipelineCache.cpp:6446-6449`,
`6487-6491`). Native backend must preserve this rule as an admission check
(see §3.5).

### 1.3 Record layout (`core/kyty/graphics/shader/meshFallback.h`)

One compute workgroup per (mesh group, instance row). Lane 0 writes a record
block plus a 16-byte `VkDrawIndirectCommand`; records are linearized
`instance * groups + group`, and that linear index is the command's
`firstInstance`, so `gl_InstanceIndex` in the readback VS selects the block
while the guest still sees `firstInstance + workgroup.y`
(`meshFallback.h:4-16`, `RecordIndex` at `meshFallback.h:81-84`).

- Header: 16 words; counts at `WVertexCount/WPrimitiveCount`, strides/bases,
  `WDraw*` words 10–13 carrying the indirect command, `WClamped` flag at
  word 14 (`meshFallback.h:26-47`).
- Host control prefix: 8 words before the blocks in the same stream-arena
  allocation — group/instance counts, layer window, viewport counts
  (`meshFallback.h:53-65`).
- Record-buffer device address is pushed in a second, non-overlapping push
  range: `RecordPushOffset=128`, `RecordPushSize=8` (`meshFallback.h:107-109`).
- `MakeLayout` bounds-checks in 64-bit and returns `block_words==0` (reject)
  on overflow rather than saturating (`meshFallback.h:125-156`).

### 1.4 Draw execution (`renderDraw.cpp`, `mesh_as_compute` block)

Admission/preflight, all before anything is recorded (`renderDraw.cpp:3320-3346`):

- `dispatch_fits`: groups ≤ `maxComputeWorkGroupCount[0]`, instances ≤
  `[1]`, total ≤ product of x·y·z limits, total ≤ `UINT32_MAX`.
- `bytes_fit`: `record_bytes` per record must not overflow 64-bit when
  multiplied by the record count (plus control prefix).
- `ready = !mesh_task && dispatch_fits && bytes_fit &&
  mesh_compute_pipeline && pipeline && mesh_groups != 0 && block_words != 0`.
  Task-shader payload emulation is *not* available in the fallback
  (`meshFallback.h:14-16`); a not-ready draw is skipped with a once-only log,
  never fabricated.
- Capacity risk (guest-declared `primitives_per_group`/`vertices_per_group`
  exceeding the record layout) is warned once; the writer clamps and flags
  `WClamped` (`renderDraw.cpp:3350-3358`, header word 14).

Recording sequence (`renderDraw.cpp:3370-3562`):

1. Allocate the record region from the Stream utility ring with a
   **non-waiting** map (256-byte alignment). On failure the draw is skipped —
   deliberately no submit mid-record (`renderDraw.cpp:3374-3377`).
2. Write the control prefix, `Commit()`, compute the record device address.
3. `EndRendering()`, `CommitBindings(eCompute, …)`, push mesh draw dwords
   and the record address (`RecordPushOffset`) to eCompute, bind the compute
   pipeline, `dispatch(mesh_groups, instance_count, 1)`.
4. **Barrier:** global memory barrier, `eComputeShader → eVertexShader |
   eDrawIndirect`, src `ShaderWrite`, dst `ShaderRead |
   IndirectCommandRead` (`renderDraw.cpp:3483-3490`).
5. `BeginRendering()`, bind the readback graphics pipeline, push the record
   address to eVertex, then `drawIndirect` over the per-record commands,
   **chunked by `max(1, maxDrawIndirectCount)` per call**
   (`renderDraw.cpp:3508-3514`). If the indirect args layout were unusable,
   a defensive capacity-draw fallback is used instead
   (`renderDraw.cpp:3526-3528`) — the readback VS still discards vertices
   beyond the writer's actual counts/cull flags.

Note what is *not* bounded today: the dispatch itself is not chunked. A draw
whose groups/instances exceed compute workgroup limits is skipped, not
split. Workgroup-limit expiry on the native-mesh path aborts
(`renderDraw.cpp:2838-2842`); on the fallback path it skips with a log.

### 1.5 Native (real mesh shader) path, for contrast

`drawMeshTasksEXT` with instance rows split by `MeshDrawSplit::RowsPerDraw`
against `maxMeshWorkGroupCount[0/1]` and `maxMeshWorkGroupTotalCount`
(`renderDraw.cpp:3581-3590`), layer windows split across pipelines when
`render_layers > maxMeshOutputLayers` (`renderDraw.cpp:2891-2912`,
`3255-3301`). AMD-specific LDS padding for mesh pipelines is Windows-only
and gated on vendor/device/driver checks
(`vulkanWindow.cpp:744-746`, `QueryMeshLdsWgpPadDwords` in `shaders.cpp:979`).
None of this may be assumed cross-vendor (plan §2).

---

## 2. The `descriptors.cpp:5581` precondition (blocking)

### 2.1 What the check is

```cpp
// descriptors.cpp:5580-5589 (CommitBindings)
const bool mesh_as_compute = program.stage == ShaderType::Mesh && pipeline.mesh_record_push;
if (!mesh_as_compute && !(pipeline.push_stages & NativeShaderStage(program.stage))) {
    EXIT("descriptor stage mismatch: …");
}
```

`NativeShaderStage` maps guest stages to Vulkan stages
(`pipelineState.cpp:41-53`): Mesh→`eMeshEXT`, Compute→`eCompute`,
Vertex/Local→`eVertex`, Pixel→`eFragment`, HS/DS→tessellation stages.
The diagnostic (commit `2fc9987930`) prints stage, shader hash,
`push_stages`, `mesh_record_push`, bind point, layout and mesh-compute
pipeline pointers. Root cause is unresolved (plan §1, §8 item 2).

### 2.2 Why mesh-as-compute is exposed to it

For a fallback pipeline **two** Vulkan pipelines share one layout:
the GLCompute pipeline runs the guest Mesh program, and the readback
graphics pipeline runs a generated Vertex shader. But the prepared binding
that reaches `CommitBindings` still carries guest stage `Mesh`. The
exemption therefore depends entirely on `pipeline.mesh_record_push`.

`push_stages` and `mesh_record_push` are set in several places, and they
must agree:

| Route | Sets `mesh_record_push` | Sets `push_stages` |
|---|---|---|
| `GraphicsLayoutBindings::Apply` (whole) | `= mesh_as_compute` (`shaders.cpp:1194`) | per-stage flags; mesh→`eCompute`, plus `eCompute\|eVertex` (`shaders.cpp:1179-1189`) |
| `GraphicsLayoutBindings::Apply` (split sets) | same (`shaders.cpp:1194`) | `GraphicsPushStages` + `eCompute\|eVertex` if mesh-as-compute (`shaders.cpp:1203-1206`); `GraphicsPushStages` includes `eMeshEXT\|eTaskEXT` **only if** `mesh_shader_enabled` (`shaders.cpp:1103-1105`) |
| `CreateLayouts` | (reads it) | adds `eCompute\|eVertex` if set (`shaders.cpp:925-930`) |
| `CreateSplitPipelineLayout` | (reads it) | same (`shaders.cpp:1138-1140`) |
| `CreateComputePipeline` | `= false` (`shaders.cpp:2142`) | `= eCompute` (`shaders.cpp:2141`) |
| `CreateGraphicsLibraryLayout`/`ApplyLibrary` | **not set** (`shaders.cpp:1217-1232`) | `GraphicsPushStages` (`shaders.cpp:1219`) |
| Non-`ANYPS5_KYTY` internal path | never (aborts on mesh instead, `shaders.cpp:1864`) | per-stage incl. `eMeshEXT` (`shaders.cpp:2010-2022`) |

### 2.3 Candidate root causes (hypotheses to disprove, not conclusions)

The diagnostic distinguishes these; the plan (§3.6) requires root-causing
stage vs. `push_stages` vs. `mesh_record_push` before relying on the path.

- **H1 — flag not stamped on the route that built the pipeline.**
  `ApplyLibrary` never sets `mesh_record_push`, and
  `LinkReadyGraphicsPipeline` (`pipelineCache.cpp:6564-6600`) calls
  `CreateGraphicsPipelineLayout` (which does set it) but then links via
  pipeline libraries whose part layouts were built through
  `CreateGraphicsLibraryLayout` without the mesh flag. `CreateGraphicsPipelineNow`
  and `CreateGraphicsPipelineFast` explicitly reject mesh-as-compute
  (`pipelineCache.cpp:6446-6449`, `6487-6491`); `LinkReadyGraphicsPipeline`
  has no equivalent check visible at its entry.
- **H2 — Mesh program committed against a pure compute pipeline.**
  `CreateComputePipeline` sets `push_stages=eCompute`,
  `mesh_record_push=false`. A Mesh-stage prepared binding
  (`NativeShaderStage(Mesh)=eMeshEXT`) against that pipeline trips the
  check exactly, since `eMeshEXT ∉ {eCompute}` and the exemption is false.
  Any route that treats the GLCompute-compiled mesh module as an ordinary
  compute module (manifest/warmup/probe routes) is suspect.
- **H3 — split-set layout built before the flag was known.**
  `CreateSplitPipelineLayout`/`CreateLayouts` extend the push range only
  when `mesh_record_push` is already set; a layout built first and stamped
  later keeps a push range without `eCompute`, and `CommitBindings` then
  pushes guest data with `pipeline.push_stages` (`descriptors.cpp:5637`)
  into a range the compute stage cannot see (mesh-as-compute would read
  zeroed push data — the exact failure the comment at `shaders.cpp:928-930`
  warns about).
- **H4 — pipeline reuse/template mismatch.**
  A cached/template pipeline whose `push_stages` was computed for a
  different stage set is committed with prepared bindings for another
  stage set. The diagnostic's layout pointer + bind point discriminate
  this from H1–H3.

### 2.4 Exact precondition for native reliance (gate, §6)

No native pass may rely on mesh-as-compute until **all** of the following
hold, demonstrated on a captured reproducer from the diagnostic:

1. The specific mismatch instance is captured (stage, hash, `push_stages`,
   `mesh_record_push`, bind point, layout, `mesh_compute_pipeline` all
   printed) and classified into H1–H4 or a new named cause.
2. There is a **single producer of truth**: `mesh_as_compute` is derived
   once from (stage set, `mesh_shader_enabled`) at pipeline admission and
   stamps `mesh_record_push`, descriptor stage flags (`eCompute` for the
   Mesh program's bindings, `shaders.cpp:1179-1181`), and `push_stages`
   atomically in *every* creation route — whole, split, library/link,
   compute, warmup/manifest, and restored-from-cache. Routes that cannot
   honour the fallback (whole/library link for a GLCompute module) must
   reject at admission, as `CreateGraphicsPipelineNow/Fast` already do.
3. A **creation-time** validation replaces reliance on the commit-time
   `EXIT`: for every stage in the pipeline key,
   `NativeShaderStage(stage) ∈ push_stages`, **or** the single documented
   exemption (stage==Mesh ∧ `mesh_record_push` ∧ bind point==Compute ∧
   `mesh_compute_pipeline != nullptr`). Failure is an admission rejection
   with the same diagnostic fields, not a mid-frame abort.
4. The push range size covers `RecordPushOffset + RecordPushSize` whenever
   `mesh_record_push` is set (`shaders.cpp:931-935`), verified at layout
   creation.
5. Zero `5581` hits in the seeded reference run used for Phase 6 (§6),
   with the diagnostic still compiled in as a canary.

Until then, mesh-as-compute in the native backend is **design only**;
covered passes must use native mesh shaders (when detected) or fall back to
the frozen renderer at a pass boundary (plan §3.1 decision rule).

---

## 3. Mesh fallback design for the native backend

Design rules below reuse §1 mechanics; changes are marked **[new]**.

### 3.1 Feature detection (per device, cached in template key)

Native mesh is usable only if **all** hold at device creation:

- `VK_EXT_mesh_shader` present and `meshShader && taskShader` both true
  (today: `vulkanWindow.cpp:725`). Task-only or mesh-only support ⇒ fallback.
- Mesh properties sane: `maxMeshWorkGroupCount[*]`, `maxMeshWorkGroupTotalCount`,
  `maxMeshOutputVertices/Primitives/Layers`, `maxMeshSharedMemorySize` all
  non-zero (`vulkanWindow.cpp:799-803` logs a subset). Zero ⇒ fallback.
- The vendor quirks that exist today stay behind detection, never assumed:
  AMD LDS padding requires `VK_AMD_shader_info` + Windows + specific
  vendor/device/driver match (`vulkanWindow.cpp:744-746`); a missing
  statistics query is only tolerated when explicitly allowed
  (`shaders.cpp:982-987`).
- Indirect prerequisites for the fallback readback path:
  `multiDrawIndirect`, `drawIndirectFirstInstance`, and (for counted
  indirect) `drawIndirectCount` — today folded into
  `indirect_draws_enabled` (`vulkanWindow.cpp:858-863`). **[new]** If
  `drawIndirectCount` is absent, the fallback must still work via the
  plain chunked `drawIndirect` loop (§3.3); never assume count-indirect.
- Detection result + limits are part of the command-template key (plan §3.4:
  device/driver/feature set). A driver or device change invalidates
  mesh templates.

If detection fails ⇒ mesh-as-compute (§3.2–3.4) or frozen-renderer fallback
at the pass boundary. No RADV-only assumptions (plan §2).

### 3.2 Admission (per pass, before recording)

A mesh pass is admitted to the fallback only if:

- §2.4 precondition satisfied (whole gate);
- `!mesh_task`: task-payload emulation is unavailable in the fallback
  (today's `ready` check, `renderDraw.cpp:3335`, and header note
  `meshFallback.h:15-16`). **[new]** Task passes on a mesh-capable device
  use native mesh; on a fallback-only device they fall back to the frozen
  renderer at the pass boundary — do not skip-and-log as a success path;
- readback VS emitted successfully (non-empty SPIR-V, cf.
  `shaders.cpp:1704-1712`);
- record layout valid (`block_words != 0`, `MakeLayout`,
  `meshFallback.h:125-156`) and guest-declared capacities
  (`mesh.primitives_per_group`, `mesh.vertices_per_group`) ≤ layout
  capacities. **[new]** Today excess capacity clamps + flags `WClamped`
  (`renderDraw.cpp:3350-3358`); in the native backend a clamped record is
  a **validation failure vs reference** (§4 applies analogously), so
  admission requires declared ≤ allocated, or the pass is not covered;
- record bytes for the whole dispatch fit the record arena (§3.3) —
  preflighted in 64-bit before any recording, as today
  (`renderDraw.cpp:3322-3334`).

### 3.3 Bounded indirect dispatch **[new chunking]**

Today the dispatch is a single `dispatch(groups, instances, 1)` and
oversize draws are skipped (§1.4). Native design chunks **both** dispatch
and readback so no draw is ever skipped for size:

- Chunk bounds per chunk: `groups_chunk ≤ maxComputeWorkGroupCount[0]`,
  `instances_chunk ≤ maxComputeWorkGroupCount[1]`, product ≤ total limit,
  and `chunk_records × block_bytes + control ≤ arena_capacity_free`.
  Effective bound is the **minimum** of device limits and arena capacity —
  arena exhaustion splits further rather than failing.
- Each chunk gets its own arena subrange (control prefix + records) and its
  own `first_group`/`first_instance` offsets in the mesh draw push dwords
  (the existing `PushData::MeshDrawDwordCount` words, today used for
  `first_instance` at `renderDraw.cpp:3396-3399`). Record linearization
  (`meshFallback.h:81-84`) is per chunk; the readback `firstInstance` is
  the per-chunk linear index.
- Readback: `drawIndirect` per chunk, chunked again by
  `max(1, maxDrawIndirectCount)` exactly as today
  (`renderDraw.cpp:3508-3514`). The count argument is the chunk's record
  count — never a guest-supplied unbounded count, and never
  `drawIndirectCount` from a guest buffer without the §3.2 preflight
  (stale count-image provenance `0xffff0000` is plan §8 item 3; the
  producer-range validation that mitigated the ring stays).
- No unbounded count loops on covered passes (plan §3.6): loop trip counts
  are `ceil(groups/bound)` etc., computed host-side from validated inputs.

### 3.4 Record buffers and barriers

Record buffer ownership moves from the stream ring to the
`ResourceBroker` (plan §3.3) as a native-owned arena:

- Broker-owned ring/arena with generation IDs; one subrange per chunk
  (§3.3), 256-byte alignment (today's map alignment,
  `renderDraw.cpp:3374`), control prefix + records in one allocation
  (today's layout, `meshFallback.h:49-65`).
- **[new]** Allocation is preflighted for the **whole pass** before the
  first chunk is recorded. Today a non-waiting map failure mid-pass skips
  one draw (`renderDraw.cpp:3375-3377`) — safe there because nothing was
  submitted; in the native backend a mid-pass failure must not leave a
  half-recorded pass: either the preflight reserves all chunks, or the
  pass is abandoned before recording and handed to the frozen renderer.
- Control prefix is host-written; the broker records a host-write →
  `eComputeShader` read dependency for the subrange (today this relies on
  mapped-stream coherence + `Commit()`, `renderDraw.cpp:3390-3391`).
- Compute→readback barrier: scope today's global barrier
  (`eComputeShader → eVertexShader|eDrawIndirect`, `ShaderWrite →
  ShaderRead|IndirectCommandRead`, `renderDraw.cpp:3483-3490`) to a
  **buffer barrier over the chunk's record subrange**
  (offset = control end, size = chunk records × block bytes), covering
  both the vertex records and the embedded indirect commands
  (header words 10–13, `meshFallback.h:39-47`). **[new]** Buffer-scoped
  barriers are cheaper and make the dependency auditable; the global
  barrier is acceptable only as a transitional step.
- **[new]** After the readback draws consume a subrange, a barrier
  `eDrawIndirect|eVertexShader → eComputeShader` (or arena generation
  fence) must precede reuse of that subrange by a later dispatch —
  required once the arena wraps within a frame; today's stream ring
  handles this implicitly per tick.
- The `WClamped` probe/download diagnostic (`renderDraw.cpp:3414-3459`)
  stays out of the native hot path; capacity is an admission property
  (§3.2), and `WClamped` is checked only in validation captures.

### 3.5 Pipeline/template integration

- Mesh-as-compute pipelines are admitted **only** via the internal
  readback route (today: `CreatePipelineInternal` +
  `PrepareMeshFallback`; whole/library paths reject,
  `pipelineCache.cpp:6446-6449`, `6487-6491`). **[new]** Close the
  `LinkReadyGraphicsPipeline` gap (§2.3 H1) with the same rejection.
- Template key additionally includes: record layout (vertex/primitive
  words, corners, block words — cf. the breadcrumb layout hash,
  `renderDraw.cpp:3362-3368`), `mesh_record_push`, push-range size, and
  the §3.1 feature/limit set.
- Per §2.4(2): one admission-time derivation stamps `mesh_record_push`,
  stage flags and `push_stages`; creation-time validation (§2.4(3))
  replaces the commit-time `EXIT` for native passes. The frozen renderer
  keeps its diagnostic unchanged.

---

## 4. Reversible reduction tiers

### 4.1 What exists today (inventory, not design)

- **No generic internal-resolution scale and no dynamic-resolution
  controller exist in the renderer.** `Config` exposes window size
  (`GetScreenWidth/Height`, `emulatorConfig.cpp:36-42`), a stretch flag
  (`StretchEnabled`, `emulatorConfig.cpp:56-58` — a presentation/window
  behaviour, **not** a render-target scale; do not build a tier on it),
  and the PSSR upscaler choice (below). Guest render-target extents are
  guest-sized.
- **Guest PSSR upscale path** (`renderPssr.cpp`): a guest PSSR request is
  resolved to either the upscaler feature (FSR/DLSS) or a linear compute
  blit (`LinearPssr`, `renderPssr.cpp:39-67`); if upscaler evaluation
  fails, the linear blit runs instead (`renderPssr.cpp:361-363`).
  Feature contexts are cached per guest context (max 4), recreated with
  `reset=true` when the creation parameters no longer fit
  (`UpscalerFeatureFor`, `renderPssr.cpp:94-128`).
- **Upscaler selection** (`upscaler.cpp:38-54`): `Enabled()` = DLSS
  capabilities present **or** FSR enabled; `Choose()` prefers FSR when
  enabled, else DLSS. Both are gated on `Ps5ProEnabled()` and the
  configured upscaler kind (`fsr.cpp:135`, `dlss.cpp:221`). There is no
  "off" beyond choosing Linear at config level.
- **FSR specifics** (`fsr.cpp`): dynamically loaded
  `amd_fidelityfx_loader_vk.dll` from the configured folder
  (`fsr.cpp:134-155`); creation sets `FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION`
  (`fsr.cpp:103`) — FSR honouring per-dispatch render size, **not** a host
  dynamic-resolution controller; dispatch `frameTimeDelta` is synthesised
  as `1000/vblank` (`fsr.cpp:211`), so FSR cannot drive host DRS feedback.
- **Presentation filters** (`presentFilter.h:28-44`): `PlanPresentFilters`
  decides per frame whether FSR / native RCAS / native CMAA2 run. A guest
  FSR window (guest request to upscale a sub-rectangle) is honoured unless
  a native 1:1 filter mode is forced; native RCAS/CMAA2 run only on
  exact 1:1 full-size frames with no guest window; FSR is never applied
  to a full-size frame merely because the host mode names it (only when
  the aspect-fit target is larger than the source).
- **Presentation surface** (`Presentation.hpp:21-33`): the guest-facing
  window carries extensions, surface creation, drawable-size callback and
  width/height — the host owns the drawable extent; `getDrawableSize` is
  the seam where a host-side scale would become visible. Reduction tiers
  must not silently change what the guest believes the drawable is
  without going through this struct.

### 4.2 Tier definitions (design)

All tiers are **runtime-reversible**: changed only at a frame boundary
(never mid-pass), recorded in the frame profile, and included in the
template/cache key so stale templates are rebuilt (plan §3.4). Reference
mode (§4.3) forces T0 regardless of user config.

| Tier | Mechanism | Guest-visible change | Reversal |
|---|---|---|---|
| **T0 Reference** | Internal res = guest output extent 1:1; linear blit only; no FSR/DLSS/RCAS/CMAA2/stretch; mesh path as-is | None | — (baseline) |
| **T1 Presentation upscale** | `presentFilter.h` rules only: FSR/DLSS/RCAS/CMAA2 at presentation when target > source (or guest window) | None (render targets untouched) | Per-frame plan inputs; no resources to rebuild |
| **T2 Guest PSSR quality** | Guest PSSR request served by Linear / FSR / DLSS (`renderPssr.cpp`, `upscaler.cpp`) | PSSR output pixels differ from linear by design | Config choice + feature-context reset already implemented (`renderPssr.cpp:103-126`) |
| **T3 Internal-res scale** **[new]** | Broker-owned render targets at `scale × guest extent` (e.g. 0.75 / 0.66 / 0.5), viewport/scissor adjusted, final blit/upscale to the guest display buffer extent | Render-target allocation sizes only; guest descriptors/provenance untouched (host-side targets, broker-owned, plan §3.3) | Frame-boundary generation switch; old targets retired by fence, not mutated mid-frame |
| **T4 Dynamic resolution** **[new]** | Controller adjusts T3 scale within `[min,max]` from measured GPU frame time (hysteresis, step ≤ one notch/frame) | As T3, varying per frame | Scale is logged per frame; forcing T0/T3 stops the controller |
| **T5 Quality flags** **[new, per-pass where possible]** | Opt-in only, enumerated: e.g. RCAS/CMAA2 off (already T1 inputs), anisotropy cap, RT emulation→oracle off. **No** skipped guest draws/dispatches (plan §2) | Declared per pass | Per-pass flag in template key |

Notes:

- T3/T4 are the only tiers that reduce guest-pass cost. T1/T2 only change
  presentation/PSSR cost and output filtering. Reporting must never
  attribute a T1/T2 change to "rendering performance".
- FSR's internal dynamic-resolution flag (`fsr.cpp:103`) is inside T2;
  T4 is a host controller and must not read FSR's synthesised frame time
  (`fsr.cpp:211`).
- Viewport/scissor are dynamic state in today's pipelines, so a T3 scale
  change needs **no pipeline rebuild** — only attachment/view changes and
  the template-key extent fields. Descriptor sets referencing retired
  targets must be generation-checked (plan §3.4 bind validation).

### 4.3 Reference mode (strict)

A single switch (design: `KYTY_RAGE_REFERENCE=1` or config equivalent)
forces: T0; PSSR upscaler = Linear; presentation filters off
(`plan.fsr/native_rcas/native_cmaa2` all false); stretch off; async
pipeline compilation behaviour unchanged (compiles are measurement
noise, handled by §5 warmup rules, not by hiding them). Every validation
capture is an A/B against a T0 capture of the **same guest frame** under
the same input script. Reference captures are produced by the frozen
renderer or by T0 native mode — never by a reduced tier.

### 4.4 Per-tier validation vs reference

Same frame, same input, window-targeted screenshot (plan §7), compared
after aligning display extents:

| Tier | Comparison | Gate (proposed; tighten with evidence) |
|---|---|---|
| T0 | pixel vs frozen-renderer T0 | Phase 2 gate: SSIM ≥ 0.99, max channel diff ≤ 2 (plan §4) |
| T1 | vs T0 at same display extent | SSIM ≥ 0.99; report max diff (filter ringing expected, must be bounded and visualised in the capture diff) |
| T2-FSR/DLSS | vs T2-Linear at same output extent | SSIM ≥ 0.98, PSNR reported; temporal stability over ≥ 120 frames (no shimmering blow-up) |
| T3 scale s | vs T0 downscaled to the T3 extent, **and** vs T0 at display extent after the tier's upscale | SSIM ≥ 0.98 at s=0.75, ≥ 0.96 at s=0.5 (proposed budgets); geometry pixel-diff must be scale-only (no missing primitives: edge/alpha-coverage diff reported separately) |
| T4 | as T3 at each scale actually visited, plus scale-transition frames checked individually | as T3; no frame may use a scale outside `[min,max]` or change scale mid-frame (profile check) |
| T5 | per-flag vs T0 | per-flag budget recorded before enabling; unbounded ⇒ not a tier |

Any tier failing its gate is disabled for that pass/title — reductions are
opt-in per pass where the guest-pass identity is known (plan §3.7), never
global-by-default.

### 4.5 Loading-art pixel proof (no stretching)

Established fact (plan §3.7, §8 item 4): the quarter-size loading art is
guest content. Evidence in tree:

- `presentFilter.h:18-27`: native 1:1 post filters must not run over a
  frame whose real content is only the guest window — doing so would
  present quarter-size source as if native full-resolution. The plan
  function falls back to the plain blit in that case.
- `loadingDiag.h:259-279` (`ClassifySource`): distinguishes
  full-size 1:1 texture draws (quarter already in the guest texture) from
  half-geometry (target/viewport/scissor half) and FSR-window draws.
- `renderDraw.cpp:2258-2261`: the quarter can be encoded **only in
  vertex/rect constants** with full target/viewport/scissor — i.e. the
  pixels are correct guest output; the missing stage is a
  frontend/platform scaler or display pass (plan §3.7), which is T1's
  job, not a geometry fix.

Proof protocol for any tier claim touching presentation:

1. Capture the loading frame at T0 and at the tier, same guest frame.
2. Assert classification (`ClassifySource`) and the logged
   target/viewport/scissor/display extents are **identical** between the
   two captures (the `LoadingDiag` sample fields).
3. Assert the tier's output differs from T0 only by the declared filter
   (T1) — a changed quarter *geometry* (different active-pixel bounds)
   fails the tier regardless of SSIM.
4. Never enable stretch or viewport scaling to "fix" quarter art; that
   is the disguised-fabrication case plan §2 prohibits.

---

## 5. FPS measurement rules for reductions

Binding semantics are plan §0; this section is the reduction-specific
application. **Loading/presentation FPS never counts as gameplay FPS** —
the 15–30 FPS figures in earlier documents were loading throughput
(corrected at `559b861423`), reachable 3D baseline ≈ 0.2 actual FPS
(plan §0).

For every tier A/B:

1. **Same conditions:** identical input script, seed, binary/driver
   caches warmed; zero late compiles in the measured window (plan §3.5
   gate) or compile stalls reported as their own line, never averaged
   away. Equivalent conditions per A/B (plan §7).
2. **Cold / warm / steady-state reported separately** (plan §7), each
   with frame times p50/p90/p99/max and actual rendered FPS.
3. **Gameplay FPS definition:** frames of the player-controlled 3D scene
   per second, from the frame profile with input evidence and
   window-targeted screenshots showing progression (plan §0). A static
   frame, a compile overlay, or loading art in the screenshot ⇒ the run
   is labelled "loading/presentation throughput" and is **not** evidence
   for or against a reduction.
4. **Tier attribution:** the active tier and (for T4) the per-frame scale
   are recorded in the frame profile; a run whose tier was changed
   mid-window is split or discarded. T1/T2 runs must additionally show
   the render-pass cost unchanged (dispatch/draw counts equal to T0 for
   the same frame) — otherwise the comparison is invalid.
5. **No fabricated counters:** skipped draws (e.g. mesh §3.2 admission
   failures, unserved compute variants) are counted and reported; a tier
   that "wins" by skipping work fails §4.4 validation anyway.
6. Objectives stay G1 3–5 actual FPS → G2 10 → G3 30+ at a chosen
   internal resolution with reversible reductions (plan §0). A tier may
   be *adopted* only with its §4.4 validation **and** an actual-FPS
   measurement under these rules; throughput on loading screens adopts
   nothing.

---

## 6. Phase 6 acceptance checklist (from §3.6–3.7 + plan §4)

- [ ] §2.4 precondition: 5581 root cause classified, single-producer
      stamping in all routes (incl. `LinkReadyGraphicsPipeline` gap),
      creation-time validation, zero hits in seeded run.
- [ ] Native mesh detection triple-check (§3.1) with fallback on any
      failure; no RADV-only assumptions.
- [ ] Bounded indirect dispatch: dispatch **and** readback chunked
      (§3.3); oversize draws split, never skipped; no unbounded counts.
- [ ] Record arena broker-owned, preflighted whole-pass, buffer-scoped
      compute→vertex/indirect barrier, reuse barrier (§3.4).
- [ ] `WClamped`/capacity violations are admission failures, not
      silent clamps (§3.2).
- [ ] Tiers T0–T5 implemented as §4.2 with frame-boundary switching,
      template-key inclusion, reference mode (§4.3).
- [ ] Per-tier validation gates (§4.4) and loading-art proof (§4.5)
      recorded for at least one covered pass per tier claimed.
- [ ] FPS reported per §5 (actual rendered, cold/warm/steady, input
      evidence); no 300 s covered run with ring/device loss (plan §4
      Phase 6 gate).

## 7. Open questions for streams D/F/I

- H1–H4 (§2.3): which route produced the captured 5581 instance?
  (Stream D diagnostics, stream F layout/template ownership.)
- Is there a guest-visible way to advertise T3 internal scale through
  `PresentationWindow` (`Presentation.hpp:25` drawable size) without
  lying to the guest, or must T3 stay purely host-side attachments?
  (Stream B/I capture evidence.)
- FSR/DLSS availability off Windows/PS5-Pro config: both are
  config+folder gated today (`fsr.cpp:134-147`); T1/T2 must degrade to
  Linear/RCAS/plain-blit on RADV/NVIDIA/Intel configurations where they
  are absent — confirm per-vendor behaviour before claiming T1/T2 gains.
