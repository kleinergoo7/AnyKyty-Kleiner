# Quick start

This page takes you from a release archive to a first launch, explains the
v0.1.0 launcher, and shows how to remove everything without touching the rest of
your system. Read [COMPATIBILITY.md](COMPATIBILITY.md) first: v0.1.0 is an
experimental developer preview, and "it starts" is not a compatibility claim.

## 1. What you need

- **Your own legally dumped, decrypted PS5 title.** AnyKyty never provides
  games, keys or firmware. A raw FPKG is enough for the streaming path; the
  launcher prepares the executable from it.
- **A 64-bit Linux or Windows host** with a Vulkan 1.1+ driver that exposes the
  features AnyKyty requires. The hard requirement is sparse binding plus a
  sparse buffer large enough for the guest-memory mirror; see
  [GPU requirements](COMPATIBILITY.md#gpu-requirements).
- **Enough system RAM and disk.** Large open-world titles can consume far more
  host memory than the reference machine's 24 GB during world load. No validated
  minimum exists for v0.1.0. Keep free disk for the shader/pipeline caches,
  which can be several GB per title.
- **Python 3 + Tkinter for the launcher.** Install `python3-tk` on
  Debian/Ubuntu, `python3-tkinter` on Fedora, `tk` on Arch, or `python3-tk` on
  openSUSE. The launcher will not start without Tkinter.
- **A build or a release archive.** If you are building, follow
  [BUILDING.md](BUILDING.md). If you have an archive, continue here.

> **Tested scope.** The reference RX 580 / RADV machine reached real rendering
> in several runs, with no new machine-check event. Sustained gameplay is still
> not demonstrated, and high-memory-budget runs exposed an unresolved image
> allocation failure and host-RAM exhaustion (see
> [KNOWN_ISSUES.md](KNOWN_ISSUES.md)). Do not infer that a configuration was
> validated because it is listed here.

## 2. Install without disturbing the system

The preview is designed to be self-contained. The exact archive layout is
produced by the packaging step; the principles are:

1. **Extract, do not overwrite system packages.** A per-user location is
   simplest:
   ```sh
   mkdir -p "$HOME/.local/opt"
   tar -xf <release-archive> -C "$HOME/.local/opt"
   ```
   Keep the resulting directory; the launcher, runtime libraries and helper
   tools live inside it.
2. **Do not copy AnyKyty's libraries into a system library directory.** The
   `.prx` files are loaded from the converted title's `libs/` directory, not
   from `/usr/lib`. Installing them system-wide is unnecessary and can break
   other software.
3. **Configuration and caches stay per-user.** The launcher writes its settings
   and logs to the per-user directories shown in its Settings/About page, and
   the title writes `_PipelineCache/` (or the configured cache directory),
   `_FrameProfile/` and save data beside its runtime directory. The runtime does
   not need system-wide files; any optional
   desktop integration the launcher offers is per-user.
4. **Launch the launcher**, not `app.elf`, for normal use. Running the converted
   executable directly is supported for debugging, but the launcher supplies the
   FPKG, preset, cache location and input configuration.

If you built from source instead, the equivalent output is produced in your
build tree; [BUILDING.md](BUILDING.md#install-and-removal) explains a
non-destructive staging layout.

### Removing it

Delete the application directory you extracted. Then, only if you want to
remove user data too, delete the configuration, cache and runtime directories
listed in the launcher's Settings/About page. Saves and the shader/pipeline
cache (by default the `_PipelineCache/` folder beside the runtime, or the path
set in Advanced) live under user-controlled locations, not in a system location.
The extracted preview archive does not register itself with the system package
manager, so there is no uninstall hook and no system-wide state to repair. If
you installed through a distribution package instead, remove it with that
package manager and follow its documentation for user data.

## 3. The v0.1.0 launcher

The launcher is the supported front end. Its job is to turn "I have an FPKG"
into "the right process starts with the right settings", without making you
edit environment variables by hand.

<!-- Screenshot placeholder: launcher main window, game library and selected
     title. Capture later from the shipped launcher. No game artwork. -->

### 3.1 FPKG selection and automatic executable preparation

1. **Choose the FPKG.** The launcher reads the package's title metadata and
   lists the title ID, content version and any bundled modules it can see. It
   does not modify or extract the package in place.
2. **Prepare the executable.** On first use, the launcher invokes the relinker
   to produce a native executable and the runtime directory layout:
   `app.elf` (Linux) or `app.exe` (Windows), `libs/`, `app0/` and the converted
   guest modules. Preparation is idempotent: a later launch reuses an up-to-date
   runtime and rebuilds only when the source executable, relinker or selected
   options changed.
3. **Prepare the runtime.** The launcher writes the configuration it needs
   (`anyps5-input.ini` when you customise input, entitlements when you choose
   to declare add-ons, a runtime recipe) and points the process at the FPKG
   through `ANYPS5_PKG` and the pkgstream library. It does not copy the whole
   game out of the package.
4. **Check before launch.** Disk space, writable runtime directory, GPU
   features, Vulkan loader, pkgstream library and the presence of the converted
   executable are checked before the window opens. Failures are reported in the
   launcher with the underlying message and a log path.

**Package streaming library.** The `libpkgstream` library is built from source in this
repository (vendored GPL-2.0-only KytyPS5 package-reader code under
`core/kyty/common/pkg/**` plus the in-tree shim). Build it with
`cmake -S pkgstream -B build-pkgstream -G Ninja` then
`cmake --build build-pkgstream -j2`; the target is `libpkgstream`. This path builds for Linux (`libpkgstream.so`) and Windows
(`libpkgstream.dll`). A release
archive may include the built library, while the git repository stays
source-only. The documented build used GCC 16.2.1, so CI `g++-14` may produce a
different binary. A full extraction is not required. Older
prebuilt copies may predate the shim's exception fix, so build the current
target rather than reusing an old binary. The launcher requires Python 3 +
Tkinter and locates the installed `libpkgstream.so`; set the path in Advanced
only if discovery fails. See
[BUILDING.md](BUILDING.md#package-streaming-library-libpkgstreamso).

If preparation fails, the launcher keeps the previous working runtime and
shows the relinker output. It does not delete your dump or your caches.

### 3.2 Presets

Presets are starting points, not compatibility promises. They set a coherent
group of options; every value remains visible and editable in **Custom**.

| Preset | Intended use | What it changes |
|---|---|---|
| **Potato** | Very tight VRAM/RAM, weak or older GPUs, troubleshooting | Lowest reported render resolution, conservative memory budget, aggressive async compilation, simplest presentation path |
| **Low** | 1080p-class output on modest hardware | Reduced reported resolution, conservative budgets, async pipelines on |
| **Medium** | Default starting point on unknown hardware | Balanced budget and resolution, async pipelines on, native features when detected |
| **High** | GPUs with headroom | Higher reported resolution, larger budget, native ray tracing and pipeline features when available |
| **Custom** | You know what you are doing | Every setting exposed; no hidden overrides |

No preset contains a hardcoded value for the reference RX 580, the reference
24 GB of RAM, a particular cache stamp or a local runtime path. Values are
derived from detected capabilities and then clamped by the preset. The launcher
shows the effective values before launch.

### 3.3 Resolution scaling

Two different things are called "resolution", and the launcher keeps them
separate:

- **Reported output resolution** — what the title is told the display is. This
  changes how many pixels an adaptive title renders. It is the main lever for
  GPU load.
- **Presentation scaling** — how the title's image is fitted to the window.
  Bilinear is the safe fallback; FSR 1, CMAA2 and RCAS are optional
  presentation filters when the GPU and the selected mode support them.

Lowering the reported resolution is the reliable way to reduce GPU work.
Presentation upscaling changes how the result looks, not how much the title
renders. See [COMPATIBILITY.md](COMPATIBILITY.md#resolution-and-scaling) for
the underlying settings.

### 3.4 Async shader compilation

The first launch of a large title can compile shaders and pipelines for a long
time. The launcher exposes three behaviours:

- **On (default)** — build a missing pipeline on a background worker while the
  draw waits briefly; if the worker has not started it, build it on the draw
  thread. No draw is skipped.
- **Aggressive / cache-first** — let more draws try the driver cache or ready
  stage libraries first, then build immediately if that fails. Can reduce
  stalls in steady state, at the cost of different first-frame behaviour.
- **Off** — build every pipeline on the draw thread. Useful to isolate a
  driver or cache problem; usually the slowest option.

Async compilation does not make compilation free. It moves work and hides some
of it; a first run can still stall. Precooking is the durable fix
([EMULATOR6_KNOWLEDGE.md](EMULATOR6_KNOWLEDGE.md#7-shader-and-pipeline-caches)).

### 3.5 Memory budgets

The default budget is **adaptive**, not a fixed number:

- On a discrete GPU, each large device-local heap is limited from the driver's
  reported budget, less a reserve for the desktop and for driver allocations
  the budget extension does not count.
- Texture, image and mirror caches follow that target and spill or evict rather
  than failing the allocation where the backend allows it.
- Host-side guest-heap retention and pipeline-compile admission have their own
  limits, derived from available memory.
- `0` in **Advanced → Memory budget** means automatic: the launcher leaves the
  device budget unset and the runtime uses its own device-derived limit. High
  and Custom presets use this by default, so the launcher does not impose a
  second cap on a fast card. Lower is not always better: a device budget set too
  low can push allocations into host-visible memory and increase system RAM
  pressure.

The reference machine's values are not defaults. Use the launcher's detected
values unless you are testing a specific theory.

### 3.6 Input mapping

Controllers are discovered through SDL; up to four are supported concurrently.
Keyboard and mouse work without a controller. The launcher exposes the common
actions and opens the input file for full editing. Defaults include:

- **Cross** Return/Space, **Circle** C, **Triangle** I, **Square** left mouse.
- **L1** Q, **R1** E/Alt, **L2** R/mouse 4, **R2** right mouse.
- **Options** Escape; arrows for the D-pad; WASD and FGTH for sticks.
- **F1** reload input mapping, **F2** borderless, **F5/F6/F8** volume,
  **F7** mouse-as-stick, **F9** controller status, **F10** performance overlay,
  **F11** fullscreen, **F12** screenshot.

Custom bindings live in `anyps5-input.ini` beside the converted executable;
per-title files use `anyps5-input.<TITLEID>.ini`. A bad line stops the title
with the file and line number rather than being silently ignored. The complete
input reference is shipped in the source tree as `docs/user/INPUT_MAPPING.md`.

### 3.7 GPU feature detection

Before launch, the launcher shows what it detected:

- Vulkan device name, vendor, driver and API version.
- Whether the device exposes the required sparse-binding features and can bind
  the guest mirror.
- Whether native ray tracing (`VK_KHR_ray_query`), graphics pipeline libraries,
  pipeline binaries and fragment-shader barycentric are available.
- The driver-reported memory budget and the effective AnyKyty budget.
- The surface/presentation modes available on the current compositor.

Feature use is then selected from detection plus the preset:

- Ray tracing: native when supported, emulated when not, with the choice shown
  and overridable.
- Graphics pipeline libraries: not used on RADV, where some fast-linked
  pipelines hang the GPU; used elsewhere when the driver advertises the
  required properties.
- Fragment-shader barycentric: enabled only when reported. On devices without
  it (including Polaris-class AMD), the renderer warns and uses the fallback
  path; some titles may render incorrectly.
- Host memory imports: DMA-BUF preferred, host-pointer import next, copy
  fallback last. The choice is logged.
- Presentation: FIFO is the safe default; mailbox/immediate are offered when
  the surface supports them.

A missing **required** feature is a clear refusal, not a silent degrade. The
guest-memory mirror currently has no fallback: a device that cannot provide it
stops with a `[kyty-mirror] no mirror:` message. Optional features degrade with
a visible warning or log line.

### 3.8 Basic and advanced/debug separation

- **Basic:** FPKG, title, preset, reported resolution, display, fullscreen,
  FPS cap, controller mapping, start/stop, log location.
- **Advanced:** explicit device budget, host-cache limits, cache location,
  async mode, pipeline cache load/save limits, ray-tracing mode, pipeline
  libraries, shader cache reset, precook, environment overrides, vendor/driver
  workarounds.
- **Debug/developer:** per-run logs, frame profiles, telemetry, Vulkan
  validation, shader variant logging, hang snapshots, crash dumps.

Debug controls are off by default and are not needed to play. Anything that
changes rendering or memory behaviour says so in the UI before it is applied.

**Cache location.** By default the shader/pipeline cache is `_PipelineCache` in
the title's working directory. Advanced exposes a cache-directory setting,
backed by `KYTY_PIPELINE_CACHE_DIR`. Unset or empty keeps the default. A
relative path is resolved from the working directory; an absolute per-user path
is usually clearer for a launcher-managed install. Changing the location does
not migrate the old cache: the new directory starts empty unless you copy a
compatible cache into it, and a cache from another build or GPU is invalidated
anyway. Make sure the path is writable.

### 3.9 Rendered versus presentation FPS

The launcher's performance panel shows two labelled values:

- **Rendered** — new frames produced by the title's GPU work.
- **Presented** — frames handed to the window/presenter.

They can differ because of vblank pacing, present mode, the FPS limit, early
flip, duplicate frames or a title that renders only when something changes.
The overlay must never label presentation cadence as gameplay FPS. For
measurement, use the telemetry described in
[STATUS.md](STATUS.md#rendered-fps-versus-presentation-fps).

### 3.10 Error messages you may see in the launcher

The launcher surfaces the runtime's own message rather than replacing it. The
most common preflight failures are:

- No usable GPU / missing required feature — the device list and the missing
  feature are shown; see [GPU requirements](COMPATIBILITY.md#gpu-requirements).
- `ANYPS5_PKG is set but libpkgstream could not open it` — the package path or
  the pkgstream library is wrong; the launcher offers to re-detect both.
- Relinker failure — the conversion log is shown, including patch mismatches and
  unsupported instructions.
- Low disk or unwritable runtime directory — preparation stops before writing.
- PS4 (GNM) title — not supported by the Kyty driver; the launcher says so
  before conversion.

## 4. First launch checklist

1. Start with **Medium** unless you already know the hardware is tight.
2. Let the first launch finish its preparation. Do not kill it during shader
   compilation; that can leave a partial cache. The cache is designed to
   recover, but a clean shutdown is better.
3. Watch the launcher's memory and GPU panel. If system memory falls toward the
   point where the desktop swaps, stop and lower the preset (`Low` or
   `Potato`), not just the resolution.
4. Note whether the title reached a menu, a loading screen, a rendered scene or
   gameplay. "Rendered" and "playable" are different results.
5. If it fails, capture the log and the launcher's detected-hardware block.
   [TROUBLESHOOTING.md](TROUBLESHOOTING.md) lists what to include.

## 5. Screenshots

Screenshots of the launcher and settings pages are **placeholders to be
captured later** from the shipped build. They must show only the launcher UI,
never copyrighted game content. Suggested captures:

- Launcher main window with a title selected.
- Preset selector with effective values.
- GPU feature-detection panel.
- Advanced settings, collapsed by default.
- Rendered/presentation FPS panel.

Do not publish screenshots containing game artwork, title screens, cutscenes,
characters or any other copyrighted content.

## 6. Where to go next

- Build from source: [BUILDING.md](BUILDING.md)
- Hardware evidence and tiers: [COMPATIBILITY.md](COMPATIBILITY.md)
- Current defects: [KNOWN_ISSUES.md](KNOWN_ISSUES.md)
- Error recovery: [TROUBLESHOOTING.md](TROUBLESHOOTING.md)
- Security and safe execution: [SECURITY.md](SECURITY.md)
- Technical background: [EMULATOR6_KNOWLEDGE.md](EMULATOR6_KNOWLEDGE.md)
