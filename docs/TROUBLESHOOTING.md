# Troubleshooting

Start with the launcher's error text and the detected-hardware block. The
launcher preserves the runtime's own message, so the strings below are usually
enough to identify the failure. If a message is not here, search the log for
`FATAL:`, `terminate called`, `ErrorDeviceLost`, `[kyty-`, `[gpu]`, `[memory]`
and `[module]`.

v0.1.0 is experimental. A failure is not automatically a regression, and a
successful start is not a compatibility claim.

## First checks

1. **Is the GPU requirement met?** Sparse binding/residency, a sparse queue and
   timeline semaphores are mandatory. See
   [GPU requirements](COMPATIBILITY.md#gpu-requirements).
2. **Is the runtime complete?** The converted executable, `libs/`, `app0/` and
   the converted guest modules must exist. The launcher prepares them; a manual
   run can miss one.
3. **Are the caches consistent with the build/GPU?** A build-stamp or
   device/driver mismatch silently invalidates caches. Expect recompilation.
4. **Is the machine under memory pressure?** Watch system RAM, swap and the
   launcher's memory panel. A title that reaches world load can exhaust host
   RAM even when the GPU has headroom.
5. **Is another process using the GPU or the controller input file?** Run one
   title at a time.

## GPU and device selection

### `Could not find suitable device: ... sparseBinding is not supported`

The device or driver does not expose the required sparse feature. This is a
hard requirement. Update the driver; if the device still lacks it, it cannot run
v0.1.0. The message lists the devices Vulkan reported.

### `[kyty-mirror] no mirror: ...`

The device passed enumeration but could not create/bind the guest-memory
mirror. The suffix states the reason (sparse buffer refused, unsupported page
size, missing device address, missing timeline semaphore, memory-type problem).
There is no fallback. Try another driver/GPU; report the full line.

### `ANYPS5_GPU` selects nothing / error lists devices

`ANYPS5_GPU` is a case-insensitive substring of the Vulkan device name. Use a
shorter unique fragment (for example `radeon`, `geforce`, `arc`). An empty value
keeps automatic selection. The error lists the names that were found.

### Software renderer selected under Xvfb or a headless session

Without presentation support, a software Vulkan device (lavapipe/llvmpipe) can
be selected and the title may still run, very slowly. Set `ANYPS5_GPU` to the
real device name and check the launcher's detected GPU. A headless compositor
with DRI3 (for example a Weston headless setup with Xwayland) may be needed for
a real GPU. Do not treat a software-renderer run as a hardware result.

### `vkQueueSubmit failed: ErrorDeviceLost` / driver reset

The GPU context was lost. v0.1.0 reports it and stops; it does not recover the
device. Restart. If reproducible, record the GPU/driver, whether caches were
cold, the last shader/pipeline activity and the scene. On RADV, do not force
pipeline-library paths that the build disables by default.

## Memory

### Host RAM falls toward exhaustion during load

This is the known world-load stop
([KI-2](KNOWN_ISSUES.md#ki-2-host-ram-exhaustion-during-world-load)). Guest
pages pinned by imports accumulate. Lowering resolution or device budget helps
other pressure but does not fix import residency.

Actions:

- Close other applications and browser windows.
- Keep some swap available, but do not rely on it as a fix; heavy swapping
  makes the stall worse.
- Lower the launcher preset (`Low` or `Potato`) and the reported resolution.
- Watch for `[gpu] host import budget`, `[kyty-mem]` and texture-cache lines in
  the log; include them in a report.
- Do not disable overcommit, memory protection or the OOM killer to force a
  run. That can destabilise the whole machine.

### `[kyty-image-alloc] failed result=-2 ...`

An image allocation failed. The message includes extent, format, tiling, usage
and which fallbacks were attempted. This base includes a broader spill fallback
for common depth formats, but extreme pressure can still fail.

Actions: lower the device budget or resolution, close other GPU users, try a
different preset, and report the full line. `result=-2` is
`VK_ERROR_OUT_OF_DEVICE_MEMORY`; `2147483647` means a step was not attempted.

### `descriptor pool creation failed: ErrorOutOfDeviceMemory ...`

Descriptor-pool pressure. The base includes forward-progress retirement, but a
driver/device limit can still be reached. Lower resolution/budget, restart, and
report the surrounding `[kyty-descriptors]` lines.

### `KYTY_MEMORY_BUDGET_MB: '...' is not a positive number of MiB; the automatic limit applies`

The override was invalid and ignored. Use a positive whole number of MiB, or
unset it. The automatic budget is usually the right choice.

### Direct memory or save errors

`KYTY_DIRECT_MEMORY_MB` only lowers the guest-visible direct-memory ceiling; it
does not shrink the host sparse mapping. A value outside 16–13824 MiB is
ignored with a `[memory]` line. An allocation beyond a deliberately lowered cap
fails with the normal direct-memory error, which a title may not handle.

## Shaders, pipelines and caches

### Long first-run stalls / "Compiling shaders"

Expected on a cold cache. The title is translating shaders and compiling
pipelines. Let it finish where possible. For a durable fix, precook the title;
see
[EMULATOR6_KNOWLEDGE.md](EMULATOR6_KNOWLEDGE.md#7-shader-and-pipeline-caches).

If the stall never ends, collect `KYTY_PIPELINE_STALL_LOG_MS` output or a
session log, and note the shader/pipeline identifiers. Do not attach the cache
itself.

### `Vulkan pipeline cache: invalidating ... (driver or data mismatch)`

The saved Vulkan pipeline cache belongs to another GPU, driver version or
`DISPLAY` context. It is ignored and rebuilt. This is normal after a driver
update or a switch between headless and windowed runs. It is not corruption.

### `StoreMismatch ... it was written by another build (stamp ..., this build ...)`

The shader store was written by a different build stamp. AnyKyty starts a new
store; shaders are translated again. Keep one store per build/GPU, or precook
again after an update. Do not hand-edit the store header.

### Caches consume too much disk or RAM

The Vulkan pipeline cache can be large. The launcher's advanced settings expose
load/save limits; setting the load limit to zero starts empty while keeping the
file on disk. Back up a warm cache before testing a cap. Never ship or share a
game-derived cache.

### Cache location and permissions

The shader/pipeline cache defaults to `_PipelineCache` in the title's working
directory. Advanced settings can set a different directory through
`KYTY_PIPELINE_CACHE_DIR`.

- Unset or empty keeps the default.
- A relative path is resolved from the working directory; an absolute per-user
  path is less sensitive to where the title is started from.
- Relocating does not migrate the old cache. The new directory starts empty
  unless you copy a compatible cache into it; a cache from another build, GPU or
  driver is invalidated anyway.
- The path must be writable. A cache that cannot be created or saved leads to
  cache errors and recompilation, and may stop the start depending on where the
  failure occurs. Check the log and the directory permissions.
- The setting moves cache data, not saves or `app0/` resources.

### `refused implausible indirect dispatch group count`

A safety refusal. The dispatch is replaced with zero groups instead of risking a
GPU hang. If a legitimate scene needs it, report the shader, scene and the full
line; there is no user-facing override.

### Shader resource / descriptor errors

Messages such as `buffer descriptor has reserved dst_sel` or
`shader binding resolution failed` indicate a translation or descriptor-layout
mismatch for that title. Record the shader hash, module/variant id, GPU/driver
and scene. Do not attach the shader binary or cache.

## FPKG and files

### `ANYPS5_PKG is set but libpkgstream could not open it: ...`

The package path is wrong, the file is not a readable package, or
`libpkgstream.so` could not be loaded. Check:

- the path exists and is readable;
- the library is present where the launcher expects it, or `ANYPS5_PKGSTREAM`
  names it;
- the library was built with the `libpkgstream` target from this source tree
  (or came from a matching release archive), not an old prebuilt copy;
- the package is the one you dumped, not a partially copied file.

`libpkgstream` is built from the vendored package-reader sources under
`core/kyty/common/pkg/**` plus the in-tree shim. Build it with:

```sh
cmake -S pkgstream -B build-pkgstream -G Ninja
cmake --build build-pkgstream -j2
```

The output is `build-pkgstream/libpkgstream.so`.

An older prebuilt copy may predate the shim's exception hardening and abort on
a failed open. Rebuild the current target. A valid, readable package is still
required. Full extraction is not required for the streaming path.

Direct streaming through the in-tree `libpkgstream` is available on Linux
(`libpkgstream.so`) and Windows (`libpkgstream.dll`). Use the library built for
the same platform; do not try to load the Linux `.so` on Windows.

The documented build used GCC 16.2.1. A libpkgstream library built with another
compiler, including CI `g++-14`, may not be byte-identical; record the compiler
version with any hash. See
[BUILDING.md](BUILDING.md#package-streaming-library-libpkgstreamso).

### `app0.zar is not a readable ZArchive: ...`

A prepared `app0.zar` is corrupt or not a ZArchive. Use the FPKG streaming path
or rebuild the archive. The launcher does not silently fall back from a broken
archive.

### `[module] dlopen: <path> was not relinked: ...`

A module the title loads at run time was not converted. Re-run preparation with
that module directory included, or use the relinker's module-directory option.
The title may continue with an error; some titles stop.

### `GLIBC_2.38 not found` / `GLIBCXX_3.4.31 not found`

The system libraries need glibc 2.38+ and the C++ library of GCC 13+ (for
example Ubuntu 24.04, Debian 13, Fedora 39 or later). On an older distribution,
none of the libraries load. Use a newer distribution or a build made for your
runtime; do not mix libraries from different builds.

### `Permission denied` starting the executable

A copied/downloaded `app.elf` may have lost its execute bit:
`chmod +x app.elf` (and any additional executables the relinker lists). A title
that starts another executable can then fail with
`sceSystemServiceLoadExec: execv failed: Permission denied`.

### `/dev/udmabuf: Permission denied`

On Linux with a driver that imports DMA-BUF memory, the user needs read/write
access to `/dev/udmabuf`. Many distributions create it as `root:kvm` with mode
`0660`. Add the user to the `kvm` group and log in again, or use an ACL. Without
access, ranges are copied instead of imported, and GPU stores through
FLAT/GLOBAL addresses can fail with `BDA access failed`. This is a host
permission issue, not a title bug.

## Launcher

### The launcher does not start / `No module named tkinter`

The launcher needs Python 3 with Tkinter. Install `python3-tk` on
Debian/Ubuntu, `python3-tkinter` on Fedora, `tk` on Arch, or `python3-tk` on
openSUSE, then start it again. This is a launcher dependency, not a runtime
dependency.

### The launcher cannot find libpkgstream

Build the standalone library (`cmake -S pkgstream -B build-pkgstream -G Ninja`
then `cmake --build build-pkgstream -j2`) and keep the resulting
`libpkgstream.so` in the runtime layout. The launcher locates the installed
library; if discovery fails, set its path in Advanced. See
[BUILDING.md](BUILDING.md#package-streaming-library-libpkgstreamso).

## Display, input and audio

### Window opens on the wrong display / wrong size

Use the launcher's display selector. `ANYPS5_DISPLAY_INDEX` selects a connected
display; an invalid index stops at start with an error. Window size does not
change the title's render resolution; use the reported-output-resolution setting
or the title's own display options.

### Wayland: window has no decorations, or presents very slowly

SDL prefers Wayland when `WAYLAND_DISPLAY` is set. Compositors without
`xdg-decoration` use libdecor if available; a failure can leave no decorations.
`SDL_VIDEODRIVER=x11` selects X11/XWayland. A compositor that does not show the
window (another workspace) can throttle FIFO presentation; try a different
present mode or keep the window visible.

### Controller shows `NO CONTROLLER` or wrong buttons

SDL may not recognise the device. Put a `gamecontrollerdb.txt` mapping beside
the game and set `SDL_GAMECONTROLLERCONFIG_FILE`, or use the input file's
`SDLButton:` remapping. Press F9 for the controller status panel. USB and
Bluetooth can need different mappings.

### Input file error

An invalid line in `anyps5-input.ini` stops the title with the file and line
number. Fix or remove the line. Reload with F1 while running; a failed reload
keeps the previous mapping. A per-title file is
`anyps5-input.<TITLEID>.ini`.

### No audio

SDL needs a PipeWire, PulseAudio or ALSA backend at build time and a working
host device at run time. Check the launcher/audio settings and the host mixer.
Controller-speaker fallback and host volume are separate settings; see the
runtime settings reference in the source tree.

### Screenshot fails

A screenshot that cannot be written stops the title with an error. The default
directory is beside the executable; make it writable or set the screenshot
directory in advanced settings. A screenshot contains the title's displayed
frame; do not publish copyrighted game content.

## Crashes and logs

- **Linux exit codes:** 124 time limit, 134 uncaught exception, 139 segfault,
  137 killed.
- **Windows:** `0xc0000005` access violation, `0xc0000409` uncaught exception or
  abort. PowerShell may show the signed value.
- Read the last lines for `FATAL:`, `terminate called`, `what()`, `ASSERT`,
  `presentation failed` and the crash report.
- Check the kernel log for the faulting instruction on Linux; on Windows, the
  crash report in the log lists `rip`, registers and a stack scan.
- A hard hang with no log may appear in the system event log afterwards.

For a reproducible crash, include the commit/version, title id and content
version, GPU/driver, OS/kernel, preset and overrides, cache state, how far it
got, the exit code and the last part of the log. Do not attach game data.

## Reporting

Use [CONTRIBUTING.md](CONTRIBUTING.md#hardware-and-compatibility-reports) for
the report structure. State clearly whether the result was a menu, a loading
screen, a rendered scene or gameplay, and whether the frames were new or
repeated. Never call presentation cadence gameplay FPS.
