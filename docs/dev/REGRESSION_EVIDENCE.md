# Regression evidence — 2026-12-08

Status: **partial final validation.** Linux native tests are real; Windows checks
are compilation/static only and no Windows binary was executed. The final
one-revision build pass is `aab62aaa24`; docs tip `8f382ec53e` plus the
consistency fixes. Earlier revision sections are historical. M1 remains failed:
the fresh unguarded, configuration-matched run timed out at 588 s with an
amdgpu ring reset. See the final sections.

Sections below dated 2026-12-08 (`fe0dfcc96e1b`, 480 s, 9/2/2, 415/22 PE,
win-llvm 18-PRX) are **historical**; the final `aab62aaa24` sections are at the
end.

## M1 unit gate — 29/29

```sh
NOBLE_BINDS="$HOME/arch-work/AnyKyty-Public:/work/src \
  $HOME/arch-work/noble-linux-pristine:/work/linux-pristine" \
  $HOME/arch-work/noble-run.sh sh -lc \
  'cd /work/linux-pristine && ctest -R "^(guest_apr_read_.*|shader_scan|gnm_shader_writers|agc_kyty_shaders|kyty_shader_bundle|kyty_shader_store_stamp_boundaries|kyty_shim_shader_store_sources|kyty_shim_shader_store_encode|kyty_shim_atomic_divergent_barrier|kyty_shim_recompiler_loop_guard_barriers|kyty_shim_descriptor_tables.*|kyty_shim_wave_split_codegen|kyty_shim_wqm_exec_active_lanes|kyty_shim_quad_live_value)$" --output-on-failure --timeout 60'
```

Result: **100% tests passed, 0 failed out of 29** (11 APR reads + 18
shader/recompiler/descriptor tests). `kyty_shim_quad_live_value` now includes a
direct `EmitConditionRef` regression for `ExecNonZero` (the condition the
translator emits for both EXECZ and EXECNZ after its outer negation): a true
helper lane must not change the vote, while live lanes still vote. It passes for
wave32/wave64 and both poison values.

Count reconciliation: the historical M2 gate log is 23/23 = 6 capture/replay +
17 shader/recompiler tests. The 11 APR tests are a separate M1 run. The combined
distinct coverage is 11 APR + 6 capture/replay + 17 shader/recompiler = 34. The
current M1 regression above includes 18 shader/recompiler/descriptor tests (the
extra test is `kyty_shim_quad_live_value`), so it is 11 + 18 = 29, not the
historical 23/23 log.

## M2 capture/replay

Host environment: RX 580 / RADV POLARIS10, Mesa 26.2.8, `KYTY_GUEST_MIRROR=0`,
`ANYPS5_NO_SHADER_CACHE=1`.

| Gate | Command | Result |
|---|---|---|
| `kyty_shim_frame_capture_round_trip` | `kyty_shim_frame_capture_round_trip_tests ../core/libs/prx/libSceAgcDriver/agc_frame_replay` with `APS5_FRAME_CAPTURE*` | passed; `frames_compared 2`, `pixels_identical 1.000000`, `max_channel_diff 0`, both live reference hashes matched |
| `kyty_shim_shader_differential` | `... --shader-differential` | passed: capture report, identical twin, changed input detected |
| `kyty_shim_frame_capture_records` | `... --capture-records` | passed: sparse bind/unbind, remap boundary, device identity, indirect arguments, reference manifest |
| `kyty_shim_remap_replay` | `... --remap-replay` | passed on host: two increasing group-tagged boundaries, a group-1 delta, an all-zero boundary page cleared, and a duplicate group refused in strict mode; chroot skips (sparse VA) |

`agc_frame_capture_filter` also covers snapshot group tagging, rejection of a
shorter candidate image, and parsing of `expected.references` hashes.

Noble-chroot unit gates: `agc_frame_capture_filter`, `frame_capture_minimize`,
`agc_driver_frame_replay_submits`, `agc_driver_frame_replay_shader_output`,
`kyty_shim_generic_compute_replay`, `frame_replay_report`, `frame_replay_compare`
passed. Mirror-heavy replay tests fail or skip under the chroot's ~4 GiB sparse
VA; that is an environment limit.

The live round-trip capture is private evidence under
`<data-disk>/anykyty-test/capture-rt3`; it is outside Git. A complete title frame is
still blocked by the warm-up loops (M4a).

## System V ABI — native

| Gate | Result |
|---|---|
| `guest_sysv_variadic_abi` | passed in the noble rootfs |

The test itself covers `-O0/-O2/-O3`, ASan/UBSan and cross-TU exception
unwinding through the generated wrapper; the committed matrix uses the project's
ThinLTO path for Clang (see `SYSV_VARIADIC_ABI.md`).

## Windows ABI — compilation/static only

`scripts/ci/matrix.sh abi-static` compiled and linked both ABI test sources with
GCC MinGW-w64 16.2.1 and LLVM-MinGW 20.1.2 at revision `1b0b6e9`; no binary was
executed. Evidence: `<data-disk>/anykyty-builds/windows-abi-static` (Fedora SEH)
and `<data-disk>/anykyty-builds/windows-abi-static-gcc15` (DWARF GCC 15.2.0).

- Fedora GCC executable SHA-256:
  `d154a94dac53c8f65af9ae543e4a7e4beb05aae732d7c7ddaad6e83988a50e15`
- LLVM executable SHA-256:
  `dfcd150da20b12c9df6c81015df20c75d003b87324141773f406eae4d3245952`
- DWARF GCC 15.2.0 executable SHA-256:
  `e76f651993a36acca3e092dc754f4dc32a728f33d48481f2aeb4e45093fd8efe`
- Checks: COFF-x86-64 headers, `KERNEL32.dll` import, unwind metadata,
  `x86_64_sysvcc`/`__aps5_body`, SysV register capture, and a DWARF unwind-model
  probe. PE hashes are timestamp-specific.

## Window/videoout

```sh
ctest -R "^(video_out_host_fullscreen|kyty_shim_presentation_upscale|video_out_host_display_mode|guest_sysv_variadic_abi)$"
```

Result: 4/4 passed. The resolution-selection test uses volatile runtime inputs,
so it exercises `VideoOutDisplayResolution::Select` rather than being folded to
constants.

`video_out_window_visual` passed and painted six software-surface fit-rect
scenarios (1080p/720p exact, 16:10 letterbox, ultrawide pillarbox, 21:9
letterbox, 4:3 minimum clamp) to BMPs under
`<data-disk>/anykyty-test/window-visual-final` (outside Git). Observed extents:
`1152x648`, `1536x864`, `1920x1200` with image `1920x1080` at `0,60`,
`2560x1080` with image `1920x1080` at `320,0`, `1920x1080` with image
`1920x810` at `0,135`, and clamped `320x240`. The test asserts the initial
extent, SDL window extent, image rect, bar pixels and exact fills. It does not
capture the real compositor or a title frame; that remains pending.

## M4a controlled donor port

`m4a-donor-port` / merge `9e03a0e`: 26/26 shader/recompiler/descriptor/wave/EXEC
tests passed in the noble chroot; `kyty_shim_shader_differential`,
`kyty_shim_remap_replay` and `kyty_shim_frame_capture_round_trip` passed on host
Mesa 26.2.8. The port is behavior-preserving (opcode metadata, `SmallUseList`,
ResourceTracking early-out, cleanup, WaveSplit bounds); `Serialize.h`/`Profile`
and local wave32/mesh/mirror/descriptor features are preserved. The donor has
no runaway-loop model, so the M1 runtime gate remains blocked
(`docs/dev/M4A_DONOR_PORT.md`).

## M4b precook/pipeline-binaries infrastructure

`python3 -m unittest discover -s tools/tests -p <file>`:

- `test_precache_store.py`: 54 passed.
- `test_kyty_precook_audit.py`: 6 passed.
- `test_startup_gate.py`: 14 passed.

This is unit/infrastructure evidence, not a zero-compile title run. Full M4b
integration remains blocked on M4a.

## M3 baseline

`docs/dev/M3_VALIDATION.md`: chroot baseline at `1b0b6e9`, 8 passed, 2
environment-sensitive mirror failures, 3 skipped/device-gated (historical).
The final host Mesa 26.2.8 rerun is **11 passed / 0 failed / 2 hardware skips**
(`docs/dev/M3_HOST_VALIDATION.md`, `final/m3-13-final.log`).
Not M3 acceptance.

## Four-toolchain builds

The four builds are not all at one revision. Linux Clang and win-gcc are at
`ef21edba`; Linux GCC and win-llvm are the earlier `1b0b6e9` full builds and do
not contain the EXECZ fix. Rebuild those two before claiming the fix in them.

- **Linux Clang/LLD/libc++:** full `ninja -j8` build completed; final
  incremental at the revision completed. Native 47-test selected suite passed
  (one environment skip) and the host M2 GPU gates passed.
- **Windows LLVM-MinGW/LLD/libc++:** full default build plus explicit
  `libSceAgcDriver`/`libSceVideoOut` targets completed at `1b0b6e9`;
  `matrix.sh static` checked 22 PE artifacts (headers, imports, exports,
  unwind). No execution.
- **Linux GCC/GNU ld/libstdc++:** full `6116/6116` build completed at
  `1b0b6e9`; final incremental `3452/3452` at that revision. Product libraries are LTO;
  GCC-LTO retention fixes cover inline/global-asm symbols, and test translation
  units are compiled `-fno-lto` so their asm fixtures link. See
  [TOOLCHAIN_EVIDENCE.md](TOOLCHAIN_EVIDENCE.md).
- **Windows GCC MinGW-w64/GNU ld/libstdc++:** **full non-LTO build completes**
  with DWARF GCC 15.2.0; 415 static PE artifacts checked, 0 failures. LLVM
  ThinLTO/PGO remain unchanged. GCC LTO is still affected by the GNU ld PE
  export-symbol defect and is intentionally not used
  (`docs/dev/WIN_GCC_EVIDENCE.md`).

Windows binaries were not executed. Relinker-only builds are not counted as
full passes. Separate debug-symbol packaging remains pending.

## Not yet run / open

- M1 runtime acceptance: the async-off gate failed at 480 s with `VK_ERROR_DEVICE_LOST`
  after `amdgpu ring gfx timeout, soft recovered`; the shader `0d33b277` was
  compiled immediately before it.
- M4a runaway-loop closure for the live `0d33b277` path; the EXECZ helper-lane
  fix has a new regression test but did not prevent the ring timeout.
- A complete live title frame capture/replay.
- M3 A/B matrix, M5 and M6 (out of scope).
- Windows runtime (deferred by design).

## Independent reviews

Earlier (at `1b0b6e9`):
- Reviewer A (correctness/runtime/shader/model): **approve** after re-checking
  the multi-remap policy, group-scoped clearing, zero-page test, duplicate
  refusal and M4a local-feature preservation.
- Reviewer B (ABI/toolchains/packaging/licensing): **approve** after the
  evidence-table re-check.

Current (`407ff7a9`), both reviewers: **NEEDS WORK**. They independently found
the same blockers: the 480 s ring timeout was not recorded; the docs said the
gate was still running; the EXECZ path had no regression; `45be` was
misattributed; the BLAS `offset:108` claim was unsupported; the mirror fixture
was wrong; and the four builds were documented as one revision. The fixes in
this tree add the `QuadLiveValue` EXECZ regression, correct those documents,
and record the post-fix M3 log. A re-review is still required.

## Runtime / M3 (2026-12-08)

- Branch-exact Linux runtime staged/deployed at `ef21edba`; `libSceAgcDriver.prx`
  and `libkernel.prx` embed the revision, `relinker --version` matches. See
  [RUNTIME_DEPLOYMENT.md](RUNTIME_DEPLOYMENT.md).
- Windowed runtime: the 240 s session presented 3865 flips, window `1116x628`
  16:9, guest `1920x1080` presented at `1116x628`; no ring reset/device loss.
  Loading/start artwork is half-size top-left and is still under investigation.
- 15-minute M1 gate **failed**: the async-off 1280x720 attempt ended at 480 s
  with `VK_ERROR_DEVICE_LOST` and an `amdgpu ring gfx timeout, soft recovered`
  after compiling `0d33b277`. It did not reach gameplay.
- A 700 s diagnostic with `KYTY_GUARD_PIXEL_LOOPS=16384` reached 703 s with no
  ring reset/device loss. `0d33` had 3 guarded loops and no guard mark, but the
  run did hit the 16,384 guard for `4b11`, `3506` and `02de` (the `[HACK]` text
  says 1,048,576). Presentation then stalled at ~0.01 FPS in compute-pipeline
  preparation. This is not a pass: it separates the original ring timeout from
  the M4b stall but the pixel-loop problem persists in three other shaders.
- Host M3 Mesa 26.2.8: 9 pass / 2 capacity-fixture mirror failures / 2 hardware
  skips. Mirror probe headroom fixed; details in
  [M3_HOST_VALIDATION.md](M3_HOST_VALIDATION.md).
- Semantic loop investigation and EXECZ helper-lane fix:
  [M4A_LOOP_SEMANTICS.md](M4A_LOOP_SEMANTICS.md).


## Phase 8 continuation (2026-12-08)

- Commits: `ccec39c8f1` M4b demand/recipe/store; `303d808da4` M4a guard
  diagnostics; `a6f591e662` driver-cache growth; `2ac0821982` M3 mirror;
  `4b2f38806b` FSR trace; `ca5e147086` guarded FSR window upscale;
  `905ecf13e5` VideoOut group-extent test.
- M1 29-test unit gate: 29/29 passed on the committed tree.
- M3 host 13-test set: 11 passed / 2 hardware skips / 0 failed.
- M4b: `compute_pipeline_binaries` passes; warm store restores 905 pipelines
  with 0 compiles; cold/abrupt-kill `.unclean` harness issue documented.
- Graphics: `kyty_shim_pm4_fsr_trace`, `presentation_upscale`,
  `guest_video_out_buffer_groups` pass; FSR is inert without guest writes.
- M1 runtime: unguarded new PRX device-lost at 203 s; guard run 603 s no loss
  but stalls. The producer count-image bytes are outside the existing capture;
  targeted range/out-of-band capture is the remaining evidence step.


## Historical regressions at `fe0dfcc96e1b`

- Combined regression set (M1 29 + PM4/FSR/VideoOut/presentation): **34/34 passed**.
- Host M3 explicit 13-test set: **11 passed / 2 hardware skips / 0 failed**
  (67.45 s).
- Windows GCC targeted static check: **415 artifacts, 0 failures**; win-llvm:
  **6 PE artifacts, 0 failures**, including the rebuilt `kyty_gpu.prx`
  (`682efaf6…`) and its `libkyty_gpu.a` (`aa1fbcde…`); this is the DLL/host
  subset, not the 413 guest set.
- M1 runtime remains failed: unguarded new PRX device-lost at 203 s; guarded
  run 603 s no loss but stalls; producer capture gap remains.


## Final regressions at `aab62aaa24` (2026-12-09)

- Linux Clang combined set: **32/32 passed** (`final/regression-aab62.log`).
- M3 explicit host set: **11 passed / 2 hardware skips / 0 failed**
  (`final/m3-13-final.log`, unchanged).
- Presentation/PM4/VideoOut/capture/M4b targeted set: **9/9 passed**
  (`integration/capture-regression.log`); `kyty_shim_pipeline_demand_handoff`
  passes all four scenarios.
- `kyty_shim_async_pipeline_waits` still fails only the pre-existing
  `StartupJobsYieldToTheTitle` checks; the same check also fails with the M4b
  diff reverted. The `fe0dfcc` baseline run timed out before the same mode could
  be compared directly. It is not part of the 32-test gate.
