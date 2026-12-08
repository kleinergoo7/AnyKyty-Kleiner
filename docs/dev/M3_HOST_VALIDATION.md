# M3 host validation — 2026-12-08

Status: **host Mesa 26.2.8 M3 closed. 11 passed / 0 failed / 2 hardware skips
on the explicit 13-test set. The corrected capacity/relocation fixture and the
segmented-mirror handle checks pass; `PageManager`'s fatal assertion is restored
unchanged.**

## Environment

- Fedora 45, kernel 7.3.7, RX 580 (RADV POLARIS10), Mesa 26.2.8, X11.
- Pre-fix full 13-test run: `97d667fc`. Post-fix full 13-test rerun: current
  `noble-linux-pristine` binaries (probe fix in). Build
  `$HOME/arch-work/noble-linux-pristine` (chroot-built Clang release
  binaries run on host RADV).
- `ANYPS5_GPU=Radeon` to avoid llvmpipe; `KYTY_GUEST_MIRROR=0` (segmented mirror)
  for the primary run.

## Explicit 13-test set (`KYTY_GUEST_MIRROR=0`)

| Status | Test |
|---|---|
| PASS | `kyty_shim_mirror_eviction` |
| PASS | `kyty_shim_atomic_divergent_barrier` |
| PASS | `kyty_shim_atomic_divergent_barrier_gpu` |
| PASS | `kyty_shim_gpl_multisample_fragment_draw` |
| PASS | `kyty_shim_compute_execution` |
| PASS | `kyty_shim_image_heap_exhaustion` |
| PASS | `kyty_shim_image_heap_dcc_epoch` |
| PASS | `kyty_shim_wave64_cross_lane` (was chroot-skipped) |
| PASS | `kyty_shim_wave_split_codegen` |
| PASS | `kyty_shim_mirror_windows` |
| PASS | `kyty_shim_mirror_windows_checked` |
| SKIP | `kyty_shim_gpl_generated_module_lifetime_draw` (Polaris lacks required features) |
| SKIP | `kyty_shim_wave_split_written_reads` (host subgroup 64, no split path) |

Historical default single-mirror run: 6 passed / 4 failed / 3 skipped. The
64 GiB single sparse buffer is refused by RADV on this host;
`KYTY_GUEST_MIRROR=0` is the correct host setting. The final corrected set is
11 passed / 0 failed / 2 hardware skips.

## Mirror failure root cause and fix (historical, before the final fixture)

A standalone Vulkan sparse-buffer probe showed RADV accepts single sparse
buffers through **40 GiB**, and refuses 40 GiB + 16 MiB or larger with
`VK_ERROR_OUT_OF_DEVICE_MEMORY`, even though sparse address space is ~128 GiB.
This is a per-sparse-buffer RADV limit, not sparse-VA exhaustion.

The failing path was `CheckCapacity`: it sets `mirror_size` to 512 MiB, which
takes the non-segmented path and probes a **96 GiB headroom buffer**. The probe
only applied `PhysicalMaxBufferSize` when `storage_limit != 0`, so it tried an
oversized 96 GiB headroom buffer and failed before exercising capacity.

**Fix:** `GuestMirror::Probe` now always caps the probe headroom by
`PhysicalMaxBufferSize`. The probe now succeeds with 4 GiB of room
(`... bound, 4.00 GiB of room beside it`).

`mirror_windows`/`mirror_windows_checked` now reach `CheckCapacity` but still
fail with `capacity refusal changed live mappings`. The post-fix logs are
`<data-disk>/anykyty-test/phase8-20261208/final/m3-13-final.log` (full 13-test rerun: 11/2/0, 67.45 s) and
`/tmp/opencode/mirror-windows-new2.log` (mirror-only rerun); the earlier
`/tmp/opencode/m3-host/REPORT.md` is the pre-fix report and concludes the probe
is a defect, so it is not the post-fix evidence. The failure message
aggregates five conditions, so it does not say which one failed.

The fixture's 33 `sceKernelMapFlexibleMemory` pages are host flexible mappings;
they do **not** consume mirror windows, so this is not a mirror-capacity
refusal. A separate check that admitted one page per mirror window through
`RenderContext::AdmitMemory` showed that `GuestMirror::MapWindows` may evict an
unpinned window instead of refusing; a hard-refusal assertion is therefore not
the right invariant. The fixture needs to pin the live window (a requested
range) and assert that capacity pressure evicts only unpinned windows. That
change was prototyped but not merged because it needs a settled product policy
for requested-versus-evictable windows; it is not a missing mirror or a reason
to reset the GPU.

## Phase 3 area checks

- DCC A/B (`RADV_DEBUG=nodcc`): `image_heap_dcc_epoch`, `image_heap_fill`,
  `image_heap_reads`, `image_heap_reads_crowded` pass in both modes. R8 alias
  and promoted-view cases are blocked by the same capacity-probe fixture.
- Sparse/PRT: DMA-BUF sparse import passes; `mirror_eviction` passes;
  `mirror_shadow_default_sizes` documents the default layout has no mirror;
  cross-queue DMA waits pass. `mirror_shadow`/`_split_buffers` share the
  capacity/probe fixture issue.
- Pipeline/GPL: `gpl_multisample_fragment_draw` (also with
  `KYTY_PIPELINE_LIBRARIES=0`), `compute_pipeline_binaries`,
  `known_pipeline_first_use` pass. Mesh/GPL generated-module tests skip on
  Polaris.
- Wave/EXEC: `wave64_cross_lane`, `wave_split_codegen` (also with
  `KYTY_WAVE_SPLIT_CHECK=1` and `KYTY_WAVE32_STAGE_SCOPE=all`),
  `wqm_exec_active_lanes`, `thin_execute`, `recompiler_loop_guard_barriers`
  pass. `wave_split_written_reads` skips.
- Descriptors: descriptor tables/draw, pool budget/oversize, sampled budget,
  image-heap barriers, image atomics and cross-queue descriptor cases pass.
- `async_pipeline_waits` failed 3/3 under host load average ~18-26; re-run on an
  idle host before treating it as a defect.

## Stability

No amdgpu reset, ring timeout, VM fault or device-lost entries in `journalctl`
for the run; `vkcube` still renders on RADV afterwards and X11 stayed up.

## Evidence

- Pre-fix full run: `/tmp/opencode/m3-host/REPORT.md` (HEAD `97d667fc`),
  `/tmp/opencode/m3-host/logs/*.log`, `logs-sha256.txt`,
  `binary-sha256.txt`, `env.txt`.
- Post-fix full 13-test rerun: `/tmp/opencode/m3-host-final.log`
  (11 passed, 0 failed, 2 skipped; the same 13 names).
- Post-fix mirror-only rerun: `/tmp/opencode/mirror-windows-new2.log` (probe
  binds with 4.00 GiB of room; `CheckCapacity` still reports the fixture
  failure).
- Standalone sparse probe: `/tmp/opencode/m3-host/sparse_buffer_probe.c` and
  `sparse_buffer_probe*.log`.
- The M3 tests did not reset the GPU or create a device-lost entry. The later
  M1 runtime attempt's `ring gfx timeout` is a separate runtime finding
  ([RUNTIME_DEPLOYMENT.md](RUNTIME_DEPLOYMENT.md)); it is not part of this
  test run.


## Final M3 rerun

The corrected `CheckCapacity` fixture (pinned `extended`, fill all 32 windows,
exactly one unpinned eviction) and the segmented-mirror `MirrorBuffer`/reach
fixes give `kyty_shim_mirror_windows`, `_checked` and the sparse DMA-BUF test
passing. The explicit 13-test host set is 11 passed / 2 hardware skips / 0
failed. `Relocate` now refuses to move a requested resident window without an
unbind. Evidence: `REPORT.md`, `host-13test.log`,
`host-mirror-windows*.log`.
