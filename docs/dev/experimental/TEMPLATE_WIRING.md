# Validated template persistence wiring (Workstream TPL)

Status: backend wiring implemented and host-tested; **not yet called from
any production path**. `VulkanBackend` gains an *optional* template store;
with no store configured every operation behaves exactly as before. The
hookup sites (`swapchain.cpp`, `renderCompute.cpp`, `renderDraw.cpp`) are
integrator-owned and are **not** edited here — the checklist at the end is
the spec for that follow-up.

## What is wired

| Piece | File |
|---|---|
| In-memory store holder `TemplateStore` (`Upsert` append/replace by `TemplateKey`, `Find`, `SaveToDisk`/`LoadFromDisk` over the existing free functions) | `production/templateStore.{h,cpp}` |
| Binding-requirement helpers `MakeCompositeBindingRequirement` / `MakeComputeBindingRequirement`, `MakeCompositeCommandTemplate` / `MakeComputeCommandTemplate`, stage constants `kCompositeBindingStage` / `kComputeBindingStage` | `backend/nativeBackend.{h,cpp}` |
| `VulkanBackend::SetTemplateStore(TemplateStore*, path, recompiler_stamp = 0)`, save-on-create, record-time validation | `backend/vulkanBackend.{h,cpp}` |

The on-disk format and load-time stamp validation are unchanged
(`production/templateStore.h` header): a loaded template is a *recipe*,
never a blindly replayed command buffer, and is always re-validated
against the live broker before use.

### Binding expectations

Both backend-owned layouts have exactly one descriptor (set 0 / binding 0):

| Pipeline | Kind | Stage | Access | Required owner | Offset / view |
|---|---|---|---|---|---|
| Composite | combined sampled image (`combined_image_sampler`) | `FragmentShader` | `Read` | `SharedRead` | 0 / 0 |
| Compute fill | storage buffer (`storage_buffer`) | `ComputeShader` | `ReadWrite` | `Native` | 0 / 0 |

`BindingRequirement` has no stage field; the stage is encoded in the key's
`binding_schema_hash` and in the pass `UsageDeclaration`. The constants
above name the stage a pass usage must declare for record-time validation
to find the binding. `expected_handle` defaults to invalid (schema-only);
a concrete handle pins `backing_id` + `generation`, and whoever seeds one
must set `format_tag` to the backing resource's format (the helper's
descriptor-kind tag is a schema tag, not a resource format).

### Save behavior (pipeline creation)

On `CreateCompositePipeline` / `CreateComputePipeline` **success**, if a
store is configured the backend builds the schema template from the desc
(`Make*CommandTemplate`) and upserts it:

- replace-by-key: a pre-seeded template with an equal `TemplateKey` and a
  concrete (valid) expected handle for the same binding name keeps its
  handle/offset/format/view/access/required-owner and `template_version`
  across the schema save — seeding a concrete template before creation is
  therefore the way to pin a resource generation;
- if a store path is configured, the whole store is rewritten to disk
  under the configured recompiler stamp (tmp + rename, via
  `SaveTemplateStore`). A disk failure does **not** fail pipeline
  creation; the result is kept in `LastTemplateStoreSave()` for the
  integrator to log/check.

### When validation runs

Validation is a **host record-time** gate, always before the first Vulkan
command of the op is recorded. A mismatch returns `BrokerFailure` with the
first mismatch described (`DescribeMismatch`, e.g.
`RecordComputeFill: template validation failed: binding 'set0.binding0.storage_buffer' (index 0): StaleGeneration expected='40:1' actual='40:2'`)
and **records nothing** — no partial binds, no entry barrier.

| Op | Validation |
|---|---|
| `RecordCompositeDraw` | Pass-scoped. Stored template for `pipeline.template_key` (fail-closed `BrokerFailure` if the store is configured but has none) validated against the active pass: the binding's dynamic handle/access/format are built from the pass usage declared at `kCompositeBindingStage` (a missing such usage is `MissingBinding`), then `ResourceBroker::ValidateTemplate` checks key fields, handle/generation, backing existence, required owner and access. |
| `RecordComputeFill` (pass twin) | Same, with `kComputeBindingStage`. |
| `RecordComputeFillReplay`, `DrawReplay`, `DrawIndexedReplay` | **Never.** Stream-replay twins run after `EndPass` (e.g. `renderCompute.cpp` captures a `RecordRaw` lambda between `BeginPass`/`EndPass`); there is no pass state to validate against and the stream record is trusted because validation happened at host record time before it was captured. Integrators must therefore keep using the pass-scoped record call (or an equivalent host-time validation) before emitting a stream record — see checklist. |
| `DrawBoundReplay` / `DrawIndexedBoundReplay` | Only when a **concrete** template is stored for a **backend-owned** composite pipeline: validated at this host record time with the template's own expectations as dynamics, so the registry check reports a bumped/vanished generation (`StaleGeneration`/`UnknownResource`). `required_owner` is dropped for this check (ownership was checked against the pass at record time; at replay no owner is held). Guest/adopted pipelines and schema-only templates keep the old behavior. |

Schema-only vs concrete: a schema-only template (the default saved at
creation) is instantiated from the *current* pass usage before validation,
so key drift, access/owner mismatches and unknown/vanished backing
resources are still caught, but **no generation is pinned** — only a
concrete template (seeded as above, or loaded from disk) can reject a
generation bump. This is inherent: pipeline creation does not know which
resource will be bound.

Format checking: for concrete templates the dynamic format tag comes from
the live backing store (`QueryResource`), so a seeded `format_tag` that
disagrees with the backing resource fails `FormatMismatch`. For
schema-only templates the expectation is instantiated from the backing
resource, so the format check is tautological there (documented
limitation; the backend has no other format source for a descriptor set).

## Failure semantics summary

| Situation | Result |
|---|---|
| No store configured (`SetTemplateStore` never called or called with `nullptr`) | Old behavior, byte for byte. |
| Store configured, pass record op, no template for the pipeline key | `BrokerFailure`, nothing recorded (fail closed). |
| Template mismatch (key/handle/generation/owner/access/format/backing) | `BrokerFailure` naming the first `MismatchReason`, nothing recorded. Caller must rebuild/re-seed the template; falling back to the frozen path is the integrator's existing pattern (e.g. swapchain falls through when `RecordCompositeDraw` fails). |
| Disk save failure at creation | Pipeline creation still succeeds; see `LastTemplateStoreSave()`. In-memory store is updated regardless. |
| Store path empty | In-memory only; no disk writes. |
| Stream-replay ops | No template validation (record-time only, see above), except the `DrawBoundReplay` concrete-template registry check described above. |

## Integrator checklist (spec only — not done here)

1. **Construct the store + path once per backend instance**, next to the
   existing backend construction, and call `SetTemplateStore` *before*
   creating pipelines (creation is what saves templates):
   - Composite: in `Swapchain::NativeCompositeEnsure()`
     (`presentation/window/swapchain.cpp`, backend built ~line 1700,
     pipeline created ~line 1733). The store object must live in
     `NativeCompositeState` next to `backend` (borrowed pointer; must
     outlive the state's backend use). Path: from an env override, e.g.
     `KYTY_NATIVE_BACKEND_TEMPLATE_STORE` (unset = in-memory only), else a
     stable per-user cache path; pass `ShaderStoreBuildStamp()`
     (`pipeline/pipelineCache.h`) as the recompiler stamp. At ensure time,
     `LoadFromDisk(path, expectations)` with expectations built from the
     same `device_tag`/`driver_tag` strings the desc already uses
     (`vendor:{:x} device:{:x}` / `vendor:{:x} driver:{:x}`) and the
     desc's `feature_set_tag/version`; on failure log and continue with an
     empty store (templates are re-saved at creation).
   - Compute: same shape in `NativeComputeEnsure()`
     (`host_gpu/renderer/renderCompute.cpp` ~line 346/354, state at
     ~line 302). Env gate: only when `KYTY_NATIVE_BACKEND_COMPUTE` is on.
   - `RenderContext` owns the shared broker stack both sites borrow
     (`GetNativeBroker()`); if the integrator wants one store shared by
     both arms, construct it there beside the stack and hand each backend
     the same `TemplateStore*` (note: one disk file then holds both
     pipelines' templates; their `device_tag`/`driver_tag` /
     `feature_set_*` must agree or load-time stamp validation rejects the
     whole file — the two arms currently use different default feature
     tags, so either align them or keep separate files).
2. **Seed concrete templates where a single resource is pinned**, before
   pipeline creation: build with `MakeCompositeCommandTemplate(desc,
   handle)` / `MakeComputeCommandTemplate(desc, handle)`, set
   `bindings[0].format_tag` from the backing resource info, `Upsert` into
   the store. Composite: the swapchain's single `src_handle` (binding 0 is
   the sampled source; the per-image dst handles are the render target,
   not binding 0). Compute: see the multi-resource limitation below —
   prefer schema-only there until the store key grows a resource
   dimension.
3. **Keep host record-time validation on the stream path**: in
   `renderCompute.cpp` the fill is captured with `RecordRaw` between
   `BeginPass`/`EndPass` and replayed via `RecordComputeFillReplay`. For
   validation to run, the host-time code must record through the
   pass-scoped `RecordComputeFill` (or otherwise validate) before
   capturing the stream record; if it returns `BrokerFailure`, fall back
   to the frozen fill for that call and do not emit the stream record.
   Same principle for any future `RecordCompositeDraw` stream capture.
4. **Do not expect `DrawBoundReplay` validation for guest pipelines**:
   `renderDraw.cpp`'s bound draws use PipelineCache-owned pipelines, which
   have no backend-stored template; they keep today's behavior. Wiring
   them needs a registration step (adopted pipeline key + concrete
   bindings) that does not exist yet — follow-up, not done here.

## Known limitations / not wired

- **One template per pipeline key.** `TemplateKey` carries no resource
  identity, so a concrete template pins exactly one resource. The compute
  fill arm serves many dst buffers through one pipeline (per-address
  handle map in `renderCompute.cpp`); a concrete pin would reject every
  other buffer. Use schema-only templates there (generation pinning
  unavailable) or extend the key/store with a resource dimension
  (future work).
- **Adopted graphics pipelines** (`AdoptGraphicsPipeline`, bundle
  `Draw`/`DrawIndexed` and their replay twins) are not template-validated;
  no binding requirements are derived for guest descriptor layouts.
- **`Dispatch`/`DispatchIndirect`/`RecordComputeDispatch*`** (pipeline-less
  or non-fill compute recording) are not validated; only
  `RecordComputeFill` is.
- **No load at backend construction**: `SetTemplateStore` does not read
  the disk file. Loading (with stamp expectations) is the integrator's
  step via `TemplateStore::LoadFromDisk` before seeding/creating.
- **Thread synchronization split.** `TemplateStore` is synchronized
  internally (mutex): `Upsert`/`FindCopy`/`SaveToDisk`/`LoadFromDisk` and
  the `templates()` snapshot may be called concurrently from any threads.
  The one escape is `Find()`: its pointer is valid only until the next
  `Upsert()`/`LoadFromDisk()` on any thread — copy the pointee immediately,
  or prefer `FindCopy()` across threads. The backend fields are still
  single-threaded-init: `template_store_`/`template_store_path_`/
  `template_store_stamp_` (and `last_template_save_`) are unsynchronized,
  so call `SetTemplateStore` once at backend construction, before any
  pipeline creation or recording on any thread, and do not reconfigure
  them concurrently with recording. Mutating the store itself via
  `Upsert` concurrently with recording is safe.
- Disk save failures are surfaced only via `LastTemplateStoreSave()`;
  the backend itself logs nothing.

## Tests & build verification (honest status)

- New standalone test `tests/templateWiringTest.cpp` (58 checks): helper
  schema/stage/access/owner expectations; store-absent old behavior
  (including a generation bump recording successfully with no store);
  save + disk round-trip through backend creation for both pipeline kinds
  (seeded concrete compute handle/format/version preserved across the
  schema save; loaded templates verbatim; wrong device stamp rejected);
  validate-pass for concrete compute and schema-only composite;
  generation-bump `StaleGeneration` rejection with zero recorded calls for
  `RecordComputeFill` and for `DrawBoundReplay`; the replay twin recording
  without re-validating; fail-closed missing-template behavior and
  `SetTemplateStore(nullptr, ...)` restoring old behavior.
- Existing suites re-run green after the change (manual single-binary
  clang++ builds, system compiler, host only): backend (52), compute
  backend (76), draw backend (49), production (86), resource broker (116).
- **Not run:** any noble/full `kyty_gpu` build, the standalone CMake
  target for the new test (deliberate: `tests/CMakeLists.txt` is outside
  this workstream's ownership — the target to add is spelled out in the
  test file header), or any GPU execution. First real build is the next
  normal configure (the `kyty_gpu` glob already picks up
  `production/templateStore.cpp` and the edited backend TUs; the new test
  TU is macro-guarded empty there, verified with a syntax-only compile
  without the macro).
