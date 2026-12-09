# AGC submit tap — discovery design (Workstream B, Phase 1)

**Status:** design + offline prototype; no runtime wiring in this change.
**Branch:** `experimental/native-backend-backend` @ `e79ca78584`. Frozen reference
`modernization/m3-m4` @ `559b861423` untouched (original renderer, shader
compiler, PM4 path, pipeline cache).
**Plan:** `docs/dev/NATIVE_BACKEND_BACKEND_PLAN.md` §3.1 layer 2, §4 Phase 1:
"Pass list matches reference draw/dispatch/barrier counts".

The tap is a **discovery mechanism**: it records what the guest submitted,
before PM4 generation, and reconstructs AGC-level operations. It must not
become a second general-purpose PM4 renderer (plan §3.1). Anything it cannot
reconstruct is recorded as an explicit unknown bucket, never guessed.

## 1. Verified submit funnel (where PM4 generation begins)

All installed submit entry points converge on one function:

```
sceAgcDriverSubmitDcb / AgrSubmitDcb            Submit/src/Dcb.cpp:160,169   queue 0
sceAgcDriverSubmitMultiDcbs / Agr…MultiDcbs     Submit/src/Dcb.cpp:165,174   → SubmitMany(:17)
sceAgcDriverSubmitAcb / SubmitMultiAcbs         Submit/src/Acb.cpp:13,21     queue 0x20..
sceAgcDriverSubmitCommandBuffer                 Submit/src/CommandBuffer.cpp:17  queue = *(u32*)(ctx+4)
sceAgcDriverSubmitMultiCommandBuffers           Submit/src/CommandBuffer.cpp:28  → SubmitMany
        │  all call AgcDriver::Submit(Packet*, queue)   Execution/include/Driver.hpp:16
        ▼
AgcDriver::Submit  KytyShim/src/EntryGpu.cpp:664 ── AgcDriverSubmitGraphics_nid_postfix(:674)
        │                                            (DLL bridge + libSceGnmDriver merged path;
        │                                             constructs Packet{cmd,dw,0} itself)
        ▼
KytyShim::Entry::SubmitDescriptor  EntryGpu.cpp:620–638
        │  flags==0, queue ∈ {0} ∪ [0x20,0x58), dw_num>0, CheckGuestRange(addr, dw*4)
        │  FrameRecorder::Submit(packet,queue,accept) if capturing, else Submit()
        ▼
KytyShim::Entry::Submit(commands,queue)  EntryGpu.cpp:459  EOP-flip split, then
        ▼
GuestGpu::Submit / SubmitCompute  graphicsRun.h:47–48  ← PM4 generation (frozen path) begins
```

Two facts drive the whole design:

1. **`SubmitDescriptor` is the only point covering every path.**
   `AgcDriver::Submit` alone misses `AgcDriverSubmitGraphics_nid_postfix`
   (EntryGpu.cpp:674), which the DLL host (`KytyShim/dll/DllBridge.cpp:334`)
   and the GNM driver (`libSceGnmDriver/Export.cpp` `SubmitLocked`:
   DCB+CCB merged via `MergeEngines`, then one `AgcDriverSubmitGraphics`
   call per merged buffer) use. A tap in `SubmitMany` or in any single
   `sceAgcDriverSubmit*` export would silently miss those streams.
2. **The stream the tap sees differs from the stream PM4 execution sees.**
   `Entry::Submit` (:459) splits a submission at EOP-flip `RELEASE_MEM`
   tokens (`FindEopFlipPoints`, `EntryPure.cpp:113`) and injects a
   synthesized flip packet between segments (`SubmitFlipPacket` :446).
   Reference counters count the post-split stream (`SubmitWords` calls);
   the tap at `SubmitDescriptor` sees the pre-split guest stream plus,
   via tap point T2 below, the flip payloads. The inventory must state
   which stream it counted (see §4).

`Packet` is `{uint32_t* addr; uint32_t dw_num; uint8_t flags; uint8_t reserved[3]}`
(`core/libs/SceTypes.hpp:2432`). `flags != 0` is rejected today
(EntryGpu.cpp:621), so there is no hidden flag state to capture.

### 1.1 Tap points (exact)

| ID | Location | Records | Required? |
|----|----------|---------|-----------|
| **T0 (primary)** | `KytyShim::Entry::SubmitDescriptor`, EntryGpu.cpp:630, after `CheckGuestRange`, before the `FrameRecorder::Active()` branch | queue, `dw_num`, guest addr, full dword span, submit serial, coarse wall clock, caller return address (see §2) | **Yes — the only mandatory tap** |
| T1 (grouping) | `AgcDriver::SubmitMany` Submit/src/Dcb.cpp:17 and the `queue_context+4` decode in CommandBuffer.cpp:20/32 | multi-submit group id + index; otherwise T0 sees N unrelated submits and cannot tell one `SubmitMultiDcbs(count=8)` from 8 submits | Yes, lite: one counter increment per `SubmitMany` call |
| T2 (flip/EOP) | `AgcDriverSubmitFlip_nid_postfix` EntryGpu.cpp:749, `AgcDriverReserveEopFlip{,At}` :770/:788, and the split loop in `Entry::Submit` :489 | `FlipInfo{handle,index,mode,argument}` joined to the EOP token; CPU-flip path is *not in the guest stream at all* | Yes — flips are otherwise invisible or payload-less |
| T3 (frame boundary) | `AgcDriverSuspendPoint_nid_postfix` :681; boundary predicate :495 (`queue==0 && (eopPoints \|\| HasFlipPacket)`) | suspend points; the exact `NoteFrameSubmitted` boundary rule the reference uses | Yes (read-only observation) |
| T4 (builders, discovery only) | `libSceAgc` `sceAgcDcb*`/`sceAgcAcb*`/`sceAgcCb*` (242 exports under `core/libs/prx/libSceAgc/{DcbDraw,DcbState,DcbFlow,Acb,Cb}`) + `*PatchSet*` mutators | semantic arguments, e.g. `sceAgcDcbDrawIndirectMulti(buf, dataOffset, countIndirect, maxCountOrCount, countAddress, stride, modifier)` | No — see §5 risk 1 |
| T5 (GNM engine split) | `libSceGnmDriver` `SubmitLocked` (~Export.cpp:380) | DCB/CCB boundary destroyed by `MergeEngines` before T0 | Only for GNM-path titles |

T0 mirrors the existing `FrameRecorder` precedent exactly: recorder is
invoked as `recorder->Submit(descriptor, queue, [&]{ return Submit(...); })`
(EntryGpu.cpp:632) — observe-then-`accept()`. The tap must follow the same
shape: **record, then call the existing `accept` unchanged; never consume,
rewrite, or delay the stream.** When disabled (default) T0 is one predictably
untaken branch on an already-validated span.

### 1.2 Register shadow: there is none to reuse

`sceAgcDriverSetupRegisterShadow` / `sceAgcDriverGetRegShadowInfo{,Agr}`
(Export.cpp:36,41,96) are `NotImplemented` stubs (the `Get*` variants return
`0x8A6D0003` on null, then fall into `NotImplemented_nid_no_patch`). No host
register shadow exists on the AGC-driver side today.

The actual register shadow lives inside the frozen PM4 path:
`CommandProcessor`'s `HW::Context/UserConfig/Shader` state
(`GpuRegisterState`, `command_processor/gpuOperation.h:25`), mutated by the
`SET_CONTEXT_REG/SET_SH_REG/SET_UCONFIG_REG/SET_BASE/CLEAR_STATE` handlers.
There is already a **read-only precedent for replaying a stream into a
throwaway shadow**: `ScanSubmission` (`command_processor/submitScan.cpp:227`)
walks a submission with a shadow `CommandProcessor&`, applies only the
register-class handlers (`Packet()` :128), recurses into indirect buffers
(depth ≤ 4, budget 2²² dwords, readability checks :91–114), and reports
`{draws, dispatches}` (`submitScan.h:30`) without touching execution.

**Design rule:** the tap's register shadow is a second consumer of that
pattern — replay register-class packets into accumulated state
(CB/DB bases, shader register ranges, resource bases) to annotate draws,
*by calling the same handlers on a shadow processor or by accumulating the
raw register writes*. It must not reimplement PM4 semantics. Phase 1 needs
only hashes of the accumulated register ranges at each draw/dispatch
(pass signature input, §3), not resolved pipeline state.

## 2. State available at T0 (before PM4 generation)

| Available | Source | Notes |
|---|---|---|
| queue id (0 = graphics, 0x20–0x57 = compute) | `SubmitDescriptor` arg | validated range EntryGpu.cpp:622 |
| guest address + `dw_num`, mapped-checked span | `Packet`, `CheckGuestRange` :629 | bytes are guest-authoritative *now*; guest may patch them after submit ("ahead" execution already assumes this — `SubmitAhead.cpp`) |
| pending EOP flip tokens + payloads | `state().eopFlips`, cf. `FrameCapturePendingEopTokens()` EntryGpu.cpp:654 | join via T2 |
| registered video-output handles | `state().outputs` :285 | flip target validation set |
| frame number | `Gpu().GetFrameNum()` **only if `GpuStarted()`** | tap must not force-start the GPU (prestart is async, EntryGpu.cpp:555); record `frame=null` pre-start |
| submit serial / ordering | new atomic at T0 (+T1 group id) | needed: concurrent queue threads interleave |
| caller return address | **not captured today** — capture `__builtin_return_address(0)` at T0/T1 | precedent: `AgcDriverRecordComputePacketOrigin_nid_no_patch` (EntryGpu.cpp:860) already threads a caller PC for compute origins; this is the cheapest RAGE-call-site hint layer 2 can offer layer 1 |
| user markers | in-stream: `SQ_THREAD_TRACE_USERDATA_2` internal packets tagged `0xc1…` push / `0xc0…` set / `0xc2…` pop (emit: `sceAgcDriverUserDataWrite*`, Dcb.cpp:126–140; recognised: `AgcIsInternalDataPacket`, EntryPackets.cpp:126) | marker *names* are inline data in following dwords; decode at reconstruction, not capture |
| reference counters (for validation, §4) | `Common::DebugCounters` (`Draws, DrawInstances, IndirectDraws, Dispatches, QueueSubmits`, `core/kyty/common/debugCounters.h:12`) + frame-profile `counts` (`tools/frame-profile.py`) | read at frame boundaries (T3), not per submit |

**Not available at T0:** resolved shader/pipeline identity (requires shadow
replay of SH-register writes + shader registration table), resource-object
identity (guest *addresses* only; no broker until Phase 0.5), indirect-buffer
*contents* reliably (may be GPU-written: `submitScan.cpp:100–112` checks
`MayFaultOnGpuRead`/`TextureGpuModified`/`IsMapped` and stops
`Unreadable`), indirect *counts* (count-address memory races GPU execution;
reference clamps `count_addr` moments before issuing, `graphicsRun.cpp:3251`),
predication outcomes (COND_EXEC/SET_PREDICATION are GPU-side conditions).

Consequence: T0 records **words + addresses + symbolic references**
(count address, indirect address), and reconstruction marks every derived
value with its provenance class: `immediate` (in-stream dword),
`snapshot` (CPU read at T0, may be torn/stale), or `unresolved`.

## 3. Operation reconstruction model

Walk Type-3 packets (`PacketWords`: `((hdr>>16)&0x3fff)+2`, Type-2 = 1 word;
`EntryPure.cpp:80`), mirroring `submitScan.cpp` walk rules (canonical-header
filter, `IT_REWIND` terminates the walk, indirect depth/budget). Opcode names
per `Execution/include/Pm4Opcodes.hpp`; handlers per `pm4Handlers.cpp`.

| Reconstructed op | PM4 source | Confidence / rule |
|---|---|---|
| `Draw` | `DRAW_INDEX_2 0x27`, `DRAW_INDEX_OFFSET_2 0x35`, `DRAW_INDEX_MULTI_INST 0x3A`, `DRAW_INDEX_AUTO 0x2D`, `DRAW_INDIRECT 0x24`, `DRAW_INDEX_INDIRECT 0x25`, `DRAW_INDIRECT_MULTI 0x2C`, `DRAW_INDEX_INDIRECT_MULTI 0x38` | immediate; indirect variants record args address + count-address symbolically. Canonical headers only (`0xc0032400` etc. as in submitScan:170) — non-canonical forms go to `noncanonical` bucket, not silently counted |
| `Dispatch` | `DISPATCH_DIRECT 0x15` (xyz+mode), `DISPATCH_INDIRECT 0x16` | immediate / symbolic args address |
| `Barrier` | `ACQUIRE_MEM 0x58`, `SURFACE_SYNC 0x43`, `EVENT_WRITE 0x46`, `EVENT_WRITE_EOP 0x47`, `EVENT_WRITE_EOS 0x48`, `RELEASE_MEM 0x49`, `MEM_SEMAPHORE 0x39`, `CONTEXT_CONTROL 0x28`, `PFP_SYNC_ME 0x42` | immediate; record kind + engine/gcr fields. (CONTEXT_CONTROL handler is unimplemented in the reference — pm4Handlers.cpp:991 — tap records it, does not reinterpret) |
| `Copy` | `COPY_DATA 0x40`, `CP_DMA 0x41`, `DMA_DATA 0x50`, `WRITE_DATA 0x37` | immediate |
| `Resolve` | **no dedicated opcode.** Inference: a `SURFACE_SYNC`/`EVENT_WRITE_EOP` pair enclosing CB/DB register transitions (HTILE/DCC/CMASK bases via `SET_CONTEXT_REG`) | **inferred, low confidence** — emitted as `ResourceTransition{kind=resolve?, evidence=[...]}`; never counted as a proven resolve until layer-1 confirms semantics |
| `Flip` | synthesized NOP-type packet `0xc004105c`, 6 dwords (`FlipPacketHeader`, VideoOutput.hpp:18; decoded EntryPackets.cpp:49) **or** T2 `FlipInfo` (CPU flip / EOP token) | immediate via T2 join; `RenderingWait` `0xc0021018` (4 dw) recorded as `WaitRendering` |
| `ResourceTransition` | `SET_CONTEXT_REG/SET_SH_REG/SET_UCONFIG_REG/SET_BASE/CLEAR_STATE` writes to CB/DB/shader ranges in the shadow (§1.2), bracketed by barriers | derived from shadow diff between consecutive draws; record register range + old/new hash, not full values |
| `Marker` | USERDATA internal packets (§2) | push/set/pop stack; name decoded from inline payload when present |
| `IndirectBuffer` | `INDIRECT_BUFFER 0x3F` (4-word and 14-word AGC forms), `INDIRECT_BUFFER_CNST 0x33`, `COND_EXEC 0x22`, chained bit (`body[2]>>20`) | recurse when CPU-readable (submitScan `Buffer()` rules); else `indirect_unreadable` bucket. Ops under `COND_EXEC`/predication: `conditional=true`, counted separately |
| `Rewind`, `WaitRegMem 0x3C/0x93`, `SetPredication 0x20` | as named | `IT_REWIND 0x59` ends the walk for that submit (submitScan:49) — remainder is **not** counted and goes to `rewind_truncated` bucket with byte offset |

**Pass grouping.** A *pass* in the inventory is a maximal run of ops on one
queue between pass boundaries: marker push at depth 0→1, a `Barrier` that
follows a draw/dispatch on the same queue, queue switch, or frame boundary
(T3). Pass signature = hash(queue, marker stack, shadow CB/DB register
hashes at first draw, op-kind sequence). This is deliberately weaker than
plan §3.4's template key (that needs Phase 0.5 broker + pipeline state);
Phase 1 only needs stable grouping to compare against reference counts.

**Per-submit inventory record** (one JSONL line; this is also the prototype
tool's output schema, §6):
`{serial, group, queue, addr, dw, frame, caller_pc, ops:[{kind, opcode, offset_dw, conditional, provenance, args…}], buckets:{…}, shadow_hash}`.

## 4. Matching reference counts (Phase 1 gate)

The gate ("pass list matches reference draw/dispatch/barrier counts") is
checkable only if both sides count the *same stream with the same rules*.
Three reference sources exist, in increasing fidelity for this purpose:

1. **`ScanSubmission` counts** (`submitScan.h:30`): pre-execution, same
   viewpoint as T0, canonical-header filtered. **Primary comparator.**
2. **`DebugCounters`** (`Draws/Dispatches/IndirectDraws/QueueSubmits`):
   post-split, post-clamp execution counts. `IndirectDraws` counts expanded
   instances (`graphicsRun.cpp:3262`), `QueueSubmits` counts post-EOP-split
   segments. Expect systematic deltas; the tap inventory must *explain*
   them via its buckets (EOP-split segments added at T2/T3; indirect
   expansion factor recorded symbolically), not match them directly.
3. **Frame-profile `counts`** (`tools/frame-profile.py`, meta-declared keys):
   per-frame aggregates of (2) plus defect counters. Used for the
   frame-window rollup check only.

**Counting rules for the tap (must match submitScan):** count a draw only
on canonical headers; indirect-multi counts as **1 draw op** (expansion is
provenance `symbolic`, never a fabricated number); dispatches likewise;
barriers reported by kind (reference has no single barrier counter — the
Phase-1 comparison for barriers is tap-vs-submitScan-walk, both derived
from the same opcode table, so it validates the walker, and T2/T3 validate
flip/frame boundaries against `NoteFrameSubmitted`).

**Gate procedure:** run reference build with tap enabled (logging only) on
a fixed capture window; compare per-submit tap counts vs a submitScan pass
over the same recorded spans (offline tool, §6). Gate passes iff for every
submit: `draws`, `dispatches` equal, and every source of residual
difference is a named bucket (`conditional`, `indirect_unreadable`,
`rewind_truncated`, `noncanonical`, `budget`) with at least one concrete
packet offset. Any bucket may be non-zero only with that evidence attached;
an unexplained delta fails the gate. Frame-window rollup then checks
`QueueSubmits` delta == number of T2 EOP-split points in the window.

## 5. Risks

1. **Inline AGC builders in guest code (highest risk to layer-2→1.** Guest
   RAGE code need not call `libSceAgc` builders at all: it can write PM4
   dwords inline, keep patch templates, and mutate them later
   (`sceAgc*PatchSet*` mutators exist precisely for this). A builder-level
   tap (T4) therefore *undercounts silently*. Mitigation already in design:
   T0 is authoritative for bytes; T4 is discovery-only and its coverage is
   measured (builder-emitted submits / T0 submits), never assumed.
   Conversely, void `CommandBuffer* buf` builders return a cursor the guest
   may also write directly — builder tap cannot even guarantee it sees the
   final bytes.
2. **Missing semantics at layer 2.** No pass names, no resource objects, no
   shader identity, no resolve opcode, predication/indirect counts resolved
   on-GPU. The inventory can prove *shape* (op sequences, boundaries,
   register hashes) but not *intent*. Layer-1 interception (plan §3.1) must
   begin where intent is needed: pass identity, resource lifetime, resolve
   meaning. Concretely: layer 2 ends at "stable pass signature + op
   sequence + boundary evidence"; the first RAGE-level hook candidate is a
   signature whose marker/shadow-hash recurs in captures *and* whose guest
   call site (caller PC from T0, §2) is stable across runs — that is
   stream C's interception map (private research archive) to confirm, not this tap to assert.
3. **Stream mutation after submit.** Guest patches buffers post-submit
   (ahead-execution assumes it). T0 snapshots must be taken synchronously
   in `SubmitDescriptor` (the span is already validated there); any async
   copy-out races the guest. Same reason the prototype (§6) works on
   captured bytes only.
4. **Unimplemented driver surface.** Register-shadow exports are stubs
   (§1.2); `sceAgcDriverSubmitMultiCommandBuffersDirect`,
   `SubmitToHDRScopesACQ`, `SubmitToRazorACQ`, `SubmitReprojectionAcb`
   (Unimplemented.cpp) are also stubs — if a title calls them, submits may
   bypass T0 entirely via paths not yet implemented. The tap adds a
   counter for stub hits during discovery runs so a bypass is visible as
   `tap_bypass_stub_hits > 0`, not as a mysteriously short inventory.
5. **GNM merge (T5).** DCB/CCB separation and the synthesized frame-start
   packet (`libSceGnmDriver` SubmitLocked) are invisible at T0; inventories
   from GNM titles will show one merged graphics stream. Acceptable for
   Phase 1 counts; wrong granularity for layer-1 candidates.
6. **Cost/feedback.** T0 runs on the guest submit thread under
   `state().gate`. Recording is append-only to a preallocated ring with a
   drop counter; **on overflow the tap drops its own records, never blocks
   or throws into the submit path** (contrast `FrameRecorder`, which may
   throw). A dropped-record counter > 0 invalidates the run for gate
   purposes (§4) — that is the honest failure mode.
7. **Capture hygiene.** Spans contain guest game data. Tap output stays
   outside Git like existing captures (plan §2); CI validation uses
   synthetic streams only (§6 tests).

## 6. Prototype (this change, no runtime wiring)

`tools/native-backend/agc_pass_inventory.py` — standalone Python (stdlib only)
implementing exactly the §3 walk + §4 counting rules over:

- a raw little-endian dword stream (`--bin file --queue N`), and
- tap JSONL once runtime wiring lands (`--tap-jsonl file`, schema §3:
  re-aggregates and applies the §4 gate against submitted reference counts
  given as `--reference draws=D dispatches=D …`).

Indirect buffers are *not* dereferenced from raw bins (no guest memory);
they are recorded as `IndirectBuffer` ops with the `indirect_unreadable`
bucket — the same honest outcome as submitScan on GPU-written buffers.
`tools/native-backend/test_agc_pass_inventory.py` covers synthetic
draw/dispatch/barrier/flip/marker/indirect/rewind/conditional streams.
`tools/native-backend/README.md` specifies the future C++ wiring
(env flag `KYTY_AGC_TAP=<path>`, default off; hook at T0+T1+T2 only) so the
runtime change, when made, is a reviewed ~30-line addition following the
`FrameRecorder` accept-lambda shape — explicitly **not** made here, because
Phase 0.5 (ResourceBroker) has not landed and Phase 1 validation (§4) can
be completed offline against existing `aps5-frame-*` captures
(`FrameRecorder` Submit records already carry addr+dw per research/09)
and `GraphicsDbgDumpDcb` dumps (EntryPackets.cpp:88).

Validation performed for this prototype: unit tests pass; walker agrees
with `submitScan.cpp` counting rules by construction (same canonical
headers, same opcodes, §3 table) — the runtime gate in §4 remains to be run
against a real capture once the T0 hook is wired.
