# Known issues — v0.1.0

This is a developer preview. The issues below are known at the v0.1.0 base
commit `0131a76014adbae567d84d4c92162fa04c993253`. "Open" means not fixed in
this release. "Fixed" means the fix is in this base, though old caches or builds
may still show the old behaviour.

GPU/runtime testing was resumed on the reference machine after earlier
machine-check events. Several v0.1.0 runs reached real rendering and no new
machine-check event was observed. The reference runs also exposed the unresolved
allocation and host-memory limits listed below. v0.1.0 still has less runtime
evidence than its code paths suggest; absence from this list is not proof that
something works.

## Post-M1/M2 modernization status (2026-12-08)

The v0.1.0 issues below remain the last public-release baseline. The post-release
M1/M2 work changes the current state and is tracked authoritatively in
[dev/MILESTONES.md](dev/MILESTONES.md):

- M1's APR, descriptor-mirror and quad-live-lane fixes are implemented and
  unit-verified (11/11 APR, 17/17 shader/recompiler). Runtime acceptance is
  outstanding: the 600 s pass used the diagnostic guard and truncated compute,
  and the clean-build rerun failed at 413 s with a ring timeout.
- M2 capture/replay implementation is pushed but acceptance is incomplete. The
  host round-trip and shader differential pass; a complete live frame has not
  been replayed deterministically.
- M2's committed gate log is 23/23 = 6 capture/replay + 17 shader/recompiler.
  The 11 APR tests are separate; the combined distinct coverage is 34 tests.

These do not make v0.1.0 playable or change its release evidence.

## Blocking and high severity

### KI-1 — Sustained player-controlled gameplay is not demonstrated

**Severity:** blocking for a "playable" claim  
**Status:** open

The test title, Game 6 (GAME00000), reaches real rendering on the reference machine, but
the project has not demonstrated sustained player-controlled gameplay. Do not
describe AnyKyty v0.1.0 as playing a title, and do not present a presentation
cadence as gameplay FPS.

**Workaround:** none known. Validation is the missing piece.

### KI-2: Host RAM exhaustion during world load

**Severity:** high  
**Status:** open

On the reference machine, world load can exhaust host RAM. Guest pages pinned
by imports accumulate faster than the process releases them. The unvalidated
import-residency work is isolated on a development branch and is **not** part of
v0.1.0.

**Workaround:** more system RAM may delay the stop; it is not known to remove
it. Lowering the reported resolution and device budget reduces other memory
pressure but does not fix import residency. Close other applications and watch
the launcher's memory panel. Do not disable OS memory protection or overcommit
safeguards to force a run.

### KI-3 — Sparse guest mirror is mandatory

**Severity:** high  
**Status:** architectural requirement

AnyKyty mirrors guest memory in a sparse Vulkan buffer. A device must expose
sparse binding/residency, a queue that can bind sparse memory, timeline
semaphores and a large enough sparse range. A device that cannot is refused with
`[kyty-mirror] no mirror: ...`.

**Workaround:** use a GPU/driver that supports the requirement. There is no
software fallback for the mirror in v0.1.0.

## Rendering and GPU

### KI-4 — Missing fragment-shader barycentric on some GPUs

**Severity:** medium  
**Status:** open, detected fallback

Devices without `fragmentShaderBarycentric` (including some Polaris-class AMD
GPUs) do not enable the feature. The renderer warns that some titles may render
incorrectly or crash. The fallback is selected from detected capabilities; it
is not a global workaround for newer hardware.

**Workaround:** none beyond using a GPU that supports the feature. Report the
title, GPU/driver and visual difference.

### KI-5 — GPU device loss and driver resets

**Severity:** high when it happens  
**Status:** improved reporting; no recovery

A driver reset or hang appears as `vkQueueSubmit failed: ErrorDeviceLost` or a
similar device-loss message. v0.1.0 reports it as a GPU/device fault rather than
"not implemented", and stops instead of submitting to a lost context. It does
not recreate the device or resume rendering.

On the reference RX 580 / RADV configuration with async pipelines disabled, one
run ended in `ring gfx timeout` followed by a successful gfx soft reset. With
async pipelines enabled the same workload reached a 512x512 D16 image
allocation failure instead. No machine-check event accompanied either result.

**Workaround:** restart. If it reproduces, capture the log, GPU/driver version,
shader/pipeline activity and whether caches were cold. On RADV, some fast-linked
pipeline paths are deliberately disabled; do not force them on.

### KI-6 — First-run shader and pipeline compilation stalls

**Severity:** medium  
**Status:** open / mitigated

A first launch can stall while shaders are translated and pipelines compiled.
Async compilation hides some waits but does not remove them. Missing graphics
pipelines can still be built on the draw thread.

**Workaround:** warm the caches by running the same scene once, or precook the
title. See
[EMULATOR6_KNOWLEDGE.md](EMULATOR6_KNOWLEDGE.md#7-shader-and-pipeline-caches).
Do not kill the process during a compile if you can avoid it.

### KI-7 — Persistent caches are device/build-specific and can be large

**Severity:** medium  
**Status:** by design

The shader store is tied to a build stamp; the Vulkan pipeline cache and
per-pipeline binaries are tied to the GPU, driver and sometimes `DISPLAY`.
Changing the build, GPU or driver invalidates part or all of the cache. Caches
can be several GB per title and the loaded Vulkan cache can be large in RAM.

**Workaround:** keep one cache per title/GPU; back up a warm cache before
testing a cache-size limit; expect recompilation after an update. The cache can
be relocated with `KYTY_PIPELINE_CACHE_DIR` (unset keeps `_PipelineCache` in the
working directory), but relocating does not migrate the old cache: copy a
compatible one or start fresh. Do not ship or share game-derived caches.

### KI-8 — Descriptor/image allocation pressure

**Severity:** medium  
**Status:** improved in this base, still possible under extreme pressure

The image allocator now retries a broader fallback when the host-only filter
fails, and descriptor-pool demand can retire submitted pools at a safe boundary.
Extreme VRAM pressure, driver fragmentation or a device-specific limit can still
produce an allocation failure.

On the reference RX 580 / RADV configuration, async pipelines combined with a
4608 or 6144 MiB budget reached a reproducible `512x512x1` D16 image allocation
failure (`format=124`, `usage=0x80027`); every fallback returned `-2`. A
diagnostic build that probes the allocation and retries after an idle/trim pass
did not reach that point before its run ended. This remains open in v0.1.0.

**Workaround:** lower the device budget or reported resolution, close other GPU
users, use a preset with more headroom, and report the full allocation message.

### KI-9 — Implausible indirect dispatch refusal

**Severity:** low/medium  
**Status:** deliberate safety policy

An indirect compute dispatch whose group count exceeds the policy limit is
refused (zero groups) rather than submitted. This prevents a corrupt guest count
from hanging the GPU, but a title that legitimately needs more than the limit
would lose that dispatch.

**Workaround:** none exposed. The refusal is logged; report it with the shader
and scene.

### KI-23 — Oversized guest ranges exceed the sparse mirror; deferred fault path

**Severity:** blocking for titles that map a very large contiguous GPU range  
**Status:** open, architectural; failure mode changed post-v0.1.0, not fixed

The mirror admits a contiguous guest range only when it can place every 16 MiB
window. On 2026-12-06 the PS5 title (`GAME00000` 01.002.001) requested
`0xb617000000+0x41e9000000` (263.6 GiB, 16,873 windows). The release's segmented
mirror tops out at 20 x 2 GiB = 40 GiB, and RADV Polaris reports only 128 GiB of
sparse address space with a 4 GiB `maxBufferSize`. That build refused the range
and a `SIGSEGV` in `libSceAgcDriver.prx+0x836b8f` followed.

The current pristine/M1 tree changes the failure mode, not the underlying
capacity limit: ranges above the device target spill to host memory instead of
being refused, and reservations larger than the mirror are intended to be
deferred to the device-address fault path, which admits only the windows the GPU
touches rather than pre-admitting the whole range. The spill path has a 300 s
async-off run with no refusal or sparse-read abort; the deferred fault path is
the documented design, not a complete fix. The 263.6 GiB range was not
re-verified end-to-end after M1/M2, because those runs ended earlier in
pre-existing shader ring timeouts.

The continued limits are the finite segmented-mirror slots (20 x 2 GiB in the
tested profile), RADV Polaris's 4 GiB `maxBufferSize` and 128 GiB sparse address
space, and any fault-path failure. A range that exceeds slot or virtual-address
capacity can still refuse or fault. Raising `KYTY_GUEST_MIRROR_MAX_MIB` does not
add slots or sparse address space.

**Workaround:** use a build with the spill/deferred admission path and report
whether the range is admitted by fault. There is no verified workaround for a
range beyond the device's sparse capacity; capture the first refusal or fault
with the requested range and window count.

## Platform and feature gaps

### KI-10 — Windows AMD runtime is unvalidated

**Severity:** medium  
**Status:** untested

The project has no report of a title reaching gameplay on Windows with an AMD
GPU. Windows builds exist and are tested at the build/CI level. Do not infer
runtime support from a successful build.

### KI-11 — Intel GPUs are unvalidated

**Severity:** medium  
**Status:** experimental/untested

The Vulkan path is vendor-neutral where features exist, but sparse-mirror
behaviour, driver limits and performance on Intel ANV/Windows are unmeasured for
v0.1.0.

### KI-12 — PS4 (GNM) titles and VR are unsupported

**Severity:** high for those titles  
**Status:** by design

PS4 titles stop at start:
`PS4 (GNM) titles are not supported by the Kyty GPU driver`.
PS VR2/OpenXR headsets are not supported; a VR title may skip headset setup but
VR gameplay does not work.

### KI-13 — Some engines and titles render incorrectly or stop

**Severity:** varies  
**Status:** open

The project has historical reports of incorrect 3D scenes, startup stops,
PM4-parser stops and GPU hangs on specific titles/engines. These are not
v0.1.0 compatibility claims in either direction. On the reference RX 580 /
RADV run, a 4608 MiB async-on diagnostic run also ended in a host SIGSEGV
(null address, `app.elf+0x8bd7a40`) after about 172 s; no machine-check event
accompanied it. Report a title with the evidence requested in
[CONTRIBUTING.md](CONTRIBUTING.md#hardware-and-compatibility-reports).

### KI-14 — Add-ons and save-data behaviour are approximations

**Severity:** low/medium  
**Status:** by design

Add-on entitlement and save-data free-space behaviour are host-side
approximations, not console measurements. A title that waits for an add-on may
need an explicit entitlements file; a title may behave differently when disk
space is low. See the runtime settings reference in the source tree.

## Launcher, packaging and documentation

### KI-15 — Launcher and packaging are preview artifacts

**Severity:** medium for installation  
**Status:** preview

The v0.1.0 launcher workflow is documented, but the shipped archive layout,
launcher screenshots and end-to-end install path are release-engineering
artifacts. The launcher needs Python 3 with Tkinter (`python3-tk` or the
distribution equivalent). If your archive's launcher differs from this
documentation, follow the launcher's on-screen text and report the difference. A
successful package build is not runtime validation.

### KI-16 — Screenshots are placeholders

**Severity:** low  
**Status:** intentional

Launcher/settings screenshots referenced in the docs are placeholders to be
captured from the shipped build. They must not contain game artwork, title
screens, cutscenes or other copyrighted content.

### KI-17 — Some settings are documented only in the source tree

**Severity:** low  
**Status:** by design

Advanced/debug variables and the full Kyty settings reference are maintained in
the source tree (`docs/dev/`), not duplicated here. The launcher exposes the
common ones. If a setting is not in the launcher, it is advanced/debug and may
change without notice.

### KI-18 — Older prebuilt libpkgstream copies may abort on a failed open

**Severity:** low/medium, older prebuilt copies only  
**Status:** fixed in source builds; avoid stale prebuilt copies

`libpkgstream.so` is built from the vendored package-reader sources under
`core/kyty/common/pkg/**` plus the in-tree shim. A prebuilt copy made before the
shim's exception hardening may abort on a failed package open instead of
returning a clean error. The current `libpkgstream` target catches the failure
at the C ABI boundary.

**Workaround:** build the current `libpkgstream` target and use that library;
do not reuse an old prebuilt copy. Still use a valid, readable package. A
prepared `app0/` tree or `app0.zar` remains an alternative. Full extraction is
not required for the streaming path. See
[BUILDING.md](BUILDING.md#package-streaming-library-libpkgstreamso).

### KI-19 — Windows direct streaming requires the Windows build

**Severity:** low  
**Status:** resolved in v0.1.0; use the matching platform artifact

`pkgstream/CMakeLists.txt` builds `libpkgstream.so` on Linux and
`libpkgstream.dll` on Windows with the same C ABI. Use the library built for
the same platform and architecture as the emulator; a Linux `.so` cannot be
loaded on Windows. The release archive contains the matching platform file.

### KI-20 — `libpkgstream.so` bytes depend on the compiler

**Severity:** low, reproducibility only  
**Status:** documented limitation

The documented standalone build used GCC 16.2.1. The resulting `.so` is
reproducible only with that compiler/toolchain; CI `g++-14` or another GCC may
produce different bytes. A hash is meaningful only together with the compiler,
CMake and Ninja versions.

**Workaround:** record `g++ --version`, CMake and Ninja versions with any hash;
do not compare hashes across toolchains.

### KI-21 — SPIRV-Tools licensing (resolved by excision)

**Severity:** resolved for publication  
**Status:** resolved 2026-12-09 by excision (see THIRD_PARTY_NOTICES.md)

The project is GPL-2.0-only and SPIRV-Tools is Apache-2.0 (incompatible
per FSF guidance for combined distribution). Shipped binaries
(`kyty_gpu`, `kyty_gpu.prx`, `libSceAgcDriver.prx`) no longer link
SPIRV-Tools: the audit found no optimizer runtime use, the canonicalizer
fallback parser never fired in recorded runs, and SPIR-V validation was
debug-only; those paths are no-ops/fail-soft in shipped code. SPIRV-Tools
remains in-tree for test/tool builds only (`KYTY_TESTS_IN_PRX`, default
OFF). Symbol audit of shipped binaries shows no SPIRV-Tools code.
Modified-source marking (Apache-2.0 section 4(b)) is recorded in
THIRD_PARTY_NOTICES.md.

### KI-22 — Submodule licence notices (documented)

**Severity:** resolved for publication  
**Status:** resolved 2026-12-09 by complete dependency audit

44 of 45 submodules carry root licence files (three under non-standard
names). `libressl-openbsd` carries per-file ISC/BSD/OpenSSL headers plus
a nested licence. The complete table (path, upstream, pinned version,
SPDX election, holders, licence file) is in THIRD_PARTY_NOTICES.md.

### KI-24 — Prepared `app0/` is not staged beside `app.elf`

**Severity:** high for packages whose executable is a SELF or whose modules are
bundled  
**Status:** resolved in v0.3.0

`prepare_executable` relinks in the profile `work/` directory, so the relinker
writes `work/app0/`; earlier launchers moved only `app.elf` to `run/`. The
executable's `DT_NEEDED` entries use `$ORIGIN/app0/...`, so it failed to start
with `cannot open shared object file`. The v0.3.0 launchers now merge the
generated `work/app0` into `run/app0` after preparation. They also stage the
full `sce_sys` tree, so startup reads such as `/app0/sce_sys/param.json` and
`playgo-chunk.dat` no longer depend on archive-only files.

Large assets stay in the FPKG or `.zar` and are read through the matching
backend.

### KI-25 — M1/M2 runtime acceptance is incomplete

**Severity:** high for milestone claims  
**Status:** open

M1's APR, descriptor-mirror and quad-live-lane fixes are implemented and
unit-verified, but runtime acceptance is outstanding. The older clean-build
rerun failed at 413 s with a ring timeout at indirect compute
`fb3ca6c727da6121` and no guard hit. On 2026-12-08 the async-off 1280x720 run
lost the device at 480 s after compiling `0d33b277` (`amdgpu ring gfx timeout,
soft recovered`); a 700 s `KYTY_GUARD_PIXEL_LOOPS=16384` diagnostic capped
`4b11`/`3506`/`02de` at 16,384 and then stalled in compute-pipeline preparation
(~0.01 FPS). The remaining runaway pixel/compute loops
are the pre-existing old-shader-model limitation; M4a is the proposed dependency
for the M1 runtime gate.

M2's capture/replay implementation is pushed but acceptance is incomplete. The
host round-trip and shader differential pass, but the live the PS5 title capture stops
after a guest remap, its memory image is stale and no complete frame has been
replayed deterministically.

**Workaround:** none. Do not describe either milestone as runtime-validated. See
[dev/MILESTONES.md](dev/MILESTONES.md) for the gates and evidence.

## Reporting

Before reporting, check [TROUBLESHOOTING.md](TROUBLESHOOTING.md). Include the
launcher's detected-hardware block, the preset, all overrides, cache state, how
far the title got, the exit code and the relevant log. Never attach game data,
FPKGs, executables, modules or game-derived caches.
