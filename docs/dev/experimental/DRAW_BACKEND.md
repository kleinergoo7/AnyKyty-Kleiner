# Native-backend graphics draw recording — adopted pipelines (Workstream P3B-1)

**Status:** backend draw recording implemented and host-verified; **no runtime
hookup**. Guest draws still run the frozen path in every configuration. This
workstream completes the graphics draw ops beyond the Phase 2 composite PoC,
for **caller-created guest pipelines** (existing `PipelineCache::Pipeline`
objects, which are not native-backend-owned). It deliberately does **not**
add a backend-owned `CreateGraphicsPipelineFromSpirv` for guest drawing:
guest pipelines come from `PipelineCache`, so the backend *adopts* their
handles and records with them.
**Branch/commit base:** `experimental/engine-native-backend` @ `5c636637e7`.
**Refs:** `COMPOSITE_POC.md` (Phase 2 composite precedent),
`COMPUTE_POC.md` (Phase 3 compute precedent, incl. the *Replay stream-mode
lesson), `VALIDATION_PROTOCOL.md` §7 (Phase 3 gate procedure).
**Ownership:** implementation changes are inside
`core/kyty/graphics/native_backend/backend/**` plus the new macro-guarded test
`core/kyty/graphics/native_backend/tests/drawBackendTest.cpp` (this document
excepted, per the workstream brief). `tests/CMakeLists.txt` was **not**
edited (§5). Nothing is committed.

## 1. API

All new ops are on `INativeBackend` (implemented by `VulkanBackend`), pass-
and validate-before-record like the composite/compute ops. Bundle types live
in `backend/nativeBackend.h` next to `DrawDesc`.

| Op | Semantics |
|---|---|
| `AdoptGraphicsPipeline(const GraphicsPipelineDesc&)` → `GraphicsPipelineResult` | Pure wrap of caller handles. Validates pipeline+layout non-null (`PipelineInvalid`) and caller `pipeline_state_hash != 0` (`InvalidArgument`). No device/dispatch requirement, no registration, no ownership. `set_layout`/`color_format` carried informationally. |
| `ReleaseGraphicsPipeline(GraphicsPipeline&) noexcept` | Zeroes the bundle. **Destroys nothing** — deliberately not a Vulkan destroy (see §2). |
| `BindGraphicsPipeline(cmd, bundle)` / `BindGraphicsResources(cmd, bundle, set)` | Bundle analogues of composite `BindPipeline`/`BindResources` (unchanged) and compute `BindCompute*`. Both pass-required. |
| `Draw(cmd, bundle, set, vertex_count, instance_count, first_vertex, first_instance)` | New bundle overload (the pre-existing pipeline-less `Draw(cmd, DrawDesc)` is unchanged). Records bind(GRAPHICS) → set 0 → viewport → scissor → `vkCmdDraw`. |
| `DrawIndexed(cmd, bundle, set, index_count, instance_count, first_index, vertex_offset, first_instance)` | Same one-shot with `vkCmdDrawIndexed`; `vertex_offset` is `int32_t` and recorded verbatim (negative allowed). |
| `DrawReplay(...)` / `DrawIndexedReplay(...)` | Stream-replay twins of the two bundle one-shots: identical validation/recording except the pass check is skipped (§3). |
| `MakeGraphicsTemplateKey(desc)` (pure helper) | Caller hashes/tags verbatim into a `TemplateKey`; a zero caller pass-signature resolves to the fixed `native_backend/graphics-adopted/v1` stamp. |

`GraphicsPipelineDesc` / `GraphicsPipeline` bundle: `VkPipeline`,
`VkPipelineLayout`, `VkDescriptorSetLayout`, `VkFormat color_format`,
`VkViewport`, `VkRect2D scissor`, caller hashes
(`pass_signature_hash`, `pipeline_state_hash`, `binding_schema_hash`,
`barrier_pattern_hash`), `descriptor_layout_tag`, queue family,
device/driver/feature tags+version. `GraphicsPipeline::valid()` requires
pipeline+layout only; `owned` is always `false` for adopted bundles.

**Validation (all before anything is recorded):** pass-required ops need an
active pass (`NotInPass`); null cmd (`InvalidArgument`); invalid bundle
(`PipelineInvalid`); null descriptor set (`InvalidArgument`); zero
vertex/index or instance count (`InvalidArgument`); zero viewport **or**
scissor extent in the bundle (`InvalidArgument` — negative viewport
width/height are legal Vulkan axis flips and pass); dispatch completeness
(§4). Recording order is exactly: `vkCmdBindPipeline(GRAPHICS)` →
`vkCmdBindDescriptorSets(GRAPHICS, layout, set0, count=1, dynamics=0)` →
`vkCmdSetViewport(0,1)` → `vkCmdSetScissor(0,1)` → draw/indexed-draw.

The legacy pipeline-less `Draw(cmd, DrawDesc)` still requires an active pass,
still uses the strict full `RequireDispatch()` completeness check, and still
records `vkCmdDraw` only (verified by test, §6).

## 2. Ownership rules (non-negotiable)

- `PipelineCache::Pipeline` (`pipeline_layout`, `pipeline`,
  `descriptor_set_layout`) stays owned/destroyed by the cache
  (`core/kyty/graphics/host_gpu/renderer/pipeline/pipelineCache.h:575`).
  The backend never destroys adopted handles: `AdoptGraphicsPipeline`
  registers nothing, `ReleaseGraphicsPipeline` issues **zero** Vulkan destroy
  calls (host-verified), and the `VulkanBackend` destructor only destroys
  backend-owned composite/compute pipelines as before.
- A `GraphicsPipeline` bundle is a plain struct copy. Re-adopting per draw
  is cheap and is the recommended hookup shape (viewport/scissor and the
  cache's current pipeline object can change per draw; bundles must never be
  cached across device loss or pipeline eviction/replacement).
- The descriptor set is caller-owned too: the integrator builds/commits it
  with the frozen path's machinery (the `PreparedBindings` equivalent —
  one committed `VkDescriptorSet` for set 0) and hands the handle over. The
  backend only binds it.
- `color_format` and `set_layout` in the bundle are informational: the
  recorded bind uses `layout`, and the draw ops record into an
  already-begun render pass/dynamic-rendering scope owned by the integrator,
  so no format is needed to record. They exist for the integrator's
  template/eligibility checks.

## 3. Stream-replay semantics (the compute lesson)

`RecordComputeFillReplay` exists because in stream mode the pass was
begun/ended at *record* time; replaying the recorded op later must not
re-require pass state. `DrawReplay`/`DrawIndexedReplay` follow exactly that
rule: **only** the `NotInPass` check is skipped. Every other validation
(null cmd, invalid bundle, null set, zero counts, zero viewport/scissor
extent, missing dispatch, null device) is identical and still records
nothing on failure (host-verified outside a pass, §6).

Replay-specific integrator duties the backend cannot do for you:

- Re-adopt the bundle at replay time from replay-resolved
  `PipelineCache` objects. Never serialize `VkPipeline` handles from the
  record process into a replay process — handles are process/device-local.
- The replayed sequence re-records pipeline bind + set 0 + viewport/scissor
  every draw (self-contained one-shot), so replay does not depend on
  replayed bind state surviving between stream ops.
- `BeginPass`/`EndPass` broker bookkeeping is *not* replayed by these ops;
  if the stream harness tracks ownership separately, it keeps doing so.

## 4. Dispatch completeness

One new dispatch entry: `cmd_draw_indexed`
(`VulkanDispatch::cmd_draw_indexed`, loaded by name `"vkCmdDrawIndexed"` in
`LoadVulkanDispatch`; host-verified with a fake `PFN_vkGetDeviceProcAddr`).
`cmd_set_viewport`/`cmd_set_scissor`/`cmd_draw` already existed.

New `VulkanDispatch::draw_complete()` covers only the draw-recording subset
(bind pipeline/descriptor sets, set viewport/scissor, `vkCmdDraw`) —
deliberately independent of all create/destroy entries (adopted pipelines
need no creation dispatch) and of `cmd_draw_indexed`, which only the indexed
ops additionally require (the `RecordComputeFill` bind/push precedent).
`complete()` is unchanged, so composite creation keeps its existing
strictness and existing test tables keep their meaning. Failure modes:
wrong-subset table → `MissingDispatch` recording nothing; null device →
`InvalidArgument` (both replay variants included).

## 5. Test wiring needed (not edited here — outside ownership)

Add a fourth standalone target to
`core/kyty/graphics/native_backend/tests/CMakeLists.txt`, mirroring the
compute one:

```cmake
add_executable(native_backend_draw_backend_tests
    drawBackendTest.cpp
    ../backend/nativeBackend.cpp
    ../backend/vulkanBackend.cpp
    ../resourceBroker/resourceBroker.cpp
    ../resourceBroker/commandTemplate.cpp)
target_include_directories(native_backend_draw_backend_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../.."
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../3rdparty/Vulkan-Headers/include")
target_compile_definitions(native_backend_draw_backend_tests PRIVATE NATIVE_BACKEND_DRAW_BACKEND_TEST_MAIN=1)
target_compile_features(native_backend_draw_backend_tests PRIVATE cxx_std_20)

add_test(NAME native_backend_draw_backend COMMAND native_backend_draw_backend_tests)
set_tests_properties(native_backend_draw_backend PROPERTIES
    PASS_REGULAR_EXPRESSION "native_backend_draw_backend: ok"
    FAIL_REGULAR_EXPRESSION "FAILED")
```

## 6. Verification actually performed (2026-12-09, this machine)

Sanctioned fallback (no full `kyty_gpu`/title build in this workstream):
single-TU compiles plus linked host test binaries, kyty flags
(`-std=c++20 -fno-rtti -fno-exceptions -Wall -Wextra -march=x86-64-v3
-ffp-contract=off`, includes `core/kyty` + `3rdparty/Vulkan-Headers/include`):

- `clang++` and `g++` object compiles of `nativeBackend.cpp`,
  `vulkanBackend.cpp`, `drawBackendTest.cpp` (without the test macro), plus
  `backendTest.cpp`/`computeBackendTest.cpp` against the new headers: clean.
- Linked draw test binary (macro on), clang **and** g++:
  **49 checks, 0 failures**. Covers: template-key verbatim carriage /
  determinism / sensitivity; adoption success with empty dispatch and null
  device, adoption rejections (null pipeline/layout, zero caller hash),
  null-`set_layout` tolerance; release issuing zero destroys; pass-required
  rejections for bundle `Draw`/`DrawIndexed`/`BindGraphics*`/legacy `Draw`
  (counter unchanged); *Replay* recording **outside** a pass and its
  non-pass validations still firing; every in-pass pre-record rejection
  (null cmd/set, invalid bundle, zero counts, zero viewport/scissor);
  successful non-indexed sequence
  (bind→set0→viewport→scissor→`draw(36,2,4,1)`, GRAPHICS bind points,
  recorded layout/set/viewport/scissor values, strict ordering); successful
  indexed sequence (`drawIndexed(96,3,12,-7,2)`, negative vertex offset,
  `vkCmdDraw` untouched); `BindGraphics*` success; missing-dispatch failures
  (no `vkCmdDrawIndexed` → indexed fails, non-indexed still records; no
  `vkCmdSetViewport` → both fail; empty table; null device → `InvalidArgument`)
  all recording nothing; legacy pipeline-less `Draw` still recording
  `vkCmdDraw` only; `DrawIndirect` still `NotImplemented`; pass
  acquire/release + post-`EndPass` `SyncPoint`; `LoadVulkanDispatch` fetching
  `vkCmdDrawIndexed` by name.
- Regression: existing linked `backendTest` **52 checks, 0 failures** and
  `computeBackendTest` **76 checks, 0 failures** against the new backend.

**Not run:** full `kyty_gpu`/title build, any GPU execution, `ctest` wiring
(§5), or the §7 validation procedure (requires the §3 hookup). The recording
code has therefore never executed against a driver.

## 7. Integrator checklist for CP hookup (first interception)

1. **Resolve the frozen pipeline first.** Obtain the draw's
   `PipelineCache::Pipeline*` through the existing frozen resolution
   (`GetGraphicsPipeline(...)`). Eligibility (any failure → frozen path,
   unchanged): `pipeline` and `pipeline_layout` non-null; not a mesh-compute
   pipeline; **not** `uses_push_descriptors`; **not** `split_sets` (this
   backend binds exactly set 0 — multi-set/push-descriptor draws stay frozen
   in the first hookup); a committed set-0 `VkDescriptorSet` exists from the
   prepared-bindings flow. Gating (env flag etc.) is integrator-owned; no
   draw env helper was added here (mirror `ComputeEnabledFromEnv` if wanted).
2. **Build the desc from cache-owned facts.** Handles: cast
   `pipeline->pipeline` / `pipeline->pipeline_layout` /
   `pipeline->descriptor_set_layout`. Viewport/scissor: from the draw's
   current render-area/dynamic state (the values the frozen path would set
   this draw). Hashes: `pipeline_state_hash` from the cache's pipeline-key/
   state hash (must be nonzero — adoption rejects zero rather than minting a
   colliding template), `binding_schema_hash` from the descriptor-layout
   identity, `pass_signature_hash` from pass state, plus queue
   family/device/driver/feature tags as in the composite/compute hookups.
   Then `AdoptGraphicsPipeline(desc)`; on failure fall through frozen
   (nothing recorded yet).
3. **Keep the frozen binds the backend does not do.** The bundle ops bind
   pipeline + set 0 + viewport/scissor and draw. They do **not** bind vertex
   buffers, bind the index buffer (`vkCmdBindIndexBuffer` stays
   integrator/frozen-recorded before `DrawIndexed`), begin/end the render
   pass or dynamic rendering, or record barriers. Record those around the
   backend call exactly as the frozen path does.
4. **Pass discipline.** `BeginPass` with the draw's usages (graphics stages,
   §1 broker semantics unchanged) → record integrator binds →
   `Draw`/`DrawIndexed` → `EndPass`. Any `BackendStatus` failure *before*
   recording leaves the command buffer untouched: fall through to the frozen
   path. Once the draw is recorded, commit to the native arm (do not also
   run the frozen draw). In stream/replay mode use `DrawReplay`/
   `DrawIndexedReplay` and re-adopt from replay-resolved cache objects (§3).
5. **Lifetime.** Never destroy handles through the backend; never cache a
   bundle across device loss or pipeline eviction. `ReleaseGraphicsPipeline`
   (or just dropping the copy) is the only cleanup, and it destroys nothing.
6. **Validation (protocol §7).** After wiring, run `VALIDATION_PROTOCOL.md`
   §7 verbatim with the covered-pass output compared per state; a skipped
   native draw must be logged with its exact `BackendStatus` reason, never
   fabricated; post-warmup covered-pass compiles must be 0 (guest pipelines
   are cache-created by the frozen resolution, counted as in the frozen arm).

## 8. Known limits / next steps

- `DrawIndirect` is still `NotImplemented` (unchanged; out of scope here).
- Exactly **one** descriptor set (set 0) is bound by the bundle ops;
  split-set and push-descriptor pipelines are integrator-frozen for now.
- No bound-graphics-pipeline state is kept (unlike compute's
  `bound_compute_pipeline_`): bundle ops are always explicit one-shots, and
  the legacy pipeline-less `Draw` keeps its original semantics. Concurrent
  recording on multiple threads still needs one backend per stream.
- Viewport/scissor live in the bundle, so a per-draw extent change means
  re-adopting (a struct copy; deliberately the same cost model as passing
  them per draw, without widening the op signature).
- `BindPipeline`/`BindResources` remain `CompositePipeline`-specific; the
  bundle forms are `BindGraphicsPipeline`/`BindGraphicsResources`. Push
  constants still go through the existing pass-required `PushConstants` op
  with the bundle's `layout`.
- No `SyncPoint`→timeline-semaphore mapping (unchanged from composite/compute
  PoCs); same-command-buffer ordering covers the first hookup.
