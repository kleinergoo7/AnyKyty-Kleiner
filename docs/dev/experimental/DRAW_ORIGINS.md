# Draw-origin tracing (H-C3) — `TraceDraw` guest side (Workstream L2)

**Status:** guest-side instrumentation implemented; **host side not yet
implemented** (by design — integrator-owned, see §4). Nothing in this change
wires draws into the command processor, pipeline, or renderer, and no host
definition of the new symbol exists yet, so a full in-tree link has an
undefined reference until §4 lands (targeted TU compiles and stub-linked
tests pass; §5).
**Branch:** `experimental/native-backend-backend` @ `1a9db8819c` (+ this change).
**Design:** `capture design (private research archive)` §3.1 (thread the *guest* PC, captured at
the builder boundary — a host PC captured inside the submit path joins to no
dump segment) and §3.2/H-C3 (draws need the C2-analogous `TraceDraw` as a
separate reviewed change; this is that change, guest side only).

---

## 1. What changed

| File | Change |
|---|---|
| `core/libs/prx/libSceAgc/Command/include/DrawTrace.hpp` (**new**) | `Agc::Command::TraceDraw(packet, count, callerReturn)` mirroring `DispatchTrace.hpp::TraceDispatch`, plus the declaration-only host symbol `AgcDriverRecordDrawOrigin_nid_no_patch` and the expected host-ring contract (§3, also in the header comment) |
| `core/libs/prx/libSceAgc/DcbDraw/src/DrawIndexed.cpp` | 6 builders instrumented (after the packet is fully built, before `return`) |
| `core/libs/prx/libSceAgc/DcbDraw/src/DrawNonIndexed.cpp` | 2 builders instrumented (same shape) |

Not instrumented, deliberately: `SetIndexBuffer`, `SetIndexCount`,
`SetIndexSize{,_0600}`, `SetNumInstances`, `SetBaseIndirectArgs`,
`GetLodStats` — state/setup packets, not draws. Their packets still reach the
command processor with no origin record; if setup-packet origins are ever
wanted that is the submit-origin mechanism (L1), not H-C3.

## 2. The call sites

Every draw-emitting builder in `DcbDraw/DrawIndexed.cpp` and
`DcbDraw/src/DrawNonIndexed.cpp` now ends with the same two lines pattern as
the compute dispatch builders (`Cb/src/Dispatch.cpp` etc.):

```cpp
auto* packet = Agc::Command::Emit(buf, 0x27u, {...}, __func__);
Agc::Command::TraceDraw(packet, 6, __builtin_extract_return_addr(__builtin_return_address(0)));
return packet;
```

`__builtin_return_address(0)` is evaluated **in the builder body**, at the
guest-called boundary — evaluating it inside a helper would name the helper,
not the guest caller (§3.1). `TraceDraw` itself only forwards
`(packet, count, caller)`; it never writes to the packet, and the packet
returned to the guest is byte-identical to before this change.

Counts are the packet size exactly as built (dwords), cross-checked against
each builder's `*GetSize()` (bytes ÷ 4):

| Builder | Opcode(s) | Count (dw) | `*GetSize()` |
|---|---|---|---|
| `sceAgcDcbDrawIndex` | `0x27` | 6 | 24 |
| `sceAgcDcbDrawIndexAuto` | `0x2d` | 3 | 12 |
| `sceAgcDcbDrawIndexOffset` | `0x35` | 5 | 20 |
| `sceAgcDcbDrawIndexIndirect` | `0x25` | 5 | 20 |
| `sceAgcDcbDrawIndexIndirectMulti` | preamble + `0x38` + trailer | 16 | 64 |
| `sceAgcDcbDrawIndexMultiInstanced` | preamble + `0x3a` + trailer | 15 | 60 |
| `sceAgcDcbDrawIndirect` | `0x24` | 5 | 20 |
| `sceAgcDcbDrawIndirectMulti` | preamble + `0x2c` + trailer | 16 | 64 |

Env gate (in `DrawTrace.hpp`, read once via a function-local `static`, same
shape as `KYTY_COMPUTE_DISPATCH_ORIGINS`):

- **`KYTY_DRAW_ORIGINS=1`** (exactly `"1"`) enables forwarding to
  `AgcDriverRecordDrawOrigin_nid_no_patch`. Unset, `0`, `true`, anything else
  ⇒ the call is a no-op (verified in §5). Mid-process env changes have no
  effect, matching the compute precedent.

## 3. Expected host ring semantics (integrator contract)

Mirror `ComputeDispatchTrace` (`guest_gpu/command_processor/computeDispatchOrigin.h`),
generalised to draw sizes. The header comment in `DrawTrace.hpp` is the
normative short version; the full contract:

**`Record(packet, count, callerReturn)`** (called from guest builder threads):

- Same env gate (`KYTY_DRAW_ORIGINS` == `"1"`); ignore null packets and
  counts outside **[3, 16]** (the as-built range above) — never truncate.
- Direct-mapped ring keyed by **packet address** (same slot hash as compute:
  `((addr >> 2) * 0x9e3779b97f4a7c15) >> 48` over 65536 slots is the obvious
  starting point; slot count is the integrator's choice). Each slot stores
  `{packet_addr, caller_return, count, words[16]}` copied at record time.
- Slot collisions **overwrite** (last writer wins). A lost origin is dropped,
  never misattributed — this is safe only because `Capture` re-validates
  address + count + words.
- Mutex-guarded (builder threads record, CP thread captures).

**`Capture(span, submit)`** at command-processor **draw resolution**
(the draw analogue of the two `ComputeDispatchTrace::Capture` calls in
`graphicsRun.cpp`'s `DispatchDirect/DispatchIndirect`):

- Returns the stored `caller_return` **only** on exact match: slot's packet
  address == `span.data()`, slot count == `span.size()`, and all words equal.
  Any mismatch ⇒ origin `0`. Never guess (design principle: packet-word
  matching is how a builder origin survives-or-dies honestly under patching).
- `span` **must be the packet exactly as built**. For the five
  single-packet draws that is the draw packet the CP just decoded. For the
  three composite packets it is *not* the inner draw subpacket:

  | Composite builder | Layout (dword indices) |
  |---|---|
  | `...IndirectMulti` (×2, 16 dw) | `0–2` `0x79` preamble (`Header(0x79,3,4)`, `0x342`, `0xc6000005`/`0xc6000008`), `3` draw header (`0x38`/`0x2c`, count 10), `4–12` payload (9 dw), `13–15` `0x79` trailer |
  | `...IndexMultiInstanced` (15 dw) | `0–2` preamble (`0xc6000006`), `3` draw header (`0x3a`, count 9), `4–11` payload (8 dw), `12–14` trailer |

  So at draw resolution the CP handler for those opcodes must present a span
  starting **3 dwords before** the draw header it decoded, of length 16
  (resp. 15), covering preamble + draw + trailer. Presenting only the inner
  subpacket will — correctly, by exact match — never resolve. Landing
  composite resolution is optional first-slice scope (records for them are
  stored harmlessly meanwhile); the one forbidden shortcut is relaxing
  exact-match (e.g. matching a subpacket suffix) to make them fit.

**Honesty limits (inherited, design §2/§3.1):** builder-emitted draws only.
Guest code that writes PM4 inline, or patches a built packet afterwards —
via `*PatchSet*` mutators or through the packet pointer every builder
returns — produces an exact-match miss and origin `0`. That is the intended
behaviour: coverage is measured (traced draws / submitted draws), never
assumed. And even a hit names the *immediate* guest caller of the builder,
which may be a thin helper or a system-library wrapper; classification
(executable vs `libSceAgc` vs other) stays the correlator's job.

## 4. Integrator checklist (everything outside L2 ownership)

1. **Host definition, native:** `AgcDriverRecordDrawOrigin_nid_no_patch` in
   `KytyShim/src/EntryGpu.cpp` (next to
   `AgcDriverRecordComputePacketOrigin_nid_no_patch`, :972), forwarding to the
   new draw ring's `Record`. Until this exists the symbol is undefined —
   guest objects compile, links that require resolution do not.
2. **Host stub, DLL:** empty-bodied
   `AgcDriverRecordDrawOrigin_nid_no_patch` in `KytyShim/host/DllHost.cpp`
   (next to the compute stub, :500), so the DLL-host build links. Optionally
   route through a new `Api()` slot later; the compute record is a plain
   no-op there today, so parity is a no-op.
3. **Ring + capture:** `DrawDispatchTrace` (header next to
   `computeDispatchOrigin.h`) implementing §3, and `Capture` calls at CP
   draw resolution for the draw opcodes in §2's table, stamping the resolved
   origin wherever compute stamps `operation.dispatch.origin` (draw
   operations, breadcrumbs/tap joins are the integrator's design call).
4. **Env allowlist:** add `"KYTY_DRAW_ORIGINS"` to the sorted `Names` array
   in `KytyShim/src/Settings.cpp` (lexicographically between
   `KYTY_DRAW_BUFFERS` and `KYTY_DRAW_TEMPLATES`) — otherwise
   `Settings::ReportUnread` will (correctly) warn that the variable is set
   but unread by the host build. The guest-side read in `DrawTrace.hpp` does
   not consult that list; this is purely the host's bookkeeping.
   (`static_assert(is_sorted)` in Settings.cpp will catch a misplacement.)

## 5. Verification (what was actually run)

Targeted compile + stub-linked runtime smoke (harness and stub kept in
`/tmp/opencode/l2draw/`, not in the repo; no full-tree CMake build was run —
no preconfigured main-tree build dir with a `libSceAgc` target was available
in this worktree, and the tree link is blocked on §4.1 anyway):

- `c++ -std=c++20 -O2 -c` on `DrawIndexed.cpp` and `DrawNonIndexed.cpp`
  (`-Icore/libs`): **clean**. `nm` shows `U
  AgcDriverRecordDrawOrigin_nid_no_patch` in both objects, as expected
  pending §4.1.
- Smoke harness (real `Packet.cpp`/`Draw.cpp`, stub host record that copies
  the words): all 8 builders called from one function.
  - env unset / `=0` / `=true`: **0 records**, packets and cursor correct.
  - `KYTY_DRAW_ORIGINS=1`: **exactly 8 records**, counts
    `6,3,5,5,16,15,5,16` — each equal to its `*GetSize()`/4 — recorded packet
    pointer == returned pointer, recorded words == packet words, and every
    `callerReturn` inside the calling function (guest-boundary capture
    works at `-O2`, the Release-like setting that matters for
    `__builtin_return_address`). Spot-checked packet bytes unchanged
    (`DrawIndexOffset`, `DrawIndirect` against `tests/DrawSetup.cpp`
    expectations).
- Existing test `tests/DrawSetup.cpp` compiled and linked against the
  instrumented objects (+ stub): **passes with the env unset and with
  `=1`** — i.e. packet construction is unaffected in both modes.

Not verified: full emulator/`libSceAgc.so` CMake link (blocked on §4.1),
Windows/DLL-host build (§4.2), and any CP-side resolution (§4.3 does not
exist yet).
