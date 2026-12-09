# M2 acceptance evidence — 2026-12-08

Status: **host/unit acceptance improved; live title-frame capture remains blocked
by the warm-up loops (M4a).**

## Calls format 4

The capture/replay format is now **calls format 4** (`aps5-frame-calls 4`).
Format 4 adds the ShaderCapture indirect fields at `values[26..28]` and a fifth
argument word for indexed indirect draws. A v3 reader can still open the stream
because the call decoder is unchanged, but it must not interpret those indices
as indirect data. `capture.json` records `"calls_format":4`.

## Changes in this batch

- **Remap-safe snapshots:** every `Snapshot` chunk carries its memory group.
  Replay restores exactly one snapshot group at load (group 0 for a
  remap-free capture) instead of restoring every overlapping snapshot. The
  writer snapshots the new backing group before writing the remap boundary
  marker; a failed snapshot sets `memory_complete:false` and leaves no marker
  describing a snapshot that does not exist.
- **Strict and non-strict remap policy:** strict replay accepts any number of
  increasing, group-tagged remaps. It loads group 0 (the implicit initial
  state), then at each `RemapSnapshot` Memory call clears that group's Range
  extents, restores the group's snapshot and applies its later deltas. Range
  chunks carry their group so an all-zero page in a new backing is cleared
  rather than retaining the previous group's bytes. Untagged, duplicate,
  non-increasing or multi-boundary captures without group tags are refused;
  `memory_complete:false` is refused. Old v3 single-remap captures fall back
  to the newest snapshot in non-strict mode only.
- **Sparse-bind safety:** the guest-mirror binder hook now queues sparse events
  under a dedicated mutex and returns immediately. The recording thread writes
  them on the next recorder call. It no longer reads guest memory or waits for
  GPU settlement from the binder thread. Guest-mirror records carry the mirror
  command cookie as `resourceId`/`bindingId` and the run byte offset.
- **Indirect inputs:** draw recordings set the indirect source address and the
  correct source length (five dwords for indexed draws, four otherwise);
  compute records three dwords. Raw argument words are copied only when the
  renderer supplies them; otherwise the source range stays in `memory.bin`.
- **Reference comparison:** unequal byte lengths are never identical; a missing
  reference chunk or a manifest hash mismatch fails the comparison; a capture
  with zero compared frames reports `pixels_identical 0.000000` instead of a
  vacuous 1.0. `expected.references` hashes are parsed and enforced.
- **Device identity:** vendor/device/driver/API/queue/device type, subgroup
  size, pipeline-cache UUID and sparse-binding, sparse-residency,
  subgroup-size-control, ray-query, mesh-shader and external-memory
  capabilities.
- **Remap detection:** a no-op `GuestAllocations` generation bump that leaves
  the collected range set unchanged no longer manufactures a remap boundary.

## Verification

Environment: RX 580 / RADV POLARIS10, Mesa 26.2.8, host (128 GiB sparse VA),
`KYTY_GUEST_MIRROR=0`.

| Gate | Result |
|---|---|
| `agc_frame_capture_filter` | passed (noble chroot) |
| `frame_capture_minimize` | passed (noble chroot) |
| `kyty_shim_frame_capture_round_trip` | passed: `frames_compared 2`, `pixels_identical 1.000000`, `max_channel_diff 0`, `reference_source:"live"`, `remap_boundaries 0`; both manifest hashes `4f67e5c03a2f2325`, `daee5afadf292325` matched |
| `kyty_shim_shader_differential` | passed (`capture report, identical twin output, changed input detected`) |
| `kyty_shim_frame_capture_records` | passed (`sparse bind/unbind, remap boundary, device identity, indirect arguments, reference manifest`) |
| `kyty_shim_remap_replay` | passed on host: a synthetic three-group/two-boundary capture loads group 0, restores groups 1 and 2 at their boundaries, applies a group-1 delta and matches all three address/hash pairs; the chroot skips it because its Mesa sparse VA cannot host the mirror |
| `kyty_shim_generic_compute_replay` | passed (noble chroot) |
| `agc_driver_frame_replay_submits`, `agc_driver_frame_replay_shader_output` | passed (noble chroot) |
| `frame_replay_report`, `frame_replay_compare` | passed (noble chroot) |

The live round-trip capture directory is private evidence under
`<data-disk>/anykyty-test/capture-rt2`; it is outside Git.

The noble chroot still fails or skips mirror-heavy replay tests because Mesa
25.2.8 exposes only about 4 GiB of sparse VA. Those are environment limits, not
M2 results. The host Mesa 26.2.8 tree is the intended mirror target.

## Still open

- The live the PS5 title warm-up does present frames (the 240 s session presented
  3865 flips); a complete title-frame capture and
  strict replay still depend on the M4a shader-model/runtime work.
- Remap replay is exercised end-to-end by the synthetic
  `kyty_shim_remap_replay` fixture (two increasing group-tagged boundaries,
  group-scoped clearing, a delta). A live title remap remains outstanding.
- Windows validation is compilation/static only; no Windows execution.

## Next gate

After M4a, capture a complete title frame at a flip, replay it strictly on the
same device, compare reference outputs, and verify a changed backend fails the
comparison.
