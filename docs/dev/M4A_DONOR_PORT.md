# M4a controlled donor port — 2026-12-08

Branch: `m4a-donor-port`, isolated from `modernization/m3-m4` at
`37ed1ace12`. Donor: `upstream-anykyty/AnyKyty`
`e5477b82bfc73c71efa52cdb0f86a7d923c02e22`.

## Finding

The donor is **not** a new runaway-loop model. Its
`ir/passes/LoopGuard.*` and `RayQueryOracle.*` are byte-identical to local, and
it has no graphics/pixel loop guard. Its `Program.cpp` validation is
semantically equivalent to local (same 38 failure strings, local already has
dominance checks). The donor is a performance/memory refactor of the same
shader model.

Therefore this branch ports only the behavior-preserving donor subset. It does
**not** claim to close the M4a runaway-loop gate.

## Ported subset

| Stage | Files | Purpose |
|---|---|---|
| P1 | `ir/opcodes/ValueOpcodes.h/.cpp` | constexpr opcode metadata; keeps the runtime name table |
| P2 | `ir/Value.h/.cpp` | `SmallUseList` (24-byte inline use list) and move-aware `ReplaceUsesWith`; adapters in `ConstantPropagation`, `DeadCodeElimination`, `RayQueryTraversal` |
| P3 | `ir/passes/ResourceTracking.cpp` | empty-scalar-read early-out and non-Phi induction filter |
| P3 | `recompiler/ShaderRecompiler.cpp` | `needs_cleanup` around ray-query traversal/masked-select cleanup; all local guard knobs retained |
| P5 | `recompiler/backend/spirv/SpirvWaveSplit.cpp` | bound checks for workgroup variable/pointee/type lookups before `m_def[]` indexing |

Not ported: donor `host_gpu/**`, the shader emitters that remove wave32,
mesh-as-compute/readback, segmented mirror, reserved-DstSel, indirect-format
validation, user-clip and merged-hull control points; donor `Serialize.h`
(22-field `Spirv::Profile` vs local 25); donor `ResourceMaterialization` (its
32-bit probe bound is weaker than local's 64-bit bound); donor `Program.cpp`
(equivalent, high churn).

## Preservation

- `ir/Serialize.h`, `Spirv::Profile`, `ResourcePlan` and shader-store keys are
  untouched. The shader-store stamp still changes with the shader sources, so
  older caches are invalidated by the existing stamp mechanism.
- All local-only files remain, including `shader/meshFallback.h`.
- No new arbitrary per-lane iteration cap, truncated dispatch or fabricated
  output was added.

## Verification

Noble-chroot source tree `/work/linux-pristine`, rebuilt `kyty_gpu`:

| Gate | Result |
|---|---|
| 26 shader/recompiler/descriptor/wave/EXEC tests (`kyty_shim_recompiler_*`, `cfg_dominance`, `wave_split_codegen`, `wqm_exec_active_lanes`, `quad_live_value`, `kyty_shader_bundle`, `shader_scan`, store sources/encode/stamp) | 26/26 passed |
| `kyty_shim_shader_differential` on host Mesa 26.2.8 | passed |
| `kyty_shim_remap_replay` on host | passed |
| `kyty_shim_frame_capture_round_trip` on host | passed, 2/2 frames identical |

## Residual blocker

The M1 15-minute runtime gate is still blocked by the local runaway
pixel/compute loop behaviour. The donor does not contain the fix and an
arbitrary cap is forbidden. The remaining work is a local semantic loop model
(uniform guards, empty-walk bounds, pointer/range validation, cycle detection)
with runtime iteration; it cannot be resolved by importing this donor.

The live gate was reattempted on 2026-12-08 at `ef21edba`: the async-off
1280x720 run lost the device at 480 s after compiling `0d33b277`
(`amdgpu ring gfx timeout, soft recovered`). The prepared runtime's `app.elf`
and guest library set are produced by the separate runtime packaging tree, not
by this repository's CMake targets. Rebuilding `kyty_gpu`/the guest
PRX here does not produce a deployable `app.elf`, and executing an old app would
not validate this branch. This is recorded as a genuine environment blocker,
not as a pass.
