# Linux runtime deployment and visual evidence — 2026-12-08

Status: **branch-exact runtime staged and deployed; controlled Linux sessions are
stable. The 15-minute M1 gate is running. Loading/start artwork composition is
still under investigation.**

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

- Source: `modernization/m3-m4` at `ef21edba12ea5ac530218c24f5360e07e30cb180`
- Stage: `<data-disk>/anykyty-runtime-stage/2026-12-08-ef21edba`
- Game FPKG: `GAME00000_00-GRANDTHEFTAUTO00` (GTA VI), profile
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
  - `relinker --version` `v0.2.2-win-rust-64-gef21edba12`
- `libSceAgcDriver.prx` contains `ef21edba12ea…`; `build-info.json` reports
  `git_revision` `ef21edba…` and `git_dirty:false`.

## Controlled sessions

### 240 s windowed session (EXECZ fix)

- Command: `run_session.py --duration 240 --mem-limit-mib 512
  --env ANYPS5_FULLSCREEN=windowed --env SDL_VIDEODRIVER=x11`.
- Result: exit 124 at the requested duration, `aborted=False`; no watchdog abort.
- Window: `1116x628` (16:9), title `Grand Theft Auto VI`.
- Guest output: `1920x1080`; mouse mapping reports presented at `1116x628`,
  scale `1.7204 x 1.7197`.
- Screenshots: `<data-disk>/anykyty-test/screens-ef21-20261208/shot-{1..24}.png`.
- Content observation: the 16:9 window is correctly sized, but the loading/start
  artwork occupies a `548x307` region at the top-left of the `1116x595` client
  area with black right/bottom. This is not a host window-aspect error; it is a
  guest/loading-screen composition issue still being investigated (likely a
  video/texture quad or start-menu layout path).
- A control run with the pre-modernization `libSceVideoOut.prx` produced the same
  half-size artwork, so the Phase 7 resolution-class change is not the cause.

### 15-minute M1 gate attempt

- Command: same windowed session with `--duration 900`.
- Logs: `/tmp/opencode/run-m1-ef21.log`,
  `$HOME/arch-work/anykyty-runs/2026-12-06-gta6/evidence/session-20261208-174658.json`.
- Screenshots: `<data-disk>/anykyty-test/screens-m1-ef21/shot-*.png` every 30 s.
- Status: running at the time of this note. The 240 s run had no ring reset,
  device loss or watchdog abort.

## Remaining visual work

- Determine whether the half-size loading/start artwork is the game's intended
  start-menu split layout or a scaling bug in the loading-screen/video path.
- Reach gameplay (input/start path) and capture load-screen transitions,
  start-menu sizing, viewport/aspect and compositor behavior.
- Measure rendered FPS separately from the window-title presentation FPS.
