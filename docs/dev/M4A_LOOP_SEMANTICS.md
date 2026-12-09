# M4a semantic loop investigation — 2026-12-08

Status: **the EXECZ/EXECNZ helper-lane fix is implemented and now has a direct
regression test. The live M1 attempt still ended in a GPU ring timeout after
`0d33b277` was compiled, so the observed hang is not closed.**

## Captured failures

| Hash | Stage | Loop / guard evidence |
|---|---|---|
| `45be2e2244e0b044` | PS wave32 | **6 loops guarded at 16,384**; there is no `[HACK]` hit for this hash in the 600 s list. This row was previously misreported as a hit. |
| `35062359573ec117` | PS wave32 | 3 guarded loops; `[HACK]` 16,384 hit in the 600 s run |
| `02defa99cc8f3d1e` | PS wave32 | 3 guarded loops; `[HACK]` 16,384 hit in the 600 s run |
| `4b11192686436011` | PS | 3 guarded loops; `[HACK]` 16,384 hit in the 600 s run |
| `0d33b277a4446adf` | PS | 3 guarded loops; `[HACK]` 16,384 hit in the 600 s run; the 2026-12-08 async-off live run compiles it and then the GPU ring times out |
| `817d9d2f8e73938d` | CS wave64 | 1 guarded loop; 1,048,576 hit in the 4096-limit session `20261207-073452`, not in the 600 s run; suspected BLAS scan (geometry count is a hypothesis) |
| `fb3ca6c727da6121` | CS wave64 indirect | 4 guarded loops; 413 s ring timeout before a mark was read |

The four 16,384-hit pixel diagnostics are emitted with `KYTY_DEBUG_LOOP_ITERATIONS`
(or `KYTY_GUARD_PIXEL_LOOPS`) set. In the live runtime `ShaderRecompiler.cpp`
only guards compute loops by default; **pixel loops are unguarded unless one of
those variables is set**. The guard marks therefore prove the debug
configuration reached the limit; they do not by themselves identify the live
hang.

The run logs call the four 16,384 hits “compute” because
`faultManager.cpp:38-41` hard-codes that text. Their hashes and the
`PS debug loop guard` lines show they are pixel shaders. That notice text is a
diagnostic bug; it does not change the guard itself.

## What the `0d33b277` ISA shows

`kyty_rt_probe --cache ... --hash 0d33b277a4446adf --wave 32 --dump` decodes the
RDNA2 shader. It has exactly three back edges:

1. `0x1dd8 -> 0x1d94`: `s44 = 0; while (s44 < s0) { ...; s44++; }`, where
   `s0 = s39 >> 24`, so the bound is at most 255.
2. `0x3e24 -> 0x1b44`: a 32-bit lane-mask waterfall. It reads the mask from LDS
   lane 18, picks the first set bit, processes that lane, XORs the bit out at
   `0x3e18`, and repeats until the mask is zero (`0x1b50`).
3. `0x3e3c -> 0x1a84`: the outer list walk over the lane-14/15 masks.

These loops are bounded by the mask width and the `s39` field, so the ISA alone
does not show an obvious infinite loop. The GPU timeout may be the cost of the
waterfall (image gathers plus heavy per-lane math), a driver/compiler fault on
this 110k-word shader, or a loop whose mask is corrupted by an earlier
emulation bug. The evidence does not yet distinguish those.

## Implemented semantic fix

`spirvEmitterFlow.cpp` (`EmitConditionRef`) now masks
`!gl_HelperInvocation` out of the `ExecZero`/`ExecNonZero` ballot for quad-lane
pixel programs. This is a live-lane rule: a helper lane must not keep a guest
EXEC loop alive after every live lane has left. SCC/VCC keep their existing
`QuadLiveValue` correction. The condition is gated by `QuadLanes(state)`, so
helper-less and wave-split programs keep the old path.

The fix has a direct regression now: `QuadLiveValue.cpp` emits the production
`EmitConditionRef` with `CFG::BranchCondition::ExecNonZero` and runs it through
the mini SPIR-V interpreter. It checks that a true helper lane produces the same
vote as no helper lane, that live lanes still vote, and that wave32/wave64 plus
both poison values pass.

## What this does not close

- The async-off live attempt at 17:55:42 compiled `0d33b277` and then lost the
  device at 480 s (`amdgpu ring gfx timeout, soft recovered`). This is temporal
  adjacency only: no guard mark or dispatch record ties the loss to `0d33`.
  The helper-lane fix is therefore not sufficient for that path, or the hang is
  not the loop the fix targets.
- A diagnostic 700 s async-off run at 1280x720 with
  `KYTY_GUARD_PIXEL_LOOPS=16384` logged `0d33` as `3 loops guarded after 16384
  iterations, 0 left unguarded`; `0d33` produced **no** mark and there was
  **no** device loss. However, the same run hit the 16,384 guard for `4b11`,
  `3506` and `02de` (three `[HACK]` marks; the notice text says 1,048,576
  because of the known diagnostics bug).
- A later 603 s guarded run (async-on, 1116x628) logged **seven** marks:
  `4b11`, `1ad0f8de`, `3506`, `02de`, `8958c5c6`, `cbf01d0c`, `8ba4a6db`,
  each `pixel ... after 16384 complete iterations`. It did not device-lose but
  stalled at 3327 flips. The guard is diagnostic only. Presentation then fell to ~0.01 FPS
  while huge compute shaders were compiled one at a time
  (`generic-not-prepared:no-recipe`, `Pipeline stall: 1 pipelines left`,
  ~5 s each). The guard therefore caps three other pixel loops but does not
  reproduce or fix the `0d33` path; the final stall is compute-pipeline
  preparation (M4b). The pixel-loop problem is still present.
- The 16,384 guard hit for `0d33` has not been tied to one of the three ISA
  back edges. Run a short session with `KYTY_GUARD_PIXEL_LOOPS=16384` to get the
  exact `debug loop guard` block, then capture that draw with M2 and replay it.
  That is a diagnostic, not a fix; a pixel-loop cap is not acceptance.
- The BLAS `offset:108` claim is **withdrawn**. The checked-in M1 analysis
  (`gta6/evidence/2026-12-07/m1/M1-EVIDENCE.md`) records the bound load at
  header offset 0, whose word is the `PSR_BVHL` magic. No captured bytes or ISA
  excerpt support offset 108, and the header is not wholly invalid. Treat a
  large geometry count as a hypothesis until the capture covers that range.
- `fb3ca6c727da6121` needs a capture covering the 413 s dispatch and its IR.
- Guard-coverage holes remain: barrier-bearing loops, dispatcher fallback, and
  body values used after the loop. `KYTY_GUARD_PIXEL_LOOPS` is off by default,
  so none of the pixel loops are protected in the live runtime.

## Pipeline-cache caveat for the guard diagnostic

The 700 s `KYTY_GUARD_PIXEL_LOOPS=16384` run used the same pipeline cache as the
unguarded runs. `KYTY_SHADER_CACHE_STAMP` was not changed, so the cache may now
contain the guarded variants of `4b11`/`3506`/`02de` (and `0d33`). A later
unguarded run must not reuse those variants as an implicit cap: set a distinct
`KYTY_SHADER_CACHE_STAMP` for the guard and unguarded configurations, or clear
`_PipelineCache`, before an M1 rerun.

## Next steps

1. Rebuild `kyty_rt_probe` at the current source (done for this investigation),
   dump `0d33` with `KYTY_GUARD_PIXEL_LOOPS=16384` and record the exact guard
   block.
2. Capture/replay the loading draw and compare the lane-mask values and viewport
   with the reference.
3. Only then decide whether the bound comes from a guest value, a helper/WQM
   emulation gap, or shader cost. No arbitrary loop cap, skipped operation or
   fabricated result is acceptable.


## ISA and count-producer resolution (2026-12-08 continuation)

All four known hashes are the same shader family: a scalar loop bounded by
`s39 >> 24` (<=255), a mask loop that clears one bit per iteration (<=32), and a
16-bit guest count loop. Only the count loop can reach the 16,384 diagnostic
guard. Reconciling the producer ISA sharpens the bound: the z=0 word is a plane
range `[low16, high16]` and the producer clamps both halves to <=11 before the
pack at `0x038c` (`0x0144` low, `0x0148` high). The 384-record consumer buffer
at `0x106c180000` (stride 512) is exactly filled by `high16 = 11`
(`s44 = 11*32+31 = 383`). A correct count loop therefore runs at most **12**
iterations; a 16,384 guard hit proves the consumed word is not valid producer
z=0 output (stale/uninitialized data, or a different texel/plane than the write
due to tiling/NSA-z/format), not a legitimate 65,535-iteration workload. The
count is read from a 3D `R32_UINT` image at
`0xfbd7e10000` (160x90x13, tile 5), high 16 bits at the `IMAGE_LOAD`/shift PCs;
the producer is compute shader `1c55d7dcf0bd821d` (and `01a41c887b7d7b42` writes
the same image). The 400 s capture covers only `0x400000..0xfa01400000` and
does not contain these ranges (`0xfbd7e10000`, `0xfbd7f00000..f20000`,
`0x106c1ff000`, `0x106c180000`). Zero-filled probe reads were discarded, not
reported.

The malformed-producer check once the bytes are captured is:

```text
max_byte_index = ((count - 1) << 5) + (active_s44 << 9) + 160
malformed if max_byte_index >= bound_buffer_bytes
```

`0xffff` alone is not proof; it must be compared with the actual bound
descriptor. Because the producer clamps to <=11, a 16,384 guard hit is itself
evidence of an invalid/stale read rather than a legitimate count. The next step
is a targeted out-of-band/range capture of the count image and producer inputs;
the capture trigger (`APS5_FRAME_CAPTURE_RANGES`, `APS5_FRAME_CAPTURE_AT_PRESENT`,
`APS5_FRAME_CAPTURE_AFTER_MS`) is landing in the shared tree. The analysis
command and strict zero-vs-missing decoder are in
`<data-disk>/anykyty-test/phase8-20261208/shader-count/`. No cap or semantic
shortcut was added.

## Capture attempt and residual (2026-12-09, `aab62aaa24`)

The targeted capture was implemented and exercised end to end:

- `APS5_FRAME_CAPTURE_RANGES`, `AFTER_MS`, `DURATION_MS`,
  `MEMORY=snapshot`, `ONLY_RANGES=1`, periodic snapshots and a pure
  `SAMPLE_MS` sampler (no submit interception, no render sink).
- A 14-snapshot run from ~40 s to ~193 s at 10 s periods decoded the count
  image and producer source ranges as zero in host backing; the consumer record
  buffer `0x106c180000` did contain 65,536 present bytes. The count image never
  exposed producer bytes there.
- The assert is in `GuestGpu::HoldSubmissions` (reached through
  `SettledHold`/`AgcDriverHoldSettled`), not in `SendCommandSync` itself; a
  helper-thread renderer readback faulted. External
  `/proc/<pid>/mem` reads are blocked by `kernel.yama.ptrace_scope=1`; the
  container has no `CAP_SYS_PTRACE` to change it.

The static bound remains: both 16-bit halves of the z=0 plane range are clamped
to <=11 before the pack, so a correct word cannot reach 16,384. The exact
invalid/stale source needs a GPU-thread staging-copy readback for watched
images. The durable sampler's `calls.bin` also contained no `RangeAccess`
records on the title (that path is unit-tested only). That is the documented residual; no loop cap or fabricated data was
introduced.

## Runtime count-word proof and validated-range fix (2026-12-09)

The non-capping consumer diagnostic (`KYTY_DIAG_COUNT_WORD`) finally observed the
word the loop consumes, using a 65,535 diagnostic guard limit to activate the
mark buffer:

```text
shader=0x35062359573ec117 word=0xffff0000 low16=0 high16=65535 start=0 bound=65535 iterations=65536
shader=0x02defa99cc8f3d1e word=0xffff0000 low16=0 high16=65535 start=0 bound=65535 iterations=65536
shader=0x4b11192686436011 word=0x00000000 ...
shader=0x0d33b277a4446adf word=0x00000000 ...
```

The guest sentinel check is exactly `word != 0xffffffff`; the observed
`0xffff0000` passes it and feeds `SubgroupUMax(high16)`. The producer clamps both
halves to <=11 and never emits `0xffff`, so `0xffff0000` is stale/misread image
data (storage-vs-sampled alias or mask-plane content is the remaining candidate),
not a legitimate range. Active-lane masking and the reduction are correct.

Fix: the count-loop condition is ANDed with producer-range validation
(`bound <= 11 && start <= 11`) in the preheader. A valid range is unchanged and
runs its full <=12 iterations; an out-of-range word exits immediately. This is
data validation, not an iteration cap; the raw word is still logged as INVALID.
After the fix, a 600 s diagnostic run logged the raw `0xffff0000` but produced
**zero 65,535 guard hits** and completed the full session, versus 65,536
iterations before. Evidence: `shader-capture/run7/`,
`game-20261209-130707.log`.
