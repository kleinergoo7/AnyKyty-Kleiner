# tools/rage-native — AGC tap inventory prototype (Workstream B)

Offline prototype only. **No runtime behavior changes.** Design:
`docs/dev/experimental/AGC_TAP_DESIGN.md`.

## Run

```sh
python3 tools/rage-native/test_agc_pass_inventory.py
python3 tools/rage-native/agc_pass_inventory.py --bin stream.bin --queue 0
python3 tools/rage-native/agc_pass_inventory.py --tap-jsonl tap.jsonl \
    --reference draws=12 --reference dispatches=3
```

Exit code 1 with a `MISMATCH:` line if any `--reference` count disagrees
(the design §4 gate). Output is the §3 inventory record: op list with
offsets/provenance plus explicit unknown buckets
(`malformed`, `noncanonical`, `indirect_unreadable`, `rewind_truncated`).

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
