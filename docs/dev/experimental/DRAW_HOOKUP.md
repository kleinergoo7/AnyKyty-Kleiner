# First native opaque draw hookup — design spec (Workstream P3B-2)

**Status:** DESIGN ONLY. No code in this change. The integrator implements
§3–§5 on top of the P3B-1 backend surface (§1.2 — committed concurrently
as `15e5f4dbb4` while this design was written; re-verify at integration).
Until the hookup lands, every draw runs the frozen path in every
configuration.
**Branch/base:** `experimental/engine-native-backend` @ `9b8d9f67137a`
(renderer line refs); P3B-1 @ `15e5f4dbb4` (backend refs). Later commits
may shift lines — §2's function/anchor names are the stable identifiers.
**Plan/protocol refs:** `NATIVE_BACKEND_BACKEND_PLAN.md` §3.2/§4 Phase 3
(one opaque geometry/material pass + one compute pass);
`VALIDATION_PROTOCOL.md` §7 (exact Phase 3 procedure), §1 (loading FPS is
never gameplay FPS); precedents `COMPOSITE_POC.md` §3 (validation-before-
record, cleanup-on-failure) and `COMPUTE_POC.md` §3 (env gate, broker
attach per destination, stream-replay variant) — the fill hookup as landed
in `renderCompute.cpp:295-425,505-547` is the closest pattern and is
mirrored step for step below.
**Ownership:** this workstream owns this document only. Implementation
(by the integrator) touches `renderDraw.cpp`, a `NativeDrawState` block
in the same style as `NativeComputeState` (`renderCompute.cpp:301-356`),
and the P3B-1 backend surface. No other draw path changes.

## 1. Current backend API vs what the hookup needs

### 1.1 What exists today (verified in-tree)

| Piece | State |
|---|---|
| `INativeBackend::Draw(cmd, DrawDesc)` | Real but **pipeline-less**: records only `vkCmdDraw` (`nativeBackend.h:189-194,216`; `vulkanBackend.cpp:205-215`). Requires an active pass, never binds a pipeline. Usable only if some other code bound the pipeline in the same pass — true in our design (frozen `CommitBindings` does not bind the pipeline; see §2.3), so this op alone is **not sufficient**. |
| `BindPipeline` / `BindResources` | Typed to **`CompositePipeline` only** (`nativeBackend.h:211-213`; `vulkanBackend.h:76-78`). Cannot bind an adopted guest graphics pipeline. |
| `DrawIndirect` / `Resolve` / `Copy` / `Present` | `NotImplemented` (`vulkanBackend.cpp:217-219,400-404`). Indirect draws are out of scope for the first hookup (§3). |
| `RecordComputeFill` / `RecordComputeFillReplay` | The template for the draw pair: one-shot validate-before-record, `require_pass` split for stream replay (`nativeBackend.h:243-248`; `vulkanBackend.cpp:339-378`). |
| `VulkanDispatch` | Already loads `vkCmdBindPipeline` and `vkCmdDraw` (`vulkanBackend.cpp:61,65`) and `complete()` already requires both (`vulkanBackend.h:40-49`). **No new dispatch entries are needed.** |
| `DrawEnabledFromEnv` | **Does not exist.** Composite/compute helpers to copy: `nativeBackend.cpp:70-79,107-112` (unset/`""`/`"0"` = off, anything else on; primary `KYTY_NATIVE_BACKEND_*` plus legacy `KYTY_RAGE_NATIVE_*` alias). |
| Broker | `BeginPass`/`EndPass` acquire/release tokens and mint an abstract `SyncPoint` (`vulkanBackend.cpp:113-166`); `AttachResource`/`RegisterGuestRange` as used by both landed PoCs (`swapchain.cpp:1691-1714`, `renderCompute.cpp:365-378`). |

### 1.2 P3B-1 surface (committed concurrently as `15e5f4dbb4`)

While this design was being written, P3B-1 landed and committed
(`nativeBackend.{h,cpp}` / `vulkanBackend.{h,cpp}` plus a new
`tests/drawBackendTest.cpp`). Its actual shape differs from the minimal
surface first assumed here, in ways the hookup must respect:

| P3B-1 piece | Actual shape |
|---|---|
| `GraphicsPipelineDesc` / `GraphicsPipeline{…, owned=false}` / `GraphicsPipelineResult` | Non-owning adopted bundle carrying `pipeline`, `layout`, `set_layout`, `color_format`, **per-adoption `viewport` + `scissor`**, caller template hashes and tags (`nativeBackend.h` diff, `GraphicsPipelineDesc`). `owned` is always false; the backend destructor never touches adopted bundles (`ReleaseGraphicsPipeline` zeroes the struct, destroys nothing). Adoption is a cheap struct copy — **no registry, no cache**: per-draw viewport changes re-adopt. |
| `AdoptGraphicsPipeline(desc)` | Pure wrap, no device/dispatch requirement. Rejects null pipeline/layout and **zero `pipeline_state_hash`** (`vulkanBackend.cpp`, `AdoptGraphicsPipeline`). The integrator must supply a nonzero state hash (proposal in §3.5) plus device/driver/feature tags. |
| `BindGraphicsPipeline` / `BindGraphicsResources(cmd, pipeline, set)` | Bundle analogues of the composite binds; require-pass, validate before recording. `BindGraphicsResources` binds **set 0 only** from a caller-supplied `VkDescriptorSet`. |
| `Draw` / `DrawIndexed` (require-pass) and `DrawReplay` / `DrawIndexedReplay` | One-shots validating pass/cmd/pipeline/set/counts/viewport-scissor/dispatch before recording, then recording `bindPipeline + bindDescriptorSets(set0) + setViewport + setScissor + vkCmdDraw[/Indexed]` in that order (`RecordGraphicsDrawImpl`). The `*Replay` twins skip only the pass check. **Both require a non-null descriptor set and a nonzero-extent viewport/scissor in the bundle.** |
| `VulkanDispatch::draw_complete()` | New draw-recording completeness (bind-pipeline, bind-descriptor-sets, set-viewport/scissor, draw), independent of create/destroy entries; `cmd_draw_indexed` loaded and checked per indexed op. `complete()` unchanged. |
| `MakeGraphicsTemplateKey(desc)` | Exists (`nativeBackend.cpp` diff). |
| `DrawEnabledFromEnv` | **Still does not exist** in P3B-1. The integrator adds it (§3.1) mirroring compute (`nativeBackend.cpp:107-112`). |

**Integration decision (v1).** The hookup does **not** use
`DrawReplay`'s set-0 bind or viewport/scissor recording: frozen
`CommitBindings` already bound the descriptors (and for
push-descriptor pipelines there is no set to hand over — `CommitBindings`
never exposes its internal set handle, `descriptors.cpp:6262,6359-6362`),
and frozen `dynamic_state.Commit` already emitted viewport/scissor
(§7.2). Using `DrawReplay` verbatim would therefore require new plumbing
to smuggle the set handle out of `CommitBindings` and a bundle viewport
snapshot bit-identical to the committed dynamic state. Instead, v1
requires **one small P3B-1 addendum** (integrator-owned, backend-only):

- `DrawBoundReplay(cmd, const GraphicsPipeline&, uint32_t vertex_count,
  uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance)`
  — the `DrawReplay` twin minus set/viewport/scissor: validates
  cmd/pipeline/counts/`draw_complete()` before recording, then records
  `vkCmdBindPipeline(GRAPHICS)` + `vkCmdDraw` only. (Equivalently, an
  overload flag; a separate op mirrors the
  `RecordComputeFill`/`RecordComputeFillReplay` split and keeps
  `RecordGraphicsDrawImpl`'s existing validation.)

If the integrator instead chooses to consume `DrawReplay` as landed,
the additional eligibility of §3.10 applies (exposed set-0 handle,
single viewport, bundle viewport/scissor snapshotted from
`dynamic_state`) and §7.1/§7.2 must be re-read as load-bearing — this
document recommends against it for v1.

The eligibility (§3), insertion point (§2), and stream-replay rules
(§4) are invariant under either choice.

## 2. Candidate draw kind and exact insertion point

### 2.1 Candidate: direct non-indexed triangle-list draw

The simplest guest draw that reaches the general renderer: `DrawAuto`
(`sceAgcDcbDrawIndexAuto`, PM4 `0x2d`) with primitive type `kTriList`, no
indirect arguments. No index buffer, no indirect-args buffer, no
`vkCmdDrawIndexed*`/`vkCmdDrawIndirect*` — a single `vkCmdDraw`. It is
also the kind whose semantics `DrawDesc` already expresses exactly
(`nativeBackend.h:189-194`).

### 2.2 Recording path (line refs @ base)

```
DrawAuto  renderDraw.cpp:3921
 ├─ early-outs (zero count/instances)                    :3932-3934
 ├─ TryThinDraw            (pre-state thin fast path)    :3976-3982  ── consumes draw, never reaches us
 ├─ AcquireDrawRenderState (resolve shaders)             :3985-3987
 ├─ GetDrawTopology → state.topology                     :3990-3994  (kTriList → eTriangleList :1602-1603)
 ├─ TryThinResolvedDraw    (resolved thin fast path)     :3995-4001  ── consumes draw, never reaches us
 ├─ PrepareDrawRenderState                               :4002-4005  (programs, targets, memo; def :1953)
 ├─ rect-list skip (kRectList only)                      :4011-4026  — kTriList unaffected
 └─ ResolveDrawEmit → ExecutePreparedDraw(buffer, draw, state, *emit, {})   :4029-4033
      draw        = DrawCallInfo{false, vertex_count, instance_count}       :3971  (render.h:47-53)
      emit        = {vertex_offset = GetIndexOffset()+first_vertex, first_instance=0,
                     indirect.address=0}                                     :3756-3782
ExecutePreparedDraw  renderDraw.cpp:2789
 ├─ CopyDepthToColor early return                        :2795-2797  (rect-list copies; not kTriList)
 ├─ mesh_active / mesh_as_compute / mesh_task derived    :2806-2809
 ├─ tess_patch = TessellationPatchDraw                   :2801      (def :2561-2564)
 ├─ pipeline acquisition → pipeline_ptr / pipeline       :2942-2985
 │    order: split-mesh windows :2947-2964 (mesh only) | m_prepared_graphics_pipeline :2966
 │           | state_template->pipeline :2967-2969 | GetGraphicsPipeline() :2970-2973
 │    nullptr → LostAfterLookup + return (draw dropped)  :2974-2978
 ├─ PrepareBindings per stage → descriptor_stages[]      :3003-3025 (stages span :3024)
 ├─ AcquireVertexBuffers                                 :3097-3099  (vertex_bindings)
 ├─ indirect args/count buffers (emit.indirect.address)  :3105-3118  — zero for direct draws
 ├─ AcquireRenderTargets → rendering_state / rendering   :3120-3133  (RenderState, renderTarget.h:24-33)
 ├─ PrepareDrawRayTracing (ps_active)                    :3152-3155
 ├─ CommitVertexBuffers                                  :3157-3159
 ├─ CommitBindings | CommitTemplateBindings              :3160-3168  ← descriptor sets bound HERE (frozen)
 ├─ CommitIndexBuffer                                    :3188-3190  (no-op: empty PreparedIndexBuffer)
 ├─ draw push constants (draw_dwords != 0)               :3191-3215  (frozen, via CommandRecorder)
 ├─ UpdateGraphicsDynamicState + dynamic_state.Commit    :3217-3225  ← viewport/scissor etc. (frozen)
 ├─ shader-write hazard barrier (may EndRendering)       :3227-3239
 └─ final dispatch selection                             :3565-3674
      else-branch (not split-mesh, not mesh-as-compute, not mesh_task):
        buffer.BeginRendering(rendering)                :3566
        pipeline.last_use = UseClock()                    :3567
        vk_buffer.bindPipeline(eGraphics, pipeline.pipeline)   :3568   ★ REPLACE (native arm)
        NoteFirstGuestCommand(false)                      :3569        ★
        ... mesh_task / mesh_active arms                  :3570-3590  (excluded by §3)
        args_buffer.first == nullptr → EmitDrawPrimitives :3591-3593   ★ (direct draws land here)
        validate_tess / indirect arms                     :3594-3674  (excluded by §3)
EmitDrawPrimitives  renderDraw.cpp:2593-2637
 └─ kTriList, !indexed → vk_buffer.draw(count, instance_count,
          (uint32)vertex_offset, first_instance)         :2610-2622
post-draw bookkeeping (unchanged in both arms)           :3676-3753
```

**Sole insertion point:** the `bindPipeline` + `EmitDrawPrimitives`
segment at **`renderDraw.cpp:3568,3591-3593`**, inside the final
else-branch. The native arm replaces exactly those two recordings with
`DrawBoundReplay` (§1.2 addendum; bind + draw), keeping everything before them —
including `BeginRendering` (`:3566`), `pipeline.last_use` (`:3567`),
`NoteFirstGuestCommand` (`:3569`), and all frozen preparation — and
everything after them (`:3676` profiling/counters/breadcrumbs/thin
learning, `:3737` deferred shader-write barrier) untouched.

Do **not** intercept in `DrawAuto` (`:3921`): pipeline, bindings, render
targets, and dynamic state do not exist yet there, and duplicating
`ExecutePreparedDraw`'s preparation would fork the frozen contract. Do
not intercept in `EmitDrawPrimitives` either: it is also called with a
clamped tessellation count and has no pipeline/broker context.

### 2.3 Objects available at the insertion point

| Object | Where from | Use by the hookup |
|---|---|---|
| `pipeline` (`PipelineCache::Pipeline&`, struct `pipelineCache.h:575-595`) | `:2980` | Adopt: `pipeline.pipeline`, `pipeline.pipeline_layout`. Gates: `uses_image_heap`, `split_sets`, `uses_push_descriptors`, `uses_runtime_tables`, `mesh_compute_pipeline` (§3). |
| `stages` (`std::span<PreparedBindings*>`, `descriptors.h:73-125`) | `:3024` | **Read-only evidence only.** Already committed by `CommitBindings` (`descriptors.cpp:5558-5642`). The native arm must not re-bind them (§4.3, §7.1). |
| `vertex_bindings` (`PreparedVertexBuffers`) | `:3094,3098` | Already bound frozen (`:3158`). Broker-staged out in v1 (§4.1). |
| `rendering` (`RenderState`) | `:3133` | Attachment views/layouts/extent for broker usage declarations (§4.1); already begun frozen (`:3566`). |
| `m_draw_targets` (`DrawTargets`) | `pipelineCache.h:440-444` | Guest attachment identity: `colors[i].desc.info.data.address/.size`, `colors[i].image_serial` (`colorRenderTarget.h:14-29`), `depth.image_id`/`depth.desc` (`depthRenderTarget.h:22-39`). |
| `draw` (`DrawCallInfo`) | `:3971` | **Naming trap:** for `DrawAuto`, `index_count` holds the *vertex* count (`render.h:47-53`). `DrawDesc.vertex_count = draw.index_count`. |
| `emit` (`DrawEmitInfo`) | `:4029-4030` | `vertex_offset`, `first_instance`, `indirect.address==0`. |
| `state` (`DrawRenderState`) | `:3985` | `topology` (`:3990`), `ps_active` — eligibility inputs. |
| `dynamic_state` | `:3217` | Already committed (`:3224`) + `MoveGeneration()` (`:3225`). The native arm must not touch it (§7.2). |
| `vk_buffer` (`CommandRecorder`) | `:3156` | Stream-or-direct handle; the native callable is queued through `vk_buffer.RecordRaw(...)` (§4.2). |
| `ucfg` (`HW::UserConfig&`) | `:2792` | `GetPrimType()` — topology cross-check. |

## 3. Eligibility (all must hold; any failure → frozen path, unchanged)

Evaluated host-side at the insertion point, **before** anything native is
recorded. The frozen code at `:3566-3593` then runs exactly as today.

1. **Env gate.** `NativeBackend::DrawEnabledFromEnv()` (§1.2.5) —
   `KYTY_NATIVE_BACKEND_DRAW` set to a value other than `""`/`"0"`. Read
   through the cached helper each draw (compute precedent,
   `renderCompute.cpp:520`); the one-time `NativeDrawEnsure` latch (§4.1)
   logs the enabled state once.
2. **Direct non-indexed triangle list.**
   `draw.indexed == false` (guaranteed by `DrawAuto:3971`, checked
   anyway), `emit.indirect.address == 0` and `args_buffer.first == nullptr`,
   `ucfg.GetPrimType() == Prospero::PrimitiveType::kTriList` **and**
   `state.topology == vk::PrimitiveTopology::eTriangleList`
   (`GetDrawTopology:1602-1603`). Rect/quad/patch/strip/fan/line/point
   topologies stay frozen (their `EmitDrawPrimitives` arms clamp, loop,
   or restart — `:2606-2636`).
3. **Not mesh, not tessellation.** `!mesh_active` (hence `!mesh_task`
   and `!mesh_as_compute`, derived at `:2806-2809` — mesh-as-compute at
   `:3303-3564` writes indirect args through a compute dispatch the
   native arm cannot honour), `!tess_patch` (`:2801`; tess counts are
   clamped in `EmitDrawPrimitives:2596-2602`, so a native draw would
   need the clamp — deferred), `!split_mesh_layers` (implied by 3, stated
   for clarity).
4. **Counts.** `draw.index_count > 0` (vertex count here) and
   `draw.instance_count > 0` (guaranteed for direct draws by
   `DrawAuto:3932-3934`, checked anyway — backend `RecordDraw` rejects
   zeros, `vulkanBackend.cpp:208-210` precedent).
5. **Pipeline adopted.** `pipeline.pipeline != nullptr` and
   `pipeline.pipeline_layout != nullptr` (non-null guaranteed at `:2974`
   — null already returned), and `AdoptGraphicsPipeline(desc)` succeeded
   this draw with `desc.pipeline = pipeline.pipeline`,
   `desc.layout = pipeline.pipeline_layout`,
   `desc.set_layout = pipeline.descriptor_set_layout` (§1.2). Adoption
   additionally requires a **nonzero caller `pipeline_state_hash`**
   (P3B-1 rejects zero): supply a hash over the live pipeline identity,
   e.g. `XXH3_64bits({pipeline.pipeline, pipeline.pipeline_layout,
   pipeline.descriptor_set_layout, pipeline.fragment_set_layout,
   pipeline.push_stages, uses_push_descriptors, split_sets,
   uses_image_heap})` using the same hashing style as
   `DrawTemplateKey`/`DrawStateTemplateKey` (`:2760-2787`) — the backend
   cannot recompute guest pipeline state, so this hash is the
   integrator's identity claim and must change iff the adopted shader/
   layout state changes. Adoption is re-validated per draw against the
   *current* pipeline object (§7.4); P3B-1 adoption registers nothing,
   so a stale bundle cannot outlive the object it was adopted from
   within a draw.
6. **No image-heap, no split sets (v1).** `!pipeline.uses_image_heap` and
   `!pipeline.split_sets` (`pipelineCache.h:584-585`). Rationale, stated
   honestly: under this design descriptors stay frozen-committed
   (§2.2), so split sets / image heap would bind correctly — but v1
   adoption validates a **single-set** pipeline schema (the P3B-1
   template key covers one descriptor-set layout), and image-heap
   pipelines additionally run `ImageHeap::Commit` inside `CommitBindings`
   (`descriptors.cpp:5593-5595`) whose per-draw heap root the adoption
   contract does not model. Excluding both costs coverage only, never
   correctness. Relaxation is a follow-up (§8), gated on stream-replay
   validation of the two-set commit (`descriptors.cpp:5605-5628`).
7. **Visible opaque target.** `m_draw_targets->color_count >= 1`
   (depth-only/shadow draws excluded in v1: the screenshot gate in §6
   cannot prove them, and `rendering.num_color_attachments >= 1`). A
   depth attachment may coexist (§4.1 declares it).
8. **Broker attachable.** Every color attachment (and the depth
   attachment if `m_draw_targets->depth.image_id`) resolves to a broker
   handle (§4.1). Any attach/registration failure → frozen.
9. **Backend ready.** `NativeDrawEnsure()` succeeded (§4.1): backend,
   broker, and dispatch table (`complete()`, `vulkanBackend.h:40-49`)
   are live. On init failure the native arm latches off for the process
   (compute precedent, `renderCompute.cpp:322-355`) and the frozen path
   is untouched.
10. **Addendum present (v1 mode).** The §1.2 `DrawBoundReplay` addendum
    exists (bind+draw only). *Only* if the integrator instead consumes
    `DrawReplay` as landed (§1.2 decision): additionally require
    `dynamic_state.num_viewports == 1`, a nonzero-extent bundle
    viewport/scissor snapshotted from
    `dynamic_state.viewports[0]`/`scissors[0]` (the values frozen
    `Commit` just emitted — any divergence is the §7.2 desync), and an
    exposed set-0 handle from `CommitBindings` (new plumbing; absent
    today → not eligible).

Explicitly **not** gated in v1 (allowed, because they are fully handled
by the frozen preparation that runs before the insertion point):
`pipeline.uses_push_descriptors` (`descriptors.cpp:6136-6140` push path
has no set lifetime), `pipeline.uses_runtime_tables` (`:6421-6439`),
ray-query preparation (`PrepareDrawRayTracing:3152-3155` already ran),
template-held bindings (`CommitTemplateBindings:3162`), and shader-write
stages (hazard barrier at `:3236-3239` already ran; deferral at
`:3737-3741` runs after, unchanged).

## 4. One-time setup and per-draw sequence

### 4.1 Integrator state (mirror `NativeComputeState`, `renderCompute.cpp:301-356`)

```cpp
struct NativeDrawState {
    std::unique_ptr<NativeBackend::MemoryTrackerBackingStore> backing;
    std::unique_ptr<NativeBackend::ResourceBroker>            broker;
    std::unique_ptr<NativeBackend::VulkanBackend>             backend;
    bool tried = false, failed = false;                 // latch, log-once
    std::mutex mutex;                                   // single recording stream (§7.6)
    // No adoption cache: P3B-1 adoption is a non-registering struct copy
    // (§1.2); the per-draw bundle is rebuilt from the live Pipeline (§3.5)
    // and only its POD subset crosses into the stream callable (§4.2).
    std::unordered_map<BrokerKey, NativeBackend::ResourceHandle> handles;        // key below
    uint64_t native_draws = 0, refused[/*reason enum*/] = {};
};
```

- `NativeDrawEnsure(graphics)`: construct backing/broker/backend exactly
  as `renderCompute.cpp:330-341` (device from `GraphicContext`,
  `LoadVulkanDispatch(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr, device)`).
  **No pipeline is created here** — pipelines are adopted per draw (§3.5);
  there is intentionally no descriptor pool (contrast compute's pool at
  `renderCompute.cpp:344-353`: v1 allocates no sets, §7.1).
- **Broker staging decision (v1: render targets only).** For each color
  attachment and the depth attachment, register the guest range
  (`desc.info.data.address`, `desc.info.data.size`, kind `Image`) via
  `RegisterGuestRange` and `AttachResource` — the exact sequence at
  `renderCompute.cpp:367-378`, keyed by `(kind, address, size)` in
  `handles`. Re-registering a live range returns the existing token
  (`memoryTrackerBacking.h:32-34`), so repeat draws are map hits.
  Vertex buffers are **staged out** of v1, deliberately: vertex data is
  already consumed by the frozen `CommitVertexBuffers` recording
  (`:3158`) into the same command buffer/stream, so a broker token would
  add per-draw handle churn (including rotating stream-upload offsets,
  `descriptors.cpp` stream uploads) and buy no synchronization — same-
  buffer ordering already orders the read (§4.3). Index buffers are
  N/A (non-indexed). Broker v1 tokens are **accounting only**: `BeginPass`
  derives no barriers in v1 (layout transitions remain
  `AcquireRenderTargets`' frozen job, `:3127-3128`); attaching a token
  must never be read as the image's lifetime (§7.5).

### 4.2 Stream-mode replay is mandatory to handle (the `RecordRaw` lesson)

`buffer.Handle()` is a `CommandRecorder` that is either direct
(`m_direct`) or stream-backed (`m_stream`) (`commandRecorder.h:215-243`,
`render.h:207-209`). Every frozen recording before the insertion point
(`bindDescriptorSets`, `bindVertexBuffers2`, `pushConstants`, dynamic
state) already goes through the recorder and is stream-copied
(`commandRecorder.cpp:146-214,485-487`). A native backend call needs a
real `VkCommandBuffer`, so it must be queued as a raw callable:

```cpp
struct NativeDrawReplayArgs {           // POD subset of GraphicsPipeline
    VkPipeline           pipeline;
    VkPipelineLayout     layout;
    VkDescriptorSetLayout set_layout;
    uint32_t vertex_count, instance_count, first_vertex, first_instance;
};
vk_buffer.RecordRaw([backend, args](vk::CommandBuffer c) {
    NativeBackend::GraphicsPipeline bundle{};
    bundle.pipeline = args.pipeline; bundle.layout = args.layout;
    bundle.set_layout = args.set_layout;              // template_key unused by recording
    backend->DrawBoundReplay(static_cast<VkCommandBuffer>(c), bundle,
                             args.vertex_count, args.instance_count,
                             args.first_vertex, args.first_instance);
});
```

(`commandRecorder.h:229-239`; compute does the analogous thing at
`renderCompute.cpp:413-415`.) Contract, inherited from compute:

- The callable is stored **by value** in the stream and runs at replay
  against the real command buffer; `CommandStream::Record`
  `static_assert`s trivially-copyable (`commandRecorder.h:87-89`). A
  `GraphicsPipeline` captured by value **fails that assert**: its
  `TemplateKey` carries `std::string`s (`commandTemplate.h:23-35`), and
  compute's trick — capturing `&state.pipeline`, a process-lifetime
  immutable (`renderCompute.cpp:410-412`) — does not transfer, because
  adopted bundles change per draw (overwriting a shared bundle would
  corrupt already-queued chunks). Hence the POD-subset capture above:
  only the fields `RecordGraphicsDrawImpl` actually reads
  (`valid()` = pipeline+layout, plus viewport/scissor for the landed
  `DrawReplay` — the §1.2 addendum reads neither) cross into the stream;
  the `TemplateKey` is reconstructed empty in the callable and is
  recording-irrelevant. Never capture `PipelineCache::Pipeline&`,
  `PreparedBindings*`, or spans: those are reused/mutated by the next
  draw while the chunk is still queued.
- `DrawBoundReplay` must not re-check pass state (the pass begins/ends
  at record time on the host; at replay there is no pass), mirroring
  `RecordComputeFillReplay` (`nativeBackend.h:245-248` pre-P3B-1;
  `DrawReplay` in the P3B-1 surface already follows this rule).
- **All validation must be deterministic at record time.** If the
  replayed callable could fail, there is no frozen fallback left — the
  frozen bind/draw was never recorded. Compute's discipline applies
  verbatim (`renderCompute.cpp:407-409`): pre-validate every input the
  replay will use (adopted pipeline valid, `draw_complete()` dispatch,
  counts nonzero) in the eligibility step (§3), so "success is
  deterministic in both direct and stream modes". `DrawBoundReplay`
  re-validates defensively but its failure must be unreachable in the
  hookup; if it ever fires, log it as a hard error (counted in §6),
  never silently.

### 4.3 Per-draw sequence (replaces `:3568` + `:3591-3593` only)

At the final else-branch, after eligibility (§3) passes:

1. `buffer.BeginRendering(rendering)`; `pipeline.last_use = UseClock()`;
   `m_context.NoteFirstGuestCommand(false)` — the frozen lines
   `:3566,3567,3569`, kept verbatim in both arms.
2. Build `PassDesc{ {1}, usages }` — color attachments
   `{handle, Write, ColorAttachmentOutput}`, depth (if present)
   `{handle, Write, DepthStencilAttachment}` (abstract stages,
   `resourceTypes.h:118-128`; constant pass id `1` follows both landed
   PoCs, `swapchain.cpp:1799`, `renderCompute.cpp:398`) — and
   `backend->BeginPass(pass_desc)`. Host-side only; on failure fall
   through to the frozen bind+draw at `:3568,3592` (nothing native
   recorded; `BeginRendering` is shared and idempotent,
   `context.cpp:56-60`).
3. Adopt the bundle (§3.5; `viewport`/`scissor` left zero — the §1.2
   addendum records neither, and zero must not be rejected by it) and
   form the counts `(draw.index_count /*vertex count here*/,
   draw.instance_count, (uint32_t)emit.vertex_offset,
   emit.first_instance)` — the identical argument mapping frozen
   `EmitDrawPrimitives` uses (`:2619-2622`), including the `(uint32_t)`
   cast of a possibly negative offset.
4. `vk_buffer.RecordRaw(... DrawBoundReplay ...)` (§4.2, §1.2). Direct
   mode: runs now (`bindPipeline` + `vkCmdDraw`). Stream mode: queued.
5. `backend->EndPass()` immediately (compute precedent,
   `renderCompute.cpp:416`) — the pass is host accounting; GPU ordering
   comes from same-buffer/same-stream sequencing. Keep
   `LastSyncPoint()` as the recorded handoff token; log (once) if
   `EndPass` reports a release failure — the recorded draw is already
   complete (composite precedent, `COMPOSITE_POC.md` §3.3 step 4).
6. Increment the native-draw counter; log the first few native draws and
   every refusal reason (bounded, compute pattern
   `renderCompute.cpp:508-517,538-543`): vertex/instance counts, shader
   hashes (`state.vertex_info[0].stage.module->info.shader_hash`, PS if
   active), topology, pipeline handle.
7. **Fall through** to the existing post-draw bookkeeping at `:3676`
   (profiling, `DebugCounters` `:3685-3686`, breadcrumbs `:3688-3720`,
   `LearnThinDraw` `:3731-3735`, deferred shader-write barrier
   `:3737-3741`, `TableStore` `:3745-3753`) — identical in both arms.
   The native arm returns/continues within `ExecutePreparedDraw`; it
   must not skip or duplicate any of it. (`DrawAuto`'s trailing
   `ResetBindings()` at `:4034` likewise runs unchanged.)

Synchronization follow-up (unchanged from both PoCs): `EndPass` mints an
abstract broker `SyncPoint`; because the draw is recorded into the same
command buffer the frozen path would have used, existing submit ordering
still orders everything. Mapping onto real timeline-semaphore signals is
required before any cross-queue use (`COMPOSITE_POC.md` §3.4).

## 5. What the integrator must not do

- Do not widen eligibility beyond §3 (indexed, indirect, mesh incl.
  mesh-as-compute, tessellation, image-heap, split sets, depth-only,
  non-triangle topologies). A wrong-but-successful native draw is worse
  than the frozen path (`COMPUTE_POC.md` §3.5).
- Do not move `CommitBindings`, `CommitVertexBuffers`, push constants,
  or `dynamic_state.Commit` into the backend, and do not call
  `vkCmdSetViewport`/`vkCmdSetScissor` from the native arm (§7.2).
- Do not capture `PreparedBindings*`, stage spans, `Pipeline&`, or any
  non-trivially-copyable object in the `RecordRaw` callable (§4.2).
- Do not destroy adopted pipelines/layouts in backend teardown, and do
  not cache adoption across the pipeline object's death without the
  per-draw revalidation of §3.5/§7.4.
- Do not skip the post-draw bookkeeping (§4.3 step 7) or
  `pipeline.last_use` / `NoteFirstGuestCommand`.
- Do not claim coverage from a run with `native_draws == 0` (§7.7).

## 6. Validation (integrator, after wiring lands)

Run `VALIDATION_PROTOCOL.md` §7 (Phase 3) for the full procedure; the
draw-specific instantiation:

1. **Pins.** Reference = frozen renderer (commit recorded); candidate =
   branch + §3–§4 wiring. Same scene/save, internal resolution,
   settings (reductions off), GPU/driver recorded in the manifest.
   Candidate env: `KYTY_NATIVE_BACKEND_DRAW=1`; reference: unset. Arm
   selection must be visible in logs (§4.3 step 6), not inferred.
2. **Pixel gate vs frozen.** Same scene both arms; window-targeted
   screenshots at matched moments (input evidence per §7.3 if a gameplay
   claim is made — otherwise `--claim correctness`); compare with
   `tools/native-backend/rage_compare.py`: PASS requires **every** pair
   SSIM ≥ 0.99 **and** max channel diff ≤ 2, reported worst-per-state
   (cold/warm/steady never pooled, protocol §3–§4). Replay-runner exact
   identity reported alongside if it disagrees. A run in which the
   covered (non-indexed triangle-list, non-thin, §3-eligible) draws did
   not actually execute natively (`native_draws == 0`, §4.3 step 6
   counters) is **INCONCLUSIVE**, not PASS.
3. **Profile comparison.** `KYTY_FRAME_PROFILE` both arms;
   `tools/frame-profile.py` summary: presented-frame FPS cold/warm/
   steady separately (player-controlled window only for any gameplay
   number; loading/presentation FPS never quoted as gameplay, protocol
   §1/§7.6), wall p50/p90/p99/max, compiles, memory, plus the §4.3
   native counters (draws, refusals by reason). If steady-state is
   below the G1 3–5 FPS path, name the measured bottleneck stage.
4. **Late compiles.** Post-warmup compiles for the covered pass must be
   **0** (protocol §6.6/§7): adoption creates no Vulkan pipeline, so any
   late compile on the candidate indicates the frozen program path
   recompiled (e.g. a pipeline the adoption cache missed), which must be
   named — never silently attributed to the native arm.
5. **Origin-capture correlation (same draws).** Run the candidate arm
   once with `KYTY_NATIVE_BACKEND_DRAW=1 KYTY_DRAW_ORIGINS=1`
   (`KYTY_COMPUTE_DISPATCH_ORIGINS=1` unnecessary here). CP resolution
   logs `[cp-origin] draw cmd=… size=… caller=…` at most once per
   distinct `(caller, cmd_id, size)` and counts matched/unmatched
   (`cpOriginCapture.h:62-82`; sites in `CP_ORIGIN_CAPTURE.md`). For
   `DrawAuto` the presented span is `{buffer-1, 3}` for opcode `0x2d`
   (`pm4Handlers.cpp:963-977`), so correlation is: the guest caller PC
  (s) logged for the 3-dword `0x2d` span must be the builder callers of
   the draws the §4.3 step-6 log reports as natively executed (match on
   vertex/instance counts + shader hashes in the same run's log
   sequence). Honest limit (design, not a bug): cp-origin is
   **logging-only** — it stamps no field into the draw operation
   (`CP_ORIGIN_CAPTURE.md:16-17`), so correlation is by log sequence and
   counters, not a join key; a `[cp-origin]` hit naming caller X plus a
   native-draw log line for the same counts/shader is the strongest
   claim v1 can make. Unmatched draws (inline/patched PM4, ring
   collision) yield caller 0 by design and must be reported as
   unmatched (counter), never guessed.
6. **Stability.** 120 s continuous per arm; ring timeout / device loss =
   FAIL with logs retained (protocol §6.5). Bundle manifest + images +
   `rage_compare` report/JSON + profile summary + raw logs (with the
   native-draw/refusal counters and cp-origin summary line) outside Git.

## 7. Risks

### 7.1 Descriptor-set lifetime vs stream replay

Under this design the native arm allocates **no** descriptor sets: sets
are produced and bound by frozen `CommitBindings` before the insertion
point (`descriptors.cpp:5558-5642`). Those sets come from
`DescriptorHeap::Commit` (one-shot batches; pools retire to
`m_pending_pools` keyed by tick and are reclaimed only when the master
semaphore reports the tick free, `descriptorHeap.h:25,98-102`), from
push descriptors (`descriptors.cpp:6136-6140`, no set exists), or from
`updateAndBindDescriptorSet` — which in stream mode records
`device.updateDescriptorSets` + bind into the stream with stream-copied
writes (`commandRecorder.cpp:200-214`). Replay of the chunk happens
during submit preparation for the same tick, before that tick can be
reported free, so the frozen lifetime contract already covers the
native callable queued after the binds in the same stream. The hazard
this design avoids: a backend that allocated its **own** set at record
time and captured it by value (compute's pool is never reset,
`renderCompute.cpp:344-386`, sets are leaked for the process) — for
draws that would need pool reset/retirement keyed to the scheduler tick,
which the frozen heap already owns. Rule: if a follow-up ever moves
descriptor binding into the backend, set lifetime must be tied to the
chunk's tick exactly as `DescriptorHeap` does, and `RecordRaw` captures
must remain trivially copyable (§4.2).

### 7.2 Dynamic-state restoration for subsequent frozen draws

`DynamicState` is scheduler-global and **diff-based**: each `Set*` only
marks its dirty bit when the value changes (`dynamicState.h:156-319`),
and `Commit` emits `vkCmdSet*` only for the dirty mask
(`dynamicState.h:96-104`). `ExecutePreparedDraw` always rewrites it from
registers and commits (`:3218-3225`) before every draw. Therefore:

- If the native arm sets viewport/scissor (or any dynamic state) itself
  — as `RecordCompositeDraw` does (`vulkanBackend.cpp:619-622`) — the
  host `DynamicState` object still believes the *previous* values are
  bound, and the next frozen draw with values equal to the stale object
  will skip re-emitting them: wrong viewport/scissor, silently.
- Under this design the native arm touches **no** dynamic state: frozen
  `dynamic_state.Commit` at `:3224` runs identically in both arms, the
  object ends in the guest-correct state, and the next frozen draw's
  diff is computed against exactly what was recorded. There is nothing
  to restore because nothing diverges.
- `BeginRendering` neither resets nor invalidates dynamic state
  (`context.cpp:56-102`); paths that need a full re-emit call
  `InvalidateDynamicState()` explicitly (e.g. present,
  `swapchain.cpp:1759`). The native arm must not call it (spurious
  re-emit is harmless but hides desync bugs during validation).

### 7.3 State leakage (pipeline / viewport / descriptors persist in the cmd buffer)

`vkCmdBindPipeline`, descriptor binds, vertex-buffer binds, and dynamic
state all persist in the command buffer until rebound. Analysis of the
frozen code's assumptions, per state kind:

- **Pipeline:** rebound unconditionally every draw (`:3568`; likewise
  mesh/compute arms rebind). A native draw binding the *same*
  `pipeline.pipeline` (adopted, never a different pipeline) leaks
  nothing: the next frozen draw rebinds its own pipeline regardless.
  This is why adoption of the identical handle (§3.5) is a correctness
  requirement, not an optimization — the backend must never substitute
  a rebuilt/equivalent pipeline.
- **Descriptors:** rebound unconditionally by `CommitBindings` every
  draw (`:3166` / `:3162`). Self-healing, provided the native arm does
  not bind extra sets (it binds none, §7.1) and does not change
  `pipeline.pipeline_layout` compatibility (adoption keeps the layout).
- **Vertex buffers:** rebound only `if (prepared.count != 0)`
  (`:2060-2064`). A no-vertex-buffer frozen draw after any draw runs
  with the stale binding still in the cmd buffer — pre-existing frozen
  behavior, harmless when the VS reads no buffers. The native arm
  changes nothing here (frozen `CommitVertexBuffers` already ran).
- **Index buffer:** bound only `if (prepared.buffer != nullptr)`
  (`:2066-2071`). The native arm binds no index buffer (non-indexed
  draw), so it introduces no stale index state; subsequent indexed
  frozen draws rebind theirs.
- **Push constants:** `CommitBindings` push data (`descriptors.cpp:5638-5641`)
  and per-draw draw-data push (`:3213-3214`) are recorded frozen in both
  arms. Note push constants are layout-scoped state: because the native
  arm binds the same layout, no cross-layout leakage arises.
- **Rendering state:** `BeginRendering` is shared (`:3566`); `EndRendering`
  at tick end (`context.cpp:104-114`) closes it identically.

Net: under §3/§4 the native draw is **state-identical** to the frozen
draw it replaces, so no restoration code is needed — the design
deliberately makes leakage a non-issue instead of adding rebind logic
that could itself desync (§7.2).

### 7.4 Adopted-pipeline lifetime

The `PipelineCache` owns every `VkPipeline`/`VkPipelineLayout`; handles
can be destroyed (cache eviction) and **reused** by the Vulkan
implementation for a different pipeline. Risks and mitigations:

- The backend must treat adoption as non-owning (§1.2): its destructor
  destroys only pipelines it created (composite/compute), never adopted
  ones. (P3B-1 as landed already guarantees this: adopted bundles are
  unregistered struct copies with `owned=false`.)
- The `RecordRaw` callable captures an adopted-handle pointer; if the
  underlying `VkPipeline` were destroyed between record and replay, the
  frozen path would have the identical hazard with its recorded
  `bindPipeline` handle (§2.2) — i.e. the cache already must not destroy
  a pipeline with pending recorded/streamed uses. The integrator must
  confirm this invariant holds for the cache's eviction path covering
  stream mode (chunks replay at submit, so the window is record→submit
  of the same tick) and state the confirmation in the integration
  commit; if it does not hold, eligibility must additionally require
  the pipeline to be non-evictable this tick, or v1 falls back to
  direct-mode-only (no stream) draws and says so.
- Adoption-cache key collisions after handle reuse are prevented by
  re-validating `(pipeline, layout, descriptor_set_layout)` from the
  live `Pipeline` object on every draw (§3.5) — a reused handle with a
  different layout misses and re-adopts; a reused handle with identical
  layout but different pipeline state (blend/raster) would still alias,
  which is why the cache is used only as a handle→wrapper memo and the
  *recorded* pipeline is always the live object's handle. (In the
  limiting case the memo could be dropped entirely and adoption made a
  pure per-draw validation; the memo exists only to give the replay
  callable a stable process-lifetime object to point at, §4.2.)

### 7.5 Broker-handle staleness

Broker handles in v1 key on guest address+size (§4.1) and are never
invalidated (both landed PoCs share this: composite registers synthetic
ranges once, `swapchain.cpp:1691-1706`; compute keys by address only,
`renderCompute.cpp:365-378`). An image destroyed and recreated at the
same address with the same size aliases the old handle — harmless in
v1 because tokens drive no barriers and no device-side operation
(§4.1), but the integrator must not "upgrade" v1 tokens to derive
barriers until the backing registration is bound to the texture cache's
image lifecycle (destroy hook → `InvalidateBackingResource`,
`resourceBroker.h:66-75`; `memoryTrackerBacking.h:102-110`).

### 7.6 Single recording stream / backend thread state

`VulkanBackend` carries host-side pass state (`in_pass_`,
`vulkanBackend.cpp:113-166`) — one logical recording stream. Compute's
doc states the same limit (`COMPUTE_POC.md` §6). Draw recording here
runs on the executor thread under `NativeDrawState.mutex` (§4.1);
`BeginPass` returning `AlreadyInPass` (concurrent/nested use) is a
refusal → frozen fallback (log the reason, §4.3 step 6), never a
retry loop.

### 7.7 Thin-path coverage (zero-native-draw risk)

Draws consumed by `TryThinDraw`/`TryThinResolvedDraw`
(`DrawAuto:3976-4001`) never reach `ExecutePreparedDraw`, so the first
native draw can only ever cover non-thin draws (in practice, draws with
vertex buffers — thin learning refuses those, `:3725-3735`). A scene
whose triangle-list draws are all thin-served yields `native_draws == 0`
and passes the pixel gate vacuously. Mitigations are built into §6.2
(counter-gated PASS) and §4.3 step 6 (per-draw logging); a follow-up may
evaluate the native arm before the thin attempts, but that requires the
pipeline-resolution work of `ExecutePreparedDraw` to move earlier and is
explicitly out of v1 scope.

## 8. Integrator checklist (in order)

1. Land/confirm the P3B-1 surface (§1.2) and add the `DrawBoundReplay`
   addendum there (backend-only; reuse `RecordGraphicsDrawImpl`
   validation). Record any name mapping vs §1.2.
2. Add `DrawEnabledFromEnv` (+ legacy alias) mirroring
   `nativeBackend.cpp:107-112`. Precedent check: the landed
   `KYTY_NATIVE_BACKEND_COMPUTE/COMPOSITE` vars are **not** in the shim
   Settings allowlist (`core/libs/prx/libSceAgcDriver/KytyShim/src/Settings.cpp:46-89`
   lists `KYTY_DRAW_ORIGINS` etc. but no `KYTY_NATIVE_BACKEND_*`); follow
   the landed precedent unless `Settings::ReportUnread` warns in the
   integrated build, in which case add `"KYTY_NATIVE_BACKEND_DRAW"` in
   sorted position.
3. Add `NativeDrawState` + `NativeDrawEnsure` (§4.1) in `renderDraw.cpp`,
   mirroring `renderCompute.cpp:301-356`; hook the env check the same
   way compute does (`renderCompute.cpp:507,520`).
4. Implement §3 eligibility + §4.3 sequence at
   `renderDraw.cpp:3568,3591-3593`; keep §4.3 step 7 fall-through.
5. Confirm the §7.4 stream-lifetime invariant for pipeline eviction
   (or restrict to direct mode and say so in the manifest).
6. Host-test the refusal matrix (each §3 item off → frozen; backend
   failure → frozen with nothing recorded) following the
   `computeBackendTest.cpp` pattern, plus one stream-mode replay test
   proving the callable is trivially-copyable-only and pass-free.
7. Run §6 validation verbatim (protocol §7); bundle evidence outside Git.
8. Follow-ups (separate decisions, not v1): indexed direct draws
   (`CommitIndexBuffer` already frozen-recorded — likely a small
   eligibility relaxation plus `RecordDrawIndexedReplay`); split-set /
   image-heap relaxation (§3.6); vertex-buffer broker attach (§4.1);
   pre-thin interception (§7.7); `SyncPoint`→timeline mapping (§4.3).

## 9. Verification performed by this workstream

Design-only: read-only inspection of `renderDraw.cpp` (full draw paths),
`renderCompute.cpp:295-547`, `commandRecorder.{h,cpp}`,
`dynamicState.h`, `pipeline/descriptors.{h,cpp}` commit paths,
`native_backend/backend/*`, `native_backend/resourceBroker/*`,
`native_backend/adapter/memoryTrackerBacking.h`, `swapchain.cpp`
composite arm, `cpOriginCapture.h`/`pm4Handlers.cpp` origin sites, and
`VALIDATION_PROTOCOL.md` §7. No build was run and no runtime/GPU
execution was performed in this stream; renderer line references are
the file content at base `9b8d9f67137a`, and §1.2/§3.5/§4.2 were aligned
mid-stream to the concurrently landed P3B-1 backend commit
`15e5f4dbb4` (`nativeBackend.{h,cpp}`, `vulkanBackend.{h,cpp}`, new
`tests/drawBackendTest.cpp`). Those files are another workstream's work
— this stream did not edit, build, or test them; the integrator
re-verifies §1.2 at implementation time (if names moved, §8 step 1's
mapping applies and the §2/§3/§4 substance is unchanged).

...[truncated 7375 chars]