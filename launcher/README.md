# AnyKyty v0.3.0 launcher

> The library is `libpkgstream.so` on Linux and `libpkgstream.dll` on Windows.
> The launcher selects the platform filename automatically.


A graphical, per-game launcher for the experimental AnyKyty v0.3.0 build. It
accepts an FPKG, an `app0.zar`, or an extracted game folder, streams only the
executable and bundled modules out for relinking, runs the project's
`relinker`, detects the host graphics stack, applies adaptive graphics presets,
launches the converted game, and displays rendered FPS separately from
presentation FPS.

The launcher is a Python 3 standard-library application with a Tkinter UI. It
does not contain game assets, screenshots, proprietary SDK material, or a copy
of the emulator. It is an experimental release; it makes no compatibility
claims.

## Requirements

- Python 3.10 or newer with Tkinter (`python3-tk` / `python3-tkinter`).
- The AnyKyty v0.3.0 runtime:
  - `relinker` from the matching build (`ANYPS5_RELINKER_ONLY=ON` is enough),
  - the `libpkgstream.so` built and shipped with the release from the source in
    the repository, in the install/runtime layout (required for FPKG input;
    `.zar` and folder input use the shared `anykyty-tool` helper),
  - the built runtime libraries directory (normally `core/libs/libs` with the
    `*.prx` files),
  - an FPKG the emulator can stream.
- A Vulkan-capable AMD, NVIDIA, or Intel GPU with its normal driver.
- The shared `anykyty-tool` helper, shipped beside the launcher; it provides
  ZArchive reading and CPU feature detection.
- For SELF/fSELF executables, the project's `tools/unwrap_self.py` helper.
  The launcher detects its absence and gives an actionable message. A package
  whose executable is already a plain ELF does not need the helper.

No third-party Python packages are required. See `requirements.txt`.

## Safety and scope of this delivery

- The tests are CPU-only and never start the emulator, `app.elf`, the GPU
  precompiler, or a Vulkan workload. Hardware detection in tests is mocked.
- The launcher never writes inside the core source tree. It writes profiles,
  logs, the converted `app.elf`, and generated input mappings under the user
  data directory. A private runtime copy of the shipped `libpkgstream.so` is
  loaded only to keep the C library's package state isolated.
- It never deletes user files. "Reset regenerable caches" asks for confirmation
  and removes only the launcher-known `_PipelineCache`, `shader-cache`, and
  `VkCache` directories below the game's run folder.
- It never requires full package extraction. The selected executable and the
  files in `sce_module`, `sce_modules`, or `prx` are streamed into the profile
  work folder. `sce_sys` is staged because the runtime opens it through stdio.
  FPKG data is streamed through `ANYPS5_PKG` + `libpkgstream.so`; a `.zar` is
  opened in place through `ANYPS5_APP0_ZAR`; a folder's `app0` tree is staged
  in the run directory.

## Quick start

```sh
./run-launcher.sh
```

or:

```sh
python3 launcher.py
```

1. Choose an FPKG or `app0.zar` with **Browse…**, or a folder with **Folder…**,
   then click **Inspect**. A folder that contains `app0.zar` but no extracted
   executable is inspected through that archive automatically.
2. Review the detected title, content version, and executable path.
3. Confirm the relinker and libraries paths in **Advanced / Debug**. The
   shipped `libpkgstream.so` is auto-detected from the install/runtime layout
   unless `ANYPS5_PKGSTREAM` overrides it; the SELF helper is only needed for a
   SELF/fSELF executable.
4. Click **Prepare executable**. Progress and relinker output appear in the
   **Log** tab.
5. Choose a graphics preset on the **Graphics** tab. The hardware panel shows
   the classification and its evidence.
6. Click **Launch**.

The launcher can remember the last package and profile. Use
`--data-dir PATH` or `ANYKYTY_LAUNCHER_DATA` to use another user data
directory. On Linux the default is
`$XDG_DATA_HOME/AnyKytyLauncher`, or `~/.local/share/AnyKytyLauncher` when
`XDG_DATA_HOME` is unset or relative.

## Per-game profiles and isolation

Every profile directory is keyed by title id, content version, and a content
fingerprint of the selected FPKG (size plus sampled beginning and end). Two
different packages therefore get different profile directories even if their
metadata is missing or identical. The profile contains:

```text
<data>/profiles/<key>/
  profile.json          settings, package identity, prepared executable path
  work/                 streamed relinker inputs and intermediate files
  run/
    app.elf             converted executable (generated)
    libs -> ...         link to the configured runtime libraries
    anyps5-input.ini    generated mapping (unless a custom file is selected)
    _PipelineCache/     regenerable shader/pipeline cache
    _FrameProfile/      frame-profile data written by the emulator
    anyps5-report.json  run report (written by the emulator at exit)
  logs/                 launcher and run logs
```

`ANYPS5_PKG` and `ANYPS5_PKGSTREAM` are set for the launched process, so the
emulator reads the original package. They are set after the user's environment
overrides, which prevents one profile's package from leaking into another.

## Direct FPKG streaming

The launcher uses the project's C ABI from `libpkgstream.so`:

- `pkg_stream_open`
- `pkg_stream_lookup`
- `pkg_stream_read`
- `pkg_stream_list_path`

The package root is listed read-only, and the executable is found by a bounded
case-insensitive search for standard names such as `eboot.bin`, `eboot.elf`,
`eboot`, and other `.elf` entries. `sce_sys/param.json` (or `param.sfo`) is read
for title metadata. Only the chosen executable and the files directly inside
the standard module directories are streamed out. No archive-wide extraction
is performed.

Each `PkgStream` instance loads a private copy of the shared library, so the
library's process-global open-package state cannot leak between inspections.
This is an implementation detail; the public contract remains the C ABI above.

`libpkgstream.so` is built and shipped with the release from the source
included in the repository. It is part of the release install. The launcher
looks for the installed library in this order:

1. the Advanced path,
2. the `ANYPS5_PKGSTREAM` override,
3. `ANYKYTY_LIBPKGSTREAM` (launcher alias),
4. the install/runtime layout: `runtime/libpkgstream.so`, `lib/libpkgstream.so`,
   or `libpkgstream.so` beside the launcher,
5. a configured source tree's runtime/build locations,
6. `PATH`.

The launcher verifies that the selected file exists, is a regular readable
file, and optionally matches an expected SHA-256 entered in Advanced settings.
The release artifact audited on 2026-12-02 has:

```text
sha256 93ae11c04f30075e2831f953c46f7130b8504b27a9190141673a33998cf025ca
```

The **Use tested hash** button fills that value. It is optional: the matching
release build may legitimately differ from the audited artifact. A mismatch of
a value you entered is blocking; a difference from the audited hash is shown as
a warning with evidence.

If `libpkgstream.so` is missing, unreadable, cannot be loaded, or cannot open
the package, the launcher reports an incomplete or broken installation and
names the expected install/runtime path. The chosen FPKG is also checked for existence and readability
before a launch.

## Executable preparation

1. The selected executable is streamed to `work/inputs/eboot.raw`.
2. A plain ELF is used directly. A SELF/fSELF container is passed to the
   configured `tools/unwrap_self.py` helper; the output must be a plain ELF.
3. The bundled module files are streamed to their relative paths under
   `work/inputs/`, and SELF modules are unwrapped the same way.
4. The launcher runs:

   ```text
   relinker --sce-module-path <work>/inputs [--to-intel] [--registry] -- <eboot.elf> <work>/app.elf.new
   ```

5. `app.elf.new` is verified as an ELF and atomically moved to
   `run/app.elf`. A failure leaves the previous executable in place.

The relinker's exit code and output are shown in the log. Common failures
(missing modules, SELF input, old glibc, missing executable) get an actionable
hint. The launcher never passes `--autorun`.

## Hardware detection and classification

Detection uses:

- `/sys/bus/pci/devices` for display-class PCI devices, vendor/device ids,
  driver symlinks, `boot_vga`, and reported VRAM,
- `/proc/cpuinfo` and `/proc/meminfo`,
- `lspci -Dnnk` when available,
- optional `nvidia-smi` for NVIDIA memory enrichment,
- an optional, read-only `vulkaninfo --summary` plus extension/feature text
  when the user enables the safe capability query.

The Vulkan query enumerates devices and parses names, driver, API version,
extensions, and boolean features. It does not render, dispatch, or benchmark.
It can be disabled in Advanced settings or with `--no-vulkan-query`.

The launcher classifies the selected GPU as:

- **Supported**: recognized vendor and driver, Vulkan 1.2+, sufficient
  reported graphics memory (4 GiB discrete or 12 GiB shared), and confirmed
  fragment-shader barycentric support.
- **Experimental**: recognized hardware but one or more conservative criteria
  are unconfirmed or below the threshold, including AMDVLK, low/unknown VRAM,
  or missing barycentric support.
- **Untested**: no Vulkan device, an unknown vendor, a software renderer, or a
  driver that cannot be identified.

The Hardware panel lists the exact evidence (vendor, device, driver, API, VRAM,
system RAM, and each criterion). This is not a compatibility guarantee.
Launching an **Untested** configuration requires the explicit Advanced option.

Memory budgets, resolution scale, async compilation, compile worker count,
upscaler, pipeline libraries, descriptor writes, native ray tracing, and the
conditional Polaris/RADV workaround are derived from the detected values. The
launcher does not hardcode a particular card, CPU, or local test-machine value.

## Graphics presets

| Preset | Scale | Async pipelines | Memory budget | Notes |
|---|---|---|---|---|
| Potato | 0.50 | 0 | smallest share | conservative fallback |
| Low | 0.67 | 1 | low share | FSR output scaling |
| Medium | 0.83 | 1 | medium share | default for many 4–8 GiB cards |
| High | 1.00 | 2 | automatic | no launcher-imposed cap |
| Custom | user | user | 0 = automatic | no automatic changes |

The exact output sizes come from the display and the scale, rounded to even
pixels. Potato, Low and Medium compute a budget from VRAM (or shared memory for
integrated GPUs), system RAM and the preset share, with a reserve for the
desktop and driver allocations. High and Custom leave the budget unset (0), so
the runtime uses its own device-derived limit instead of a second, tighter
launcher cap. The formula is in `anykyty_launcher/presets.py`.

The Polaris workaround is enabled only when the selected device is detected as
Polaris-class and the driver is RADV; it is never a global default. Every
hardware-relevant setting is exposed on the Graphics, Input, or Advanced pages.

## Input mapping

The Input tab writes `anyps5-input.ini` in the profile's run folder and sets
`ANYPS5_INPUT_CONFIG` to it. It exposes stick deadzones, mouse sensitivity, and
an optional confirm/cancel swap. A custom mapping file can be selected instead;
the launcher does not modify it.

## Rendered FPS vs presentation FPS

The two values are displayed separately and never combined into a gameplay FPS
claim:

- **Rendered FPS** is parsed from the frame profile: a `summary.json` value
  when present, otherwise complete (non-partial) `frames.jsonl` records over
  their time window. Basis: completed flips.
- **Presentation FPS** is parsed from `anyps5-report.json`:
  `run.averageFps` or `run.framesPresented / run.fpsWindowSeconds`. When the
  report is not yet written, a present/window-title log sample can be shown and
  is labelled as such.

The parser is in `anykyty_launcher/fps.py` and has unit tests for report,
frame-profile, and log formats. A missing report after a crash is reported as
unavailable, not as zero.

## Progress and logs

- Inspection reports package metadata and warnings.
- Preparation has a determinate stream phase and a relinker phase, with each
  child line in the Log tab.
- During a run, the launcher shows loading/shader activity from the log and
  polls the frame profile for rendered FPS.
- At exit, it parses the run report and latest frame profile and shows both FPS
  values with their source.
- Logs are written under `<profile>/logs/` and mirrored in the Log tab. The
  launcher never uses a shell; paths with spaces are preserved as single
  arguments.

## Cache reset

Only these generated directories under the game's `run/` folder are candidates:

```text
_PipelineCache
shader-cache
VkCache
```

The confirmation dialog lists paths and sizes. Symlinks are refused rather than
followed. The executable, saves, reports, frame profiles, logs, and any other
user file are left alone.

## Tests

```sh
python3 -m unittest discover -s tests -v
# or, when pytest is installed:
python3 -m pytest -q
```

The suite covers presets, validation, FPS parsing, config persistence,
hardware detection with mocked sysfs/lspci/Vulkan input, package discovery with
an in-memory stream, relinker command construction and failure paths, launch
environment construction, and safe cache reset. No emulator, real FPKG, or GPU
workload is used. `TEST_OUTPUT.txt` records the CPU-only run.

The current test environment does not ship Tkinter, so the UI itself was
syntax-checked and the non-UI logic was tested; see `RESULT.md` for the exact
limitation.

## Integration notes

This launcher is distributed as part of the AnyKyty v0.3.0 release and follows
the project's GPL-2.0 licensing; see the core release for the full licence and
third-party notices. It invokes the project's tools but does not vendor them.

See `docs/INTEGRATION.md` for the environment contract, expected tool paths,
package layout assumptions, and the small number of hooks that may need
adjusting when the core project changes.
