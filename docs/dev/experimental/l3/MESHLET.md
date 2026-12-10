# L3-C4 — meshlet processing: audit + native meshlet decode module

**Status:** audit + new standalone module (`core/kyty/graphics/native_backend/
meshlet.{h,cpp}`, `backend/shaders/meshlet.comp`, `backend/meshletShaders.h`).
No existing files edited, no commit/push, no GPU/game run. Branch
`experimental/engine-native-backend` @ `3118c8fddd`.
**Method:** code audit of the mesh-as-compute path; seed-base-10 kpm
inventory; `kyty_rt_probe` (inside noble, build flock, per
`/mnt/hdd/anykyty-test/tools/README.md`) on 3 representative mesh
shaders in both probe stages; host differential test (g++, no GPU).

## 1. Headline findings

1. **There is no guest "meshlet payload decode" to replace.** The probed
   guest mesh programs are full vertex-transform/cull programs that read
   SRT buffer descriptors directly and export via `EXP` (position
   `0x0c`, mesh-specific `0x14`, parameters `0x20+`). No meshlet header
   struct, vertex-payload/index-payload split, or rebase step appears in
   any of them (§3). The native module below therefore implements the
   §15.1 Stage-3 *decode primitive for the native pipeline's own payload
   format* (headers + packed vertices + indices produced device-side by
   Stage 1/2), and the existing guest mesh-as-compute path remains the
   fallback for guest mesh draws. Asserting a guest meshlet format from
   current evidence would be fabrication.
2. **Polaris has no HW mesh path here:** `MeshAsCompute()`
   (`pipeline/shaders.cpp:1667`) = stage==Mesh && `!mesh_shader_enabled`;
   on RADV/GFX8 that is always true, so every guest mesh draw already
   runs the compute fallback + readback VS (§2).
3. **The existing fallback clamps; the native module never does.** The
   generated mesh writer clamps counts to record capacity
   (`EmitUMin…max_vertices/max_primitives`, `spirvEmitterMesh.cpp:408,412`)
   and flags `WClamped` in the record header (`meshFallback.h:37`,
   host probe at `renderDraw.cpp:3704-3747`). The L3 module follows
   Amendment 3 instead: any unproven/out-of-capacity input returns
   `false` before anything is recorded, and the shader stores nothing
   for an (unreachable-in-proven-path) invalid item.

## 2. How mesh draws currently resolve (audit)

| Step | Where | What |
|---|---|---|
| Admission | `shaders.cpp:1667` `MeshAsCompute()` | Mesh stage + no host mesh shaders ⇒ compute fallback |
| Route gate | `shaders.cpp:1808,1853,1887,1923,2247` + `pipelineLibrary.cpp:484,592` | Whole/library pipeline routes refuse mesh-as-compute (D5581); only the internal creation route builds it |
| 5581 precondition | `descriptors.cpp:5582-5591`, `ValidatePipelinePushStages` (`shaders.cpp:1671`) | `mesh_record_push` single-producer stamping; creation-time validation keeps the commit-time canary unreachable |
| Fallback prep | `PrepareMeshFallback` (`shaders.cpp:1729-1785`) | Creates `mesh_compute_pipeline` = guest mesh module compiled as GLCompute (same layout), plus generated readback VS (`EmitMeshReadbackVertex`) |
| Draw resolution | `renderDraw.cpp:3095-3135` | `mesh_active`/`mesh_task`/`mesh_as_compute` from stage module; `mesh_groups = ceil(input_prims / primitives_per_group)` |
| Record arena | `renderDraw.cpp:3659-3682` | Stream-buffer arena: 8-word control prefix (`MeshFallback::ControlWords`) + per-record blocks (`MakeLayout`, `meshFallback.h:125`) |
| Compute dispatch | `renderDraw.cpp:3713` | `dispatch(mesh_groups, instances, 1)` of the guest mesh body into record blocks; each record also carries a 16 B `VkDrawIndirectCommand` in spare header words (`WDrawVertexCount…` = words 10–13) |
| Readback draw | `renderDraw.cpp:3780-3818` | Barrier, then `drawIndirect` chunked by `maxDrawIndirectCount`; readback VS selects the block via `gl_InstanceIndex`; capacity-draw fallback if args layout unusable |
| Task path | `renderDraw.cpp:3424-3439,3899-3908` | `mesh_task` (indirect task payloads) uses `drawMeshTasksEXT` with a params block; the compute fallback explicitly does **not** emulate task payloads (`!mesh_task` in `ready`, `:3624`) |

**`groups=92` evidence** (ENGINE_FUNCTIONS Rank 4, run `input-…`):
`mesh-as-compute: first indirect readback groups=92 instances=1 records=92
max_primitives=128 corners=3 capacity_vertices=384 bytes=853792
args_stride=9280`. Arithmetic check: `args_stride=9280 B ⇒ block_words=2320
= 16 (header) + 128·7 (vertex_words) + 128·6 (primitives)`, and
`bytes = 32 (control) + 92·9280 = 853,792` ✓. So the captured draw is
92 single-primitive… groups at full 128-primitive record capacity —
92 dispatches' worth of records at 1/128 utilization, which is exactly
the allocation the native decode (§4) avoids by writing a compact
stream instead of fixed-capacity blocks (integrator's choice, §5).

**LS/GS register sourcing.** Mesh geometry config comes from
`ShaderGetInputInfoGS()` (`shader/shader.cpp:540-595`): GE control
(`primitive_group_size`/`vertex_group_size` from user config),
`m_vgtGsMaxVertOut`, `m_geNggSubgrpCntl`, GS `rsrc1/rsrc2` VGPR component
counts, fast-launch from shader stages bits 19–20; `primitives_per_group`
is the min of the three group limits (`:582-585`) and
`threads_num[0]` is rounded to the wave size. LS/HS/ES registers feed
the separate tessellation path (`PrepareTessellationPrograms`,
`:597ff`). There is no mesh-dispatch PM4 opcode in evidence
(ENGINE_FUNCTIONS §5): mesh draws ride ordinary `DRAW_*` packets.

**Seed-base-10 kpm inventory** (`PPSA38500_01.002.001.kpm`, 3042 `M`
entries): `ps` 1274, `cs` 954, **`mesh` 531**, `vs` 283. The 531 mesh
entries carry **247 unique `code=` hashes** (top hash ×4). Every mesh
entry declares the same envelope: `mt=128,1,1 mlds=128 mprim=1 mppg=1
mvpg=1 mmaxv=128 mmaxp=128 mfast` — i.e. 128-thread groups, 1
primitive/vertex per group, 128 max vertices/primitives. (Uniformity is
an inventory fact, not a bound: the module below takes all counts from
validated headers, never from these manifest constants.)

## 3. Representative mesh-shader probes

Probe limits (honest negatives): `kyty_rt_probe` accepts only
`--stage compute|pixel` (`--stage mesh` exits 64 with usage). As
`compute` every probe dies in IR translation at
`EXP target 0x14 is not valid in a compute shader` (`Attribute.cpp:79`);
as `pixel` at `position export outside a vertex processing stage`
(`ShaderInfoCollection.cpp:19`). Exit 65 both ways, no SPV emitted —
the real mesh-as-compute recompilation is the internal
`spirvEmitterMesh` path. Logs:
`/mnt/hdd/anykyty-test/tools/probe-outputs/meshlet_<hash>_{compute,pixel}.log`.

| Hash (kpm-common) | words | CFG blocks/loops | Entry behaviour (decoded RDNA2) |
|---|---|---|---|
| `f5e5fa49ca2be9f2` (×1 shown) | 340 | 22 / 0 | `DS_WRITE` lane-index scratch, `s_barrier`; SRT+16 descriptor → word0 & `0x1fffff` = index limit; indexed-vs-direct branch on `s18` bit `0x10000000`; gather via SRT+32 descriptor (idxen, `&0xffff`), else `lane < limit ? lane : 0`; MAD transform; `EXP 0x0c` pos done=1, `EXP 0x14`, `EXP 0x20` zeroed |
| `9b3fc9311ef87265` (×4, most common) | 644 | 31 / 0 | Same skeleton (SRT+48 descriptor, `s18` bit28 branch, SRT+32 gather `&0xffff`, limit `&0x1fffff`); heavier MAD transform; `EXP 0x0c/0x14` |
| `afae483e8256632c` (×1 shown) | 2340 | 44 / 4 | SRT+48 descriptor; word@+12 unpacked `&0x7f` / BFE(7,7) counts (+1 each) feeding float reciprocal path; 4 loops; `EXP 0x0c, 0x14, 0x20–0x29` (10 parameter exports) |

Common contract, and its limits:

- **Inputs:** SRT-resident buffer descriptors (various offsets:
  +16/+48 for the header/limit buffer, +32 for the gather buffer) plus
  the draw's index parameters in scalar registers. Guest *addresses*
  are runtime descriptor values — not recoverable offline, and no
  capture in evidence binds a specific guest buffer to a meshlet
  payload.
- **Loop bounds:** per-program (lane < limit, limit = descriptor word0
  masked `0x1fffff`) or the 4-loop vertex-processing structure in
  `afae…`; these are *shader-internal* bounds over SRT buffers, not a
  meshlet table. The host-side group count comes from the draw
  (`renderDraw.cpp:3119-3123`), not from the shader.
- **Outputs:** `EXP` vertex/parameter exports consumed by the mesh
  writer into record blocks (§2) — i.e. the "vertex buffer" of a guest
  mesh draw is manufactured by the recompiled guest body, not decoded
  from a payload by any separable step.

Conclusion: a native decode that *replaces* guest mesh bodies would
have to re-derive each program's transform/cull semantics (247 unique
programs) — not a decode module, and not what §15.1 Stage 3 asks for.
Stage 3's decode is the separable step *around* shader bodies in the
native pipeline: payload → device-resident vertex/index buffers.

## 4. Native design (`meshlet.{h,cpp}` + `meshlet.comp`)

Payload format (native pipeline format; integrator-proven — see §5):

```
headers[m]    = {vertex_count, triangle_count, vertex_offset_words, triangle_offset_words}  // 4 words
src vertices  = vertex_count * vertex_stride_words opaque words at vertex_offset_words
src indices   = triangle_count * corners u32 at triangle_offset_words, each < vertex_count
                (relative to the meshlet's vertex base; corners ∈ 1..4, stride ≥ 1: host push constants)
outputs       = vertices copied verbatim in meshlet order;
                indices rebased by the cumulative dst vertex-element base
```

One dispatch, Polaris form: grid `(1,1,1)`, workgroup 64 = one wave64,
looping over meshlets (the `prefixScan` single-workgroup trade: depth
O(meshlets·(verts+tris)/64), zero scratch). Per meshlet: lane 0 stages
the header in LDS (4 words); all lanes copy vertex words lane-strided;
indices decode in 64-corner LDS tiles (load tile → `barrier()` →
rebase/store → `barrier()`). Destination bases are running register
counters — no pre-scan, no layout buffer, no global scratch beyond the
output buffers and one status word. LDS = 276 B (header + scalars +
one tile); nothing limits occupancy beyond the deliberate 1-wave grid.
Single-workgroup sequencing makes the allowed identical-range in-place
pairs (src↔dst vertices, src↔dst indices) safe: disjoint ordered
elements, index tiles snapshotted before stores.

Bindings (set 0, std430 SSBOs from offset 0; push = addressing): 0
headers RO, 1 src vertices RO, 2 src indices RO, 3 dst vertices, 4 dst
indices, 5 status (1 word). Push (64 B): meshlet_count, corners,
vertex_stride_words, 6 role word-offsets, 6 role capacities (words from
offset), reserved.

### Bounds contract (Amendment 3 — invalid ⇒ `false`, never clamp)

`RecordMeshletDecode` validates before recording anything and records
nothing on any failure:

- subgroup exactly 64; all buffers non-null; all byte offsets 4-aligned;
  offset+capacity inside u32 word space; status capacity ≥ 1;
  `1 ≤ corners ≤ 4`; `vertex_stride_words ≥ 1`;
  `4·meshlet_count ≤ header_capacity_words` (overflow-checked);
- **provenance:** `count_source` must be `HostVerifiedHeaders`
  (integrator ran `ValidateMeshletHeaders` + `ValidateMeshletIndices`
  over a host mirror of this payload — both passed) or
  `HostKnownLayout` (native-pipeline-produced layout). `Unknown` /
  `DeviceHeadersUnverified` ⇒ `false` → guest mesh-as-compute fallback.
  Descriptor `num_records` values are capacities, never counts, unless
  equality was captured (integrator's proof, as in `prefixScan.h`);
- aliasing: accessed ranges (headers precise; payload roles to their
  capacities — conservative, the desc carries no per-meshlet extents)
  must be disjoint per buffer, except the two identical-range in-place
  pairs when that buffer serves no other role. Partial overlap ⇒ `false`;
- `meshlet_count == 0` (proven) ⇒ records nothing, returns `true`.

`ValidateMeshletHeaders` proves per meshlet (division-form checks, no
u32 overflow): `vertex_offset + vertex_count·stride ≤ src_vertex_cap`,
`triangle_offset + triangle_count·corners ≤ src_index_cap`, and the
cumulative dst vertex-word/index totals ≤ dst capacities — capacities
derived from **real buffer byte sizes** by the integrator.
`ValidateMeshletIndices` proves every index `< vertex_count` of its
meshlet with the offending (meshlet, corner) reported.

Defence in depth: `meshlet.comp` re-checks each header against the
pushed capacities and each index against `vertex_count`. An invalid
item stores **nothing** (no clamp, no substitution, no hole-filling)
and lane 0 sets the status word to 1. In the proven path this is
unreachable; status==1 after a dispatch means the payload raced its
host validation — discard outputs and fall back (§5).

## 5. Integration recommendation (for main)

1. **Hook point:** the §15 Stage-3 native pipeline, where Stage-1/2
   outputs (`argsGen` count words, visibility compaction lists) are
   already device-resident in broker buffers — i.e. at native-pipeline
   record time, *not* inside guest mesh draws. There,
   `count_source = HostKnownLayout` legitimately holds: the pipeline
   that wrote the payload knows every count, and the integrator still
   runs `ValidateMeshletHeaders/Indices` over the broker-side layout
   record (or the host mirror) before `RecordMeshletDecode`.
2. **Guest mesh draws stay on the existing path** (`renderDraw.cpp:3592`
   mesh-as-compute + readback) until a capture proves a guest buffer
   matches this payload format (headers + packed vertices + indices
   with the §4 semantics). §3 shows the probed programs are not such a
   payload. Do not hook `MeshAsCompute` admission to this module; the
   5581 single-producer stamping gate (`descriptors.cpp:5582`) is
   about the guest fallback's pipeline layout and is untouched by a
   standalone native pipeline/record.
3. **Consumers:** dst vertex/index buffers feed a plain indexed draw
   (or a native draw template) with counts = `MeshletTotals`
   (`dst_vertex_elems`, `dst_index_words`); the integrator owns the
   post-dispatch barrier (`SHADER_WRITE → SHADER_READ|INDEX_BUFFER|
   INDIRECT` as applicable) exactly as for any recorded compute.
4. **Shadow mode first:** record into scratch dst buffers, compare
   byte-exact vs `MeshletSerialReference` over the same host mirror,
   and check status==0; only then flip the consumer. PM4-elimination
   counter (Am.6) increments per native Stage-3 dispatch.
5. **Known v1 limits (documented, fallback-safe):** single-workgroup
   serialisation across meshlets (throughput trade, §4); packed
   single-buffer payloads sharing one VkBuffer across roles are
   rejected by the conservative capacity-range overlap rule (use
   distinct broker buffers per role, the §15 shared-buffer design);
   `mesh_task` indirect expansion is out of scope (as in the existing
   fallback).

## 6. Verification

- **Host differential test** (`/mnt/hdd/anykyty-test/tools/meshletHostTest.cpp`,
  g++ `-std=c++20` against repo `meshlet.cpp`, no GPU):
  `MeshletSerialReference` (validate-whole-payload-first) vs
  `MeshletHostModel` (wave64/LDS-tile mirror):
  deterministic edges (41 cases: meshlets {0,1,2,3,4,5}, strides
  {1,2,3,4,7,16}, corners {1,2,3,4}, counts incl. 0/1/64/65/128/129 and
  exact 64-corner tile boundaries, gapped offsets) +
  **2000 randomized valid payloads** — outputs byte-identical;
  **12 targeted invalids + 500 randomized corruptions** — reference
  returns `false` writing nothing (sentinel-untouched), model returns
  `false`; `Validate*` location/capacity checks; fake-dispatch record
  checks (valid ⇒ exactly barrier+bind+push+`dispatch(1,1,1)` with
  push words matching the desc; every reject class ⇒ zero recorded calls;
  zero-meshlet proven ⇒ no-op true).
  **Result: PASS (2591 checks, 0 failures)** —
  `/mnt/hdd/anykyty-test/tools/meshletHostTest.log`.
  (Two test-harness bugs found en route — builder emitting triangles
  for a 0-vertex meshlet, and a push-word index expectation — were in
  the test, fixed and re-run; the module was unchanged.)
- **Shader:** `glslangValidator -V --target-env vulkan1.3 -Os`
  (host glslang 11:16.6.0, same family as `prefixScanShaders.h`),
  2330 SPIR-V words embedded in `backend/meshletShaders.h`.
  `spirv-val` is not installed on the host; validation is by successful
  glslang compile + the noble build's pipeline creation path (runtime).
- **Build:** `kyty_gpu_bundle` under noble flock — **PASS**
  (`Building CXX object …/native_backend/meshlet.cpp.o`, ThinLTO
  pre-link, `inner_kyty_gpu_bundle_exit=0`, no errors) —
  `/mnt/hdd/anykyty-test/phase8-20261208/integration/l3c4-build.log`.
  The new `.cpp` is picked
  up by the existing `GLOB_RECURSE …/graphics/*.cpp CONFIGURE_DEPENDS`
  (`core/kyty/CMakeLists.txt:285`); no CMake edit needed or made.

## 7. Evidence pointers

- Code: `meshlet.{h,cpp}`, `backend/shaders/meshlet.comp`,
  `backend/meshletShaders.h`; conventions: `prefixScan.{h,cpp}`,
  `argsGen.{h,cpp}`.
- Probes: `/mnt/hdd/anykyty-test/tools/probe-outputs/meshlet_<hash>_{compute,pixel}.{log,spv}`.
- Inventory: seed-base-10 `PPSA38500_01.002.001.kpm` (531 mesh / 247 unique).
- Existing path: `renderDraw.cpp:3095-3135,3592-3853`;
  `pipeline/shaders.cpp:1667,1729-1785`; `shader/meshFallback.h`;
  `shader/shader.cpp:540-595`; `pipeline/descriptors.cpp:5582`.
- Prior: ENGINE_FUNCTIONS.md Rank 4 (§5); NATIVE_BACKEND_PLAN.md §15.1
  Stage 3; MESH_AND_REDUCTIONS (5581 precondition).
