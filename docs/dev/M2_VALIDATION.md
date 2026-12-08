# M2 acceptance evidence — 2026-12-08

Status: **implementation and host/unit acceptance improved; live-frame capture
still blocked by the title's warm-up loops.**

## Changes in this batch

- Sparse-bind records: `FrameSparseBindRecord`, renderer-observed guest-range
  bind/unbind emission from the mirror binder, and explicit unobserved/remap
  flags.
- Accurate Vulkan device identity in `capture.json`: vendor/device/driver IDs,
  API version, queue family, device type, subgroup size, pipeline-cache UUID,
  capabilities and driver strings.
- Remap-safe memory: guest allocation generation detection, fresh snapshot
  after a remap, remap boundary records, and strict replay refusal to cross a
  remap without a valid post-remap snapshot.
- Indirect dispatch/draw input source range and resolved launch shape.
- Reference-output comparison: reference hashes in `expected.references` and
  replay-side per-reference hash/pixel comparison with live/synthetic source
  separation.
- Hooks wired in `KytyShim/src/EntryGpu.cpp` (device identity) and
  `renderer/cache/guestMirror.cpp` (sparse bind/unbind).

## Verification

Environment: RX 580 / RADV POLARIS10, Mesa 26.2.8, host (128 GiB sparse VA),
`KYTY_GUEST_MIRROR=0`.

| Gate | Result |
|---|---|
| `agc_frame_capture_filter` | passed (standalone and ctest) |
| `kyty_shim_frame_capture_round_trip` | passed; `frames_compared 2`, `pixels_identical 1.000000`, `max_channel_diff 0`, `reference_source:"live"`, `remap_boundaries 0` |
| `kyty_shim_shader_differential` | passed (`capture report, identical twin output, changed input detected`) |
| `capture.json` | `device` is the RX 580 identity; `device_identity` has vendor/device/driver/UUID/capabilities; `expected.references` has two hashes |

The live round-trip capture directory is private evidence under
`<data-disk>/anykyty-test/capture-rt`; it is outside Git.

## Still open

- The live GTA VI warm-up does not reach a flip; full-frame live capture and
  strict replay still depend on the M4a shader-model/runtime work.
- The current synthetic/host round-trip is a complete 2-frame replay with
  reference outputs, but it is not a title frame.
- Windows validation is compilation/static only; no Windows execution.

## Next gate

After M4a, capture a complete title frame at a flip, replay it strictly on the
same device, compare reference outputs, and verify a changed backend fails the
comparison.
