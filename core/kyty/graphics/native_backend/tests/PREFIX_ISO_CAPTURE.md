# PREFIX-ISO: synchronized prefix-scan capture / replay validation

Status: harness implemented (capture path + standalone replay tool). No build,
no GPU/game run was performed by this workstream; the commands below are for
the owner of the main build.

## Why

The full-game shadow compare downloads the guest A range at *compare* time.
A is a reused per-tick working struct, so a later producer can overwrite it
after both the guest and the native op ran. That produces the documented
"A-region compare-time overwrite" artifact, and the compare cannot, by
itself, distinguish an artifact from a native defect.

This harness captures the **exact bytes the native combined op consumed**
(in-stream copies of the arena pre-copy sources, read only after `Wait(tick)`
proved execution) plus the native post images. A standalone host tool then
recomputes the expected result with an **independent reference** (serial scan
+ explicit guest store order over a flat word image) and validates the native
result word-exactly on those real inputs.

## Collecting a real capture

The capture is written from the sampled shadow arm, so shadow must be on:

```
KYTY_PREFIXSCAN_SHADOW=1 \
KYTY_PREFIXSCAN_CAPTURE=/tmp/prefix_capture.bin \
  <kyty-binary> <game args>
```

* At most **64 records** are written (one per sampled, `Wait`-proven
  dispatch), then the file stops growing.
* B_scan is captured only when `count <= 8192` words; larger scans still
  record A/B_pre/native A and are marked as not captured.
* Exactly one ident line is logged:
  `[prefixscan-capture] PREFIX-ISO file=... max_records=64`
* The file is truncated at first open, so use a fresh path per run.

## Replaying / validating

The tool is fully standalone (no Vulkan, no `prefixScan.cpp`, no production
oracle):

```
cmake -S core/kyty/graphics/native_backend/tests -B /tmp/prefix-iso-build
cmake --build /tmp/prefix-iso-build --target native_backend_prefix_scan_capture_tests
/tmp/prefix-iso-build/native_backend_prefix_scan_capture_tests /tmp/prefix_capture.bin
```

With no argument the same binary runs its built-in self-test (synthetic
captures it writes itself, plus reference known-value checks).

## Record format (little-endian, x86_64 host)

File header (16 bytes): `magic "PSC1" (0x31435350)`, `version 1`,
`flags 0`, `reserved 0`.

Each record starts with an 88-byte header:

| field | type | meaning |
|---|---|---|
| magic | u32 | `"PSC2"` (0x32435350) |
| header_bytes | u32 | 88 |
| flags | u32 | see below |
| status | u32 | preamble status word from the prestatus slot |
| count | u32 | A+108 scan length (host-recorded) |
| s2 | u32 | `(A+24.w0 & 16) != 0` (host-recorded) |
| a_input_words | u32 | 64 |
| a_ident_words | u32 | 64 |
| bpre_words | u32 | 32 |
| bscan_words | u32 | `count` when captured, else 0 |
| native_a_words | u32 | 64 (0 if unavailable) |
| native_bscan_words | u32 | == bscan_words |
| guest_a_words | u32 | 64 when available, else 0 |
| tick | u64 | scheduler tick of the sampled dispatch |
| q32 | u64 | qword(A+32) from the ident download |
| q80 | u64 | qword(A+80) from the ident download |
| scan_capacity | u32 | B_scan capacity in elements at record time |
| reserved | u32 x2 | 0 |

Payload, in order, all u32:
`A_input[64]`, `A_ident[64]`, `B_pre_input[32]`, `B_scan_input[bscan_words]`,
`native_A[64]`, `native_Bscan[bscan_words]`, `guest_A[guest_a_words]`.

Flags:

| bit | name | meaning |
|---|---|---|
| 0 | run-scan | `s2 && count != 0` |
| 1 | s2 | host-recorded scan-enable |
| 2 | merge | merge branch (else init) |
| 3 | status-slot | status came from the in-stream snapshot slot |
| 4 | guest-snapshot | `guest_A` is the post-dispatch snapshot of the selected A twin |
| 5 | guest-live | `guest_A` is the PREFIX-TRIAGE live-now read at `a_base` |
| 6 | bscan-copied | B_scan input/post present |
| 7 | bpre-copied | B_pre input present |
| 8 | wait-proven | only written from a `Wait(tick)`-proven compare |

`A_input` is the exact A source of the arena pre-copy (`a_seg` twin), while
`A_ident` is the record-time guest backing at `a_base`. They differ when the
dispatch bound a mirror twin over the same guest VA -- exactly the artifact
class this harness exposes.

## How the replay decides

1. Build one flat word image and compose it in the same order as the arena
   pre-copies: A, then B_pre, then B_scan (later wins on overlap).
2. Run the independent preamble model (capture loads first, then replay
   stores in guest order) and a plain serial exclusive scan over the flat
   image. This mirrors the native op's preamble-then-scan order, including
   in-place overlap.
3. Compare `native_A` and `native_Bscan` word-exactly to the reference.

Verdicts:

* `PASS` -- native == independent reference, status matches.
* `BSCAN-DEFECT-CANDIDATE` -- a B_scan word differs (the clean signal).
* `A-REGION-GATE-DIVERGENCE` -- A differs with a non-zero preamble status
  (live-vs-recorded gate divergence; documented artifact class).
* `A-REGION-TWIN-ARTIFACT` -- A differs, status clean, but `A_input != A_ident`
  (the native op consumed a different twin than the one the shadow compares).
* `A-REGION-GUEST-PRE-STATE-ARTIFACT` -- A differs and `guest_A == A_ident`
  (the guest image had not moved; ordering/compare-time artifact).
* `A-REGION-DEFECT-CANDIDATE` -- A differs with clean status, identical twin
  input and no pre-state signature. Investigate.
* `STATUS-DIVERGENCE` -- the reference reproduces a different status word
  than captured (model/capture disagreement).

## Risks / limits

* The record-time `q32/q80/count/s2` are the host gates; the GPU preamble
  compares them against live A. The capture stores the arena A input, so the
  reference reproduces both cases; a gate divergence is reported, not hidden.
* `guest_A` is only the live-now read when the throttled PREFIX-TRIAGE block
  actually ran (it is inside the mismatch-log throttle), otherwise it is the
  selected-twin snapshot. The flag says which.
* Adding copies to the sampled arm costs a few extra transfer ops every 64th
  dispatch. The stage buffer is a single leaked static (64 KiB) reused across
  samples, like the existing arena/snapshot.
* File growth is bounded by 64 records and the 8192-word B_scan cap (worst
  case ~2 MiB payload). A record is flushed as soon as it is written, so a
  crash keeps the records already captured.
* The writer assumes a little-endian host (x86_64 target); the reader
  documents the same.
