# tools/native-backend — AGC tap inventory prototype (Workstream B)

Offline prototype only. **No runtime behavior changes.** Design:
`docs/dev/experimental/AGC_TAP_DESIGN.md`.

## Run

```sh
python3 tools/native-backend/test_agc_pass_inventory.py
python3 tools/native-backend/agc_pass_inventory.py --bin stream.bin --queue 0
python3 tools/native-backend/agc_pass_inventory.py --tap-jsonl tap.jsonl \
    --reference draws=12 --reference dispatches=3
```

Exit code 1 with a `MISMATCH:` line if any `--reference` count disagrees
(the design §4 gate). Output is the §3 inventory record: op list with
offsets/provenance plus explicit unknown buckets
(`malformed`, `noncanonical`, `indirect_unreadable`, `rewind_truncated`).

## Inventory gate (L5)

```sh
python3 tools/native-backend/test_inventory_gate.py
python3 tools/native-backend/inventory_gate.py --tap tap.jsonl \
    --reference-log game.log --window last --out verdict.json
```

Consumes tap JSONL (words walked by `agc_pass_inventory`, or stamped
`ops`/`counts`) plus reference counts from a run's game.log
(`[kyty-submit-scan]` cumulative lines — the design §4.1 comparator;
generic `Draws=`/`Dispatches=` DebugCounters-style lines are parsed as
secondary) or `--reference-json`. Emits the Phase-1 verdict JSON:
per-queue draw/dispatch/barrier counts T0 vs reference, every residual
assigned to a named bucket with packet-offset evidence. Exit 0 only if
all residuals are bucketed and no completeness hard-failure is present
(stub bypass, dropped records, words missing, dw mismatch, duplicate
serials, group gaps). Spec for the remaining C++ wiring (T1 groups in
`SubmitMany`, T2 `flip_join` in `TapSubmit`, `tap_bypass_stub_hits`
stub sites) and exact integrator run commands:
`docs/dev/experimental/INVENTORY_GATE.md`.

## Future runtime wiring (spec — NOT applied in this change)

Enable with `KYTY_AGC_TAP=<path.jsonl>` (default off; an unreadable value
must disable, never throw). Hook, following the `FrameRecorder`
accept-lambda shape (EntryGpu.cpp:632), in `SubmitDescriptor` only:

```cpp
// EntryGpu.cpp, inside SubmitDescriptor, after CheckGuestRange (T0):
#if !defined(ANYPS5_KYTY_DLL)
if (auto* tap = AgcDriver::AgcTap::Active()) {          // env-gated, null when off
    tap->Submit(descriptor, queue, [&] { return Submit(commands, queue); });
    return;
}
#endif
```

plus two lite additions: a group counter in `AgcDriver::SubmitMany`
(design T1) and `FlipInfo` joins in the EOP-split loop (T2). Emission is
append-only JSONL through a preallocated ring; on overflow drop records
and count drops — never block/throw into the submit path (design §5.6).
Schema per record: design §3 (`serial, group, queue, addr, dw, frame,
caller_pc, ops, buckets, shadow_hash`). The `--tap-jsonl` mode above
already consumes that schema.
