# Regression evidence — 2026-12-08

Status: **partial final validation.** Linux native tests are real; Windows checks
are compilation/static only and no Windows binary was executed.

## M1 unit gate — 29/29

Ran in the Ubuntu noble rootfs against `/work/linux-pristine`:

```text
guest_apr_read_* (11) + shader/recompiler/descriptor (18) = 29/29 passed
```

This re-confirms the M1 APR, quad-live-value, wave/EXEC, descriptor and loop
guard unit gates on the current modernization branch.

## M2 capture/replay — host gates

| Gate | Result |
|---|---|
| `agc_frame_capture_filter` | passed |
| `kyty_shim_frame_capture_round_trip` | passed on host Mesa 26.2.8: 2/2 frames, `pixels_identical 1.000000`, `max_channel_diff 0`, live reference hashes |
| `kyty_shim_shader_differential` | passed: capture report, identical twin, changed input detected |

The live two-frame capture is private evidence outside Git. A complete title
frame is still blocked by the warm-up loops (M4a).

## System V ABI — native

| Gate | Result |
|---|---|
| `guest_sysv_variadic_abi` | passed in the noble rootfs |
| Subagent native matrix | Clang/GCC -O0/-O2/-O3, ASan/UBSan; exception unwinding through generated wrapper |

Windows: ABI tests compile with LLVM-MinGW and GCC MinGW-w64; LLVM IR shows
`x86_64_sysvcc`, `.pdata`/`.xdata` unwind metadata and minimal register capture;
no execution.

## Window/videoout

| Gate | Result |
|---|---|
| `kyty_shim_presentation_upscale` | passed |
| `video_out_host_display_mode` | passed |
| `video_out_host_fullscreen` | passed; two window-creation variants skipped by environment |
| Standalone `window sizing` test | passed (subagent-run) |

## M4b precook/pipeline-binaries infrastructure

- `tools/tests/test_precache_store.py`: 54 passed.
- `tools/tests/test_kyty_precook_audit.py`: 6 passed.
- `tools/tests/test_startup_gate.py`: 14 passed.
- `kyty_shim_compute_pipeline_binaries`: passed in the noble chroot.

This is unit/infrastructure evidence, not a zero-compile title run. Full M4b
integration remains blocked on M4a.

## M3 baseline

`docs/dev/M3_VALIDATION.md`: 13 selected tests, 8 passed, 2 mirror failures from
the chroot sparse-VA limit, 3 skipped/device-gated. Not M3 acceptance.

## Four-toolchain components

`docs/dev/TOOLCHAIN_EVIDENCE.md`: Linux Clang/GCC and Windows LLVM-MinGW/GCC
MinGW relinker components built; Windows PE imports/exports static checks pass.
Full guest-runtime builds and packaged separate debug symbols remain pending;
win-gcc guest-library configure is blocked by its host toolchain exception check.

## Not yet run

- Full four-toolchain guest-runtime builds.
- M4a modern shader model and runaway-loop closure.
- A complete live title frame capture/replay.
- M3 A/B matrix and M5/M6 (out of scope).
- Windows runtime (deferred by design).
