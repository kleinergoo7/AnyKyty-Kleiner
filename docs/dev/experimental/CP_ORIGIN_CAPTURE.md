# CP origin capture at draw/dispatch resolution (Workstream P3-B)

**Status:** implemented, logging-only, env-gated. Branch
`experimental/native-backend-backend` @ `5b39b8ac` (+ this change, uncommitted).
**Design:** `DRAW_ORIGINS.md` §3–4 (host contract + integrator checklist),
`capture design (private research archive)` §3.1/§3.2. This change is checklist item §4.3's
capture calls (the ring and host/guest recorders already existed:
`KytyShim::Entry::RecordDrawOrigin/CaptureDrawOrigin` in
`KytyShim/src/EntryGpu.cpp`, guest `TraceDraw` in `DrawTrace.hpp`).

## Sites

All capture is in `core/kyty/graphics/guest_gpu/command_processor/`:
the helper in the new `cpOriginCapture.h`, called from the PM4 handlers in
`pm4Handlers.cpp` immediately before the existing `cp.Draw*/cp.Dispatch*`
resolution call. No `renderDraw.cpp` site was needed or touched, and no
operation/breadcrumb field is stamped (logging-only first slice).

| PM4 handler | Opcode(s) | Span presented | As-built packet |
|---|---|---|---|
| `CpOpDrawIndex` | `0x27` | `{buffer-1, 6}` | 6 dw |
| `CpOpDrawIndexAuto` | `0x2d` | `{buffer-1, 3}` | 3 dw |
| `CpOpDrawIndexOffset` | `0x35` | `{buffer-1, 5}` | 5 dw |
| `CpOpDrawIndirect` | `0x24`/`0x25` | `{buffer-1, 5}` | 5 dw (first packet only, see limits) |
| `CpOpDrawIndirectMulti` | `0x2c`/`0x38` | `{buffer-4, 16}` | composite 16 dw |
| `CpOpDrawIndexMultiInst` | `0x3a` | `{buffer-4, 15}` | composite 15 dw |
| `CpOpDispatchDirect` | `0x16` len 5 | `{buffer-1, 5}` | 5 dw |
| `CpOpDispatchIndirect` | `0x16` len 4 / len 3 | `{buffer-1, 4}` / `{buffer-1, 3}` | 4 / 3 dw |

`buffer` is the handler's payload pointer (header at `buffer-1`), the same
convention the existing compute capture uses (`CpOpDispatchDirect` already
passed `{buffer-1, 5}`). For draw/dispatch opcodes the CP loop passes the
guest packet pointer through unchanged (`StageIndirectRegisters` only
stages `SET_*_REG_INDIRECT` packets), so packet-address identity — which
exact match requires — is preserved from builder to CP.

Composite rule (DRAW_ORIGINS §3): `IndirectMulti`/`IndexMultiInstanced`
handlers present the span starting **3 dwords before the draw header**
(`buffer-4`), covering `0x79` preamble + draw packet + `0x79` trailer.
Inline PM4 without that preamble presents a span whose address/count/words
do not match any builder record and correctly misses (origin 0). The helper
never dereferences the preamble itself; `CaptureDrawOrigin` only reads
words after an address+count slot match.

## Semantics

- **Draw:** gated on `KYTY_DRAW_ORIGINS=1` (exactly `"1"`, cached bool).
  Calls `KytyShim::Entry::CaptureDrawOrigin(span)` (declared in
  `cpOriginCapture.h`; definition pre-exists in `EntryGpu.cpp`, external
  linkage, linked into both the native driver and `kyty_gpu_dll`).
  Exact match only: caller VA returned on address+count+words match,
  else 0, counted as unmatched. Never guessed.
- **Compute:** gated on `KYTY_COMPUTE_DISPATCH_ORIGINS=1` via the existing
  `ComputeDispatchTrace::Enabled()`. `ComputeDispatchTrace::Capture` was
  already called in `graphicsRun.cpp` `DispatchDirect/DispatchIndirect`
  for `operation.dispatch.origin` (breadcrumbs); that capture is unchanged
  and remains authoritative. The CP handlers make a second, read-only
  lookup solely for this log line/counters (`GetShCtx().cs_regs.data_addr`
  supplies the shader key; `DispatchDirect` sets the same dirty flag
  immediately after, so no new side effect).
- **Logging:** matched caller VA logged at most once per distinct
  `(caller, cmd_id, size)` for draws and once per `(caller, shader)` for
  compute: `[cp-origin] draw cmd=… size=… caller=…` /
  `[cp-origin] compute cmd=… shader=… caller=…`. Unmatched resolutions are
  counted, never logged (no spam).
- **Counters:** `matched/unmatched` per kind in
  `CpOriginCapture` atomics. No periodic-summary site exists inside the
  owned `command_processor/` files (the 1024-sequence summary hook is in
  `graphicsRun.cpp`, outside this stream), so one summary line is logged
  when the combined capture count reaches 1000:
  `[cp-origin] summary after 1000 captures: draw matched=… unmatched=… compute matched=… unmatched=…`.
- **Off means off:** with its env var unset/not `"1"`, each path is a
  single cached-bool check — no ring lookup, no counter, no log, no
  behavior change. On mismatch (patched/inline packets), behavior is
  identical too; only the counter moves.

## Limits

- Builder-emitted packets only (DRAW_ORIGINS §3 honesty limits): inline
  guest PM4 and post-build `*PatchSet*` mutations miss by design.
- `CpOpDrawIndirect` coalescing: when the handler merges back-to-back
  `0x24/0x25` packets into one run/multi call, only the **first** packet's
  origin is captured/counted; the swallowed packets are not resolved
  individually at CP.
- `CpOpDrawIndexMultiInst` with `instance_count == 0` still counts as a
  resolution attempt (capture runs before the existing skip).
- A hit names the immediate guest caller of the builder, which may be a
  thin helper or `libSceAgc` wrapper; executable-vs-library classification
  stays the correlator's job (DUMP_CAPTURE_DESIGN §3.1).
- Composite spans are presented unconditionally for `0x2c/0x38/0x3a`
  handlers (the CP handler has no packet offset within the submit to
  guard on); safety rests on `CaptureDrawOrigin` reading words only after
  an address+count match, same as the pre-existing `{buffer-1, …}` compute
  spans at a submit-buffer start.
- Dedup sets grow with distinct matched `(caller, template/shader)` pairs
  only — bounded in practice by builder call sites × opcodes/shaders.

## Verification

Build (noble via `noble-run.sh`, binds incl.
`noble-linux-pristine:/work/linux-pristine`, under
`flock …/noble-linux-pristine/build.lock`):

```
ninja -C /work/linux-pristine/core/kyty kyty_gpu_bundle   # 7/7 OK (pm4Handlers.cpp.o recompiled)
ninja -C /work/linux-pristine libSceAgcDriver             # 12/12 OK — full link resolves
                                                          # KytyShim::Entry::CaptureDrawOrigin (T in EntryGpu.cpp.o,
                                                          # U in pm4Handlers.cpp.o, identical mangling)
```

Honest notes: the bundle target alone does not link-resolve the new
reference (archive + partial ThinLTO prelink), hence the extra
`libSceAgcDriver` link above. The first `libSceAgcDriver` attempt hit a
transient clang crash in the unrelated `native_backend/tests/backendTest`
TU (built fine in the bundle step and on retry); the retry linked clean.
No runtime/GPU execution was run in this stream: matched-log lines and
counters still need a guest run with `KYTY_DRAW_ORIGINS=1` /
`KYTY_COMPUTE_DISPATCH_ORIGINS=1` to observe end to end.
