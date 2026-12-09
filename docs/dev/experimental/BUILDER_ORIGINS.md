# Builder-origin tracking for guest caller-PC recording (Workstream L1)

**Status: STOPPED at the ownership boundary — no call site instrumented.**
This workstream owns `core/libs/prx/libSceAgc/**` only. The actual submit
funnels are **not** in libSceAgc; they are in
`core/libs/prx/libSceAgcDriver/Submit/src/*.cpp` (the `libSceAgcDriver`
SHARED target, which also compiles the KytyShim host sources). Per the L1
task rule ("if builders are in libSceAgcDriver Submit (host shim), STOP and
report that instead of editing host code"), no host file was edited.
Delivered instead: a ready-to-wire, env-gated header in our tree
(`core/libs/prx/libSceAgc/Command/include/SubmitTrace.hpp`, mirroring
`DispatchTrace.hpp`) plus this handoff spec for the libSceAgcDriver owner.
**Branch:** `experimental/native-backend-backend` @ `1a9db8819c` (+ later docs
commits). Nothing committed/pushed by this workstream.

---

## 1. Verified funnel map (where addr+dw_num actually exists)

Searches run over `core/libs/prx/libSceAgc/**` for `SubmitDcb`,
`SubmitMultiDcbs`, `SubmitAcb`, `SubmitCommandBuffer`, `AgcDriver::Submit`,
`Packet{…}` construction: **no submit entry point exists there.** The only
`submit`-named export in libSceAgc is `sceAgcSetSubmitMode`
(`Misc/src/Suspend.cpp:16`, a mode setter). libSceAgc builders
(`Cb`, `DcbFlow`, `Acb`, `DcbDraw`, `DcbState`, `Patch`) only `Emit`/`Allocate`
sub-packets into a guest `CommandBuffer` cursor and return the cursor; they
never hand a `Packet` descriptor to a submit NID.

The submit funnels (all guest-called `APS5_VABI` exports, all in
`libSceAgcDriver`, verified 2026-12-09) are:

| # | Export | File:line | Descriptor |
|---|--------|-----------|------------|
| S1 | `sceAgcDriverSubmitDcb` / `…AgrSubmitDcb` | `Submit/src/Dcb.cpp:160,169` | `const Packet*` arg → `AgcDriver::Submit(packet, 0)` |
| S2 | `sceAgcDriverSubmitMultiDcbs` / `…AgrSubmitMultiDcbs` | `Submit/src/Dcb.cpp:165,174` | arrays → `AgcDriver::SubmitMany(…, 0)` |
| S3 | `sceAgcDriverSubmitAcb` | `Submit/src/Acb.cpp:13` | `const Packet*` arg, queue 0x20.. |
| S4 | `sceAgcDriverSubmitMultiAcbs` | `Submit/src/Acb.cpp:21` | arrays → `SubmitMany` |
| S5 | `sceAgcDriverSubmitCommandBuffer` | `Submit/src/CommandBuffer.cpp:17` | `const Packet*` arg, queue = `*(u32*)(ctx+4)` |
| S6 | `sceAgcDriverSubmitMultiCommandBuffers` | `Submit/src/CommandBuffer.cpp:28` | arrays → `SubmitMany`, queue from ctx |
| — | `AgcDriver::SubmitMany` (shared loop) | `Submit/src/Dcb.cpp:17-33` | constructs `Packet{addresses[i], sizes[i], 0, {}}` at :29 per element |
| — | `AgcDriver::Submit` → `SubmitDescriptor` (T0) | `KytyShim/src/EntryGpu.cpp:776,730` | T0 tap + `CaptureSubmitOrigin` ring match here |

Other `Packet` constructions feeding T0, **outside** these exports:
`AgcDriverSubmitGraphics_nid_postfix` (EntryGpu.cpp:786-788, used by the
DLL bridge and by libSceGnmDriver's merged DCB+CCB stream,
`libSceGnmDriver/Export.cpp:390,393`), `libSceJobManager` (calls
`sceAgcDriverSubmitAcb`, so it passes through S3), and host tools
(`FrameReplay.cpp:712-713`, fuzzer).

## 2. Why no libSceAgc-internal call site can work (coverage argument)

The T0 ring (`RecordSubmitOrigin`/`CaptureSubmitOrigin`,
EntryGpu.cpp:673-696) matches only on **exact address + exact dword count +
first 8 words** of the submitted descriptor. At libSceAgc builder-emit time:

1. **Address is wrong.** `Emit` returns a pointer to a sub-packet at some
   offset inside the command buffer, not the buffer base the guest later
   submits. Ring slot key = sub-packet address ≠ descriptor address.
2. **Count is wrong/unknown.** The final `dw_num` is only known when the
   guest stops appending and calls a submit export. Builders see only their
   own 3–5-dword packet (cf. `TraceDispatch(packet, 5, …)` in
   `Cb/src/Dispatch.cpp:14`).
3. **Head words are unstable.** Guest code (and our own
   `libSceAgc/Patch/*PatchSet*` mutators) may rewrite the buffer after
   building. A record made at emit time would mismatch at T0 — which the
   ring handles honestly (origin dropped, `caller_pc=0`), so emit-time
   recording would produce near-zero matches while looking instrumented.
   That is precisely the dishonest-coverage failure DUMP_CAPTURE_DESIGN
   §2 rule 4 forbids ("builders are discovery only; coverage is measured,
   never assumed").

Conversely, at S1–S6 the guest RA is available: these exports are called
directly by guest code, so `__builtin_extract_return_addr(__builtin_return_address(0))`
evaluated **in the export frame** (exactly as `Cb/DcbFlow/Acb Dispatch.cpp`
do today) is a guest VA. Evaluated one frame deeper (inside
`AgcDriver::SubmitMany` or `SubmitDescriptor`) it becomes a host/libSceAgcDriver
PC — the §3.1 defect the compute-origin precedent exists to avoid. This
frame placement is the one non-obvious requirement of the handoff patch.

## 3. Proposed patch for the libSceAgcDriver owner (fewest central points)

New header (already delivered in our tree):
`core/libs/prx/libSceAgc/Command/include/SubmitTrace.hpp` —
`Agc::Command::TraceSubmit(packet, count, callerReturn)`, gated on
`KYTY_AGC_TAP` presence (non-empty), identical in shape to
`TraceDispatch` (next to which it sits). Include path is reachable from
libSceAgcDriver via `${LIBS_INCLUDE_DIR}`.

Single submits (S1, S3, S5) — one line each, before `AgcDriver::Submit`:

```cpp
// sceAgcDriverSubmitDcb / sceAgcDriverAgrSubmitDcb (Dcb.cpp:160,169)
Agc::Command::TraceSubmit(packet->addr, packet->dw_num,
    __builtin_extract_return_addr(__builtin_return_address(0)));
AgcDriver::Submit(packet, 0);
```
Same form in `sceAgcDriverSubmitAcb` (Acb.cpp:13, after the queue check)
and `sceAgcDriverSubmitCommandBuffer` (CommandBuffer.cpp:17, after arg
validation). Null/zero descriptors are already rejected downstream
(`SubmitDescriptor` throws/returns); `RecordSubmitOrigin` also no-ops on
null/0, so no extra guard is needed, but recording after validation keeps
the ring free of junk entries.

Multi submits (S2, S4, S6) — the guest RA must be captured **in the export
frame** and threaded to the per-element loop; capturing inside
`SubmitMany` would record a host PC. Minimal change: add a
`std::uint64_t guestCallerReturn` parameter to `AgcDriver::SubmitMany`
(Driver.hpp declaration + Dcb.cpp:17 definition), pass
`__builtin_extract_return_addr(__builtin_return_address(0))` from each
multi export, and inside the loop at Dcb.cpp:29-30:

```cpp
const Packet packet{addresses[i], sizes[i], 0, {}};
Agc::Command::TraceSubmit(packet.addr, packet.dw_num,
    reinterpret_cast<const void*>(guestCallerReturn));
AgcDriver::Submit(&packet, queue);
```
(Or, with zero signature change: record each element in a small loop in
each multi export before calling `SubmitMany` — duplicates validation
loops; the parameter form is preferable. Owner's choice.)

`Packet` fields used: `addr`/`dw_num` per `core/libs/SceTypes.hpp`
(`{uint32_t* addr; uint32_t dw_num; uint8_t flags; uint8_t reserved[3]}`).

## 4. Remaining bypass paths (even after the handoff patch lands)

| Path | Origin available? | Note |
|------|------------------|------|
| GNM merged stream (`AgcDriverSubmitGraphics_nid_postfix`, EntryGpu.cpp:786) | **No guest PC** | Caller is libSceGnmDriver host code; `__builtin_return_address(0)` there is a host VA. T0 records `caller_pc_source:"unavailable"`. Needs a GNM-side builder trace (separate stream) if GNM titles matter. |
| DLL bridge (`ANYPS5_KYTY_DLL`) submit path | Same as above | Same postfix entry; no guest frame on host stack. |
| Guest inline PM4 (no libSceAgc builders) calling S1–S6 | **Yes** | Recording uses the descriptor, not builder history — inline-built buffers get origins too. This is the main advantage of submit-entry recording over builder recording. |
| Guest calls submit, then patches buffer before T0 capture | Recorded, then **dropped at match** | Head-word mismatch ⇒ `caller_pc=0`, by ring design (honest). Window is tiny (record→submit is synchronous back-to-back). |
| Ring collisions (65536 slots, hash of addr) | Occasionally overwritten | Same as compute ring precedent; mismatch ⇒ dropped, never guessed. |
| Stubs: `SubmitMultiCommandBuffersDirect`, `SubmitToHDRScopesACQ`, `SubmitToRazorACQ`, `SubmitReprojectionAcb` (Unimplemented.cpp) | No submit occurs | If a title calls them, submits bypass T0 entirely; AGC_TAP_DESIGN §5.4 stub-hit counter still applies. |
| Host tools (FrameReplay, fuzzers) calling S1/S3 | Host PC recorded | Harmless; correlator classes non-executable PCs as unknown, and runs with tools are not promotion evidence. |

Coverage expectation (to be measured, per DUMP_CAPTURE_DESIGN §2.4):
fraction of T0 submits with `caller_pc != 0` should be ≈ fraction of
submits arriving via S1–S6 with guest callers whose head words survive to
T0. Anything landing in `libSceAgc*` dump segments is **not** C-evidence
(INTERCEPTION_MAP promotion rule: caller-PC stability counts only for PCs
in executable segments; P+C+R required before any layer-1 hook).

## 5. Verification performed

- Funnel search: exhaustive `grep` over `libSceAgc/**` (Submit*,
  `AgcDriver::`, `Packet{`, `dw_num`) and over `core/` for
  `sceAgcDriverSubmit*` — results in §1. T0 ring read at
  EntryGpu.cpp:654-696, :700-728, :979-982 (read-only; not edited).
- `SubmitTrace.hpp` compile/logic checked standalone (see L1 report):
  syntax-only compile plus a stubbed-link run confirming the
  `KYTY_AGC_TAP` gate (unset/empty ⇒ no call; non-empty ⇒
  `AgcDriverRecordSubmitOrigin_nid_no_patch` invoked with the given
  packet/count/PC). The header is **not yet included by any TU** — by
  design (STOP branch). Full `libSceAgc` target build was not run: no
  TU changed, and no build directory is configured in this checkout.
- No commits/pushes. Working tree additions are exactly the header and
  this document.
