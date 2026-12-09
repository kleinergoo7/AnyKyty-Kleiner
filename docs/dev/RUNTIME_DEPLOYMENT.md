# Linux runtime deployment and visual evidence — 2026-12-08

Status: **the branch-exact guest PRX set is staged and deployed, and real Linux
sessions present frames. The M1 15-minute gate did not pass: the latest fresh,
unguarded, configuration-matched attempt ended at 588 s with an amdgpu ring
reset/device wedge (`kytyGpuRecord`); earlier 480 s and 203 s runs are
historical. The loading/start artwork is half-size at the top-left; its cause is
still open and the loading command buffer/FSR writes remain uncaptured.**

## Runtime composition

The runtime is the existing launcher/relinker/FPKG path, not a new runtime:

1. branch-exact guest `libs/*.prx` from the Clang build tree
   `$HOME/arch-work/noble-linux-pristine`;
2. `relinker` from that tree;
3. `libpkgstream.so` from the existing standalone pkgstream build;
4. the guest `app.elf` produced by the launcher/relinker from the FPKG, plus
   `app0` game data.

There is no CMake `app.elf` target; the earlier “app packaging mismatch” was a
stale PRX set, not a missing host application.

## Staged revision and artifacts

- Source: `modernization/m3-m4`; runtime product source
  `ef21edba12ea5ac530218c24f5360e07e30cb180`. Later `407ff7a9`/`6beb4ed`
  commits add documentation, tests and CI, not runtime product code.
- Stage: `<data-disk>/anykyty-runtime-stage/2026-12-08-ef21edba`
- Game FPKG: `GAME00000_00-GRANDTHEFTAUTO00` (the PS5 title), profile
  `GAME00000-01.002.001-<profile-id>`.
- Deployment made in place with rollback copies:
  - `opt/libs.rollback-20261208-1745` (previous PRX set)
  - `opt/libs.rollback-20261208-1630` (original pre-modernization set)
  - `opt/relinker.rollback-*`, `opt/launcher.rollback-*`,
    `opt/build-info.json.rollback-*`
- Verified hashes:
  - `run/app.elf` `a5881357be8690c22891574fc2b254fa6c7723cdeb7c434549b4f3d248ef1eba`
  - `opt/libs/libSceAgcDriver.prx` `a8352af87873da94c14dbbe6f5f2b495767beee58ec39beab4b8ba680eb54dad`
  - `opt/libs/libkernel.prx` `f2e55e50c5fcb6e40ac480fe8b6c4f5c64f1e1677bb6c5b863f2b74c31cb1fa2`
  - `opt/libs/libc.prx`, `opt/libs/libSceVideoOut.prx`, `opt/relinker` and
    `opt/libs/libpkgstream.so` are listed in the stage manifest
    (`<data-disk>/anykyty-runtime-stage/2026-12-08-ef21edba/SHA256SUMS`).
  - `relinker --version` `v0.2.2-win-rust-64-gef21edba12`
- `libSceAgcDriver.prx` contains `ef21edba12ea…`; `build-info.json` reports
  `git_revision` `ef21edba…` and `git_dirty:false` (the two intentionally
  patched 3rdparty submodules remain dirty and are excluded from the build
  revision).
- **`app.elf` caveat:** the relinked guest executable embeds no source revision.
  It is byte-identical to the `97d667fc` stage because it is produced only from
  the FPKG and the relinker, neither of which changed. The branch-exact anchor
  is the 413-PRX set, not the `app.elf` hash alone. At staging time all 413
  staged PRX files byte-matched the `ef21edba` Clang build tree, and the live
  `opt/libs` 413 files still byte-match the stage. The build tree has since been
  rebuilt for the new EXECZ regression test; the stage `SHA256SUMS` is the
  record of the deployed set.

## Controlled sessions

### 240 s windowed session (EXECZ fix)

- Command: `run_session.py --duration 240 --mem-limit-mib 512
  --env ANYPS5_FULLSCREEN=windowed --env SDL_VIDEODRIVER=x11`.
- Result: exit 124 at the requested duration, `aborted=False`; the window
  presented 3865 flips and no ring reset/device loss was recorded.
- Window: `1116x628` (16:9), title `the PS5 title`.
- Guest output: `1920x1080`; mouse mapping reports presented at `1116x628`,
  scale `1.7204 x 1.7197`.
- Screenshots: `<data-disk>/anykyty-test/screens-ef21-20261208/shot-{1..24}.png`.
- Content observation: the 16:9 window is correctly sized, but the loading/start
  artwork occupies roughly `558x313` at the top-left of the `1116x628` client
  area with black right/bottom (the earlier `548x307` measurement was the same
  region with a slightly different crop). The visible image is a complete
  16:9 frame at half scale, not a crop of a larger image: the guest is drawing
  a `960x540` region into the `1920x1080` surface. Host presentation is uniform
  (the whole guest surface is scaled to the window), so this is a guest
  loading/video quad or viewport path, not a window or aspect bug.
- A 60 s control run with the pre-modernization `libSceVideoOut.prx` produced
  the same half-size artwork (`/tmp/opencode/run-oldvideoout.log`,
  `<data-disk>/anykyty-test/screens-oldvideoout/shot-*.png`), so the Phase 7
  resolution-class change is not the cause. The guest is drawing a half-size
  quad, or its loading/video path believes the target is `960x540`.

### 240 s pixel-guard diagnostic

- Command: 240 s, `KYTY_ASYNC_PIPELINES=0`, `KYTY_GUARD_PIXEL_LOOPS=16384`,
  `APS5_OUTPUT_RESOLUTION=1920x1080`, window `1116x628`.
- Result: exit 124 at 253 s, `aborted=False`; 3106+ presented frames; no ring
  reset or device loss. Screenshots:
  `<data-disk>/anykyty-test/screens-guard-240/shot-*.png`.
- It did not reach the `0d33b277` compile (that happens after ~480 s in the
  unguarded 1280x720 run).
- A 700 s `KYTY_GUARD_PIXEL_LOOPS=16384` run at the failing 1280x720
  configuration reached 703 s (`exit 124`, `aborted=False`) with **no ring
  reset or device loss**. `0d33b277` logged `3 loops guarded after 16384
  iterations, 0 left unguarded` and produced no loop-guard mark. Presentation
  fell to ~0.01 FPS while huge compute shaders were compiled one at a time
  (`generic-not-prepared:no-recipe`, `Pipeline stall: 1 pipelines left`,
  ~5 s each). The run also hit the 16,384 pixel guard for `4b11`, `3506` and
  `02de` (three `[HACK]` marks; the notice text says 1,048,576 because of the
  known diagnostics bug). It is therefore a startup-pipeline stall (M4b) after
  three other pixel loops were capped, not a `0d33` cap result, and the pixel
  loop problem persists. It is not M1 acceptance because the title presented
  essentially no frames for the last minutes. Screenshots:
  `<data-disk>/anykyty-test/screens-guard-700/`; summary
  `evidence/session-20261208-183259.json`.

### 900 s M1 gate attempts

Both attempts are recorded; neither is M1 acceptance.

1. **Async-on, 1116x628, 17:46:58.** `KYTY_ASYNC_PIPELINES` was left at its
   default (1), so this attempt could not satisfy the milestone's async-off
   requirement. It was stopped at 17:55:25 (~507 s) after frame presentation
   stalled in pipeline creation (`generic-not-prepared:no-recipe`); there was
   no session summary JSON. Screenshots:
   `<data-disk>/anykyty-test/screens-m1-ef21/`.
2. **Async-off, 1280x720, 17:55:42.**
   `--env KYTY_ASYNC_PIPELINES=0 --env APS5_OUTPUT_RESOLUTION=1280x720
   --env ANYPS5_WINDOW_SIZE=1280x720`. It compiled the pipeline for
   `0d33b277a4446adf`, then ended at **480 s, exit 65** with
   `[kyty] GPU device lost: vkGetSemaphoreCounterValue returned
   ErrorDeviceLost (-4)` (`game-20261208-175542.log:16309-16311`). The kernel
   logged `amdgpu 0000:26:00.0: ring gfx timeout, but soft recovered` at
   18:03:32 and created a device coredump. This is a real GPU ring timeout,
   not a clean stop. Evidence:
   `$HOME/arch-work/anykyty-runs/2026-12-06-title-tools/evidence/session-20261208-175542.json`,
   `/tmp/opencode/run-m1-cache.log`,
   `<data-disk>/anykyty-test/screens-m1-cache/`.
- The 1280x720 attempt is the closest M1 evidence: async-off, 480 s, no
  gameplay reached, ring timeout after the known pixel shader `0d33b277` was
  compiled. **M1 remains failed/blocked**; the remaining work is the pixel-loop
  path in [M4A_LOOP_SEMANTICS.md](M4A_LOOP_SEMANTICS.md) plus the startup
  compute-pipeline preparation (M4b) seen in the 700 s diagnostic.
- The title's `FPS:` value is presentation cadence, not rendered FPS; the
  parenthesized number is the presented frame count. Rendered FPS has not yet
  been measured separately.
- **Cache caveat:** the 700 s guard diagnostic shared `_PipelineCache` with the
  unguarded runs and did not set a distinct `KYTY_SHADER_CACHE_STAMP`. Before the
  next M1 run, use a distinct stamp (or clear the cache) so a guarded pipeline
  cannot be served as an implicit cap.

## Remaining visual work

- Determine whether the half-size loading/start artwork is a guest quad, a
  video/texture scaling path, or a `sceVideoOut` attribute negotiation issue.
  Log `sceVideoOutSetBufferAttribute` dimensions and the loading draw's
  viewport/scissor/quad constants next.
- Reach gameplay and capture load-screen transitions, start-menu sizing,
  viewport/aspect and compositor behavior.
- Measure rendered FPS separately from the window-title presentation FPS.


## Phase 8 continuation — M4b/M4a/M3/graphics

- New runtime PRX set at `4d0fa940`/`ca5e147086` includes M4a diagnostics, M4b
  demand/recipe/store work, the M3 mirror fix and the guarded FSR window path.
- The unguarded PRX reached 3323 flips and then `VK_ERROR_DEVICE_LOST`
  (`amdgpu ring gfx timeout`) at 203 s. The same PRX with
  `KYTY_GUARD_PIXEL_LOOPS=16384` ran 603 s with no device loss, but stalled at
  3327 flips in pipeline preparation. It **did** hit the 16,384 pixel guard:
  seven `[HACK] pixel loop left by the loop guard` marks (`4b11`, `1ad0f8de`,
  `3506`, `02de`, `8958c5c6`, `cbf01d0c`, `8ba4a6db`). The run was async-on at
  1116x628 with a diagnostic guard, not the async-off M1 gate.
- M4a ISA analysis shows the known pixel loops are bounded 16-bit guest-count
  loops (<=65,535), not an EXEC/WQM mask. The count producer is a 3D
  `R32_UINT` image at `0xfbd7e10000` (160x90x13); its bytes are outside the
  existing capture, so the remaining evidence step is a targeted out-of-band
  range capture.
- M4b: a warm run restores 1632 modules/905 pipeline handles and 0 manifest
  builds, but that run (session `20261208-214320`) ended with a SIGSEGV in a
  RADV driver thread at ~200 s. The 0-compile claim is manifest-only and is not
  a stable zero-compile title session. The abrupt `timeout --kill-after=20`
  also left `.unclean`; the harness now waits 180 s after SIGTERM and
  `run_session.py` waits `duration+240`.
- The guarded FSR window upscale is committed (`ca5e147086`); it is inert unless
  `PA_SC_FSR_ENABLE` is written. The `sceVideoOut` per-group extent hypothesis
  is disproven by audit and a regression test (`905ecf13e5`). The loading path
  still presents out-of-band and the FSR/front-end command buffer is
  uncaptured; this is the remaining graphics proof gap, not a stretch.

## Fresh-cache unguarded M1 at `aab62aaa24` (2026-12-09)

- Deployed 413-PRX Linux Clang runtime at `aab62aaa24`; relinker
  `v0.2.2-win-rust-91-gaab62aaa24`; `libSceAgcDriver` `cb38261f…`.
- 900 s async-off run at 1116x628 → 1920x1080 with an emptied `_PipelineCache`,
  no `KYTY_GUARD_PIXEL_LOOPS`, distinct stamp `0x6d316672657368`.
- Result: **failed** at 588 s with `amdgpu ring gfx timeout`, device wedged;
  the kernel names the `kytyGpuRecord` thread. No guard marks (guard unset).
  Evidence: `m1/fresh-0x6d316672657368/` (`session.log` shows exit 65 at 588 s, `kernel.txt`; `result.txt` records only the wrapper rc).
- The count image remains GPU-local and could not be sampled by host backing;
  see `M4A_LOOP_SEMANTICS.md` and `shader-count/REPORT.md` §5.

## Validated count-loop M1 rerun (2026-12-09, `0bf918b9`)

The producer-range validation removed the 16,384/65,536 count-loop path. A fresh
configuration-matched, unguarded 900 s run then completed **907 s with no ring
reset and no device loss** (`m1/fresh-0x6d316672657377/`, 30 screenshots). The
screenshots are valid 1920x1080 nonblack images.

However, this is **not a rendering/FPS pass**: the log records
`[kyty-gpl] stalls 1038 total 666.151 s`, repeated
`compute-sync ... unknown-program:code-store-empty`, and the last ~300 s at
~0 frames. `driver_compile_calls=1039`, so this is blocking runtime pipeline
compilation/precook coverage, not a device loss. The remaining M1 acceptance
blocker is continuous rendered FPS, not the old ring timeout.
