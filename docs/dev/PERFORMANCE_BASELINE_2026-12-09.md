# Performance baseline — 2026-12-09

> **Correction (2026-12-09).** Every FPS figure in this document is
> **loading-screen, presentation or early-frame throughput**, not gameplay. The
> reachable 3D scene renders at approximately **0.2 actual rendered FPS**;
> player-controlled gameplay has not been demonstrated. Do not use the 15–30
> FPS numbers as gameplay performance or as evidence of a gameplay improvement.

Source checkpoint: `db2184e79d` (plan v3.0); tested PRX `0bf918b9…` (pre-seed).
No code change in this measurement. Async off, unguarded, desktop stable.

## Benchmark states

| State | Cache | Harness | Purpose |
|---|---|---|---|
| cold | empty | `final/run_m1_fresh.sh` | first-run translation/compilation cost |
| warm | `.kpm`/`.code`/compute binaries/driver cache preserved, new shader stamp | `final/run_bench_warm.sh` | configuration-matched reuse |
| steady gameplay | warm, no compile stalls | to be established when gameplay is reachable | acceptance FPS |

`run_m1_fresh.sh` deletes `.kpm`/`.code`; the 666 s cold measurement is valid
cold-cache evidence, not a warm/steady-state claim.

## Cold baseline (preserved)

`m1/fresh-0x6d316672657377/`: 907 s, no ring reset/device loss, 30 valid
screenshots, `[kyty-gpl] stalls 1038 total 666.151 s`, 1,039 driver compiles,
~0 FPS at the end. This is the cold-cache compilation cost.

## Warm reachable-scene baseline

`bench/warm-0x62656e636831/` (1280x720 window/output, 180 s):

- 2,735 frames / 172.5 s = **15.86 FPS over the reachable loading/early
  rendering window**
- frame wall: mean 60.1 ms, p50 34.5 ms, p90 50.3 ms, p99 72.8 ms, max 39.3 s
- GPU busy mean 6.5 ms/frame; GPU categories over 91 detailed frames:
  copy 452 ms, draw 87.6 ms, dispatch 29.8 ms, barrier 8.1 ms
- thread profile: `execute wait_copies 44.4 s`, `other wait_gpu 95.6 s` /
  `readback 19.7 s`, `pipeline_lookup 15.7 s`, `callback 21.3 s`; compile
  workers 294.5 s CPU
- post-start compiles: 1 compute, 70 graphics
- one frame never presented; `amdgpu ring gfx timeout, soft recovered` at 179 s
- `frame-profile.py` marks rendering failed because compiles continue after
  startup, so this is not an acceptance result.

This is the best currently reproducible benchmark using reachable scenes. It is
**not** player-controlled gameplay at 3-5 FPS. It establishes the measurement
path and shows that copy/readback waits, pipeline lookup/callback and remaining
post-start compiles dominate this window, while raw GPU draw time is small.

## Mirror checkpoint (input38, 2026-12-09)

`gameplay/input-0x696e70757438` (seed-base-8, M5 early, 300 s target): no mirror
refusals or repack-limit drops; loading/presentation 16.94 FPS overall / 23.65
FPS after first present, p50 35.6 ms, p90 65.3 ms; six late pixel-only
compiles; `amdgpu ring gfx timeout, soft recovered` and Vulkan device lost at
~240 s. This is not gameplay. The reachable 3D scene remains ~0.2 actual FPS.

## Next benchmark

Establish the gameplay benchmark once loading/start progression is reachable,
using the same scene/save/resolution/cache state. Report actual rendered FPS,
p50/p90/worst frame time, compile counts, memory and rendering correctness.

## Focused warm run (60 s, no device loss)

`bench/warm-0x62656e636832/` (1280x720, warm cache, new stamp, 60 s):

- 564 frames / 59.0 s = **9.56 FPS average**, p50 33.4 ms, p90 34.5 ms,
  p99 57.0 ms, max 39.5 s (one compile stall)
- GPU busy mean 2.75 ms/frame; copy 26.9 ms, draw 17.8 ms over 18 detailed
  frames
- `frame-profile.py`: no skipped operations/null images observed; image
  correctness not checked
- exit 124 (full 60 s), no ring/device-loss entry

Interpretation: the ~30 FPS p50 cadence is **loading/presentation/early-frame
throughput**, not 3D gameplay. The reachable 3D scene renders at approximately
0.2 actual rendered FPS, so the 3–5 FPS gameplay target is not demonstrated by
this window. Eliminating compilation stalls and reaching player-controlled 3D
gameplay remain the gates. This is not a gameplay acceptance result.
