# Emulator6 knowledge base

Durable technical notes for maintaining AnyKyty's runtime. "Emulator6" here
refers to the Kyty-derived graphics/runtime stack used by AnyKyty, together with
the AnyPS5 relinker, system libraries and shim around it. This is not a user
guide and not marketing; it records the model, the invariants and the failure
modes that are expensive to rediscover.

For the public status and hardware tiers, see [STATUS.md](STATUS.md) and
[COMPATIBILITY.md](COMPATIBILITY.md). For build commands, see
[BUILDING.md](BUILDING.md).

## 1. Invariants

1. **The title's CPU code is native.** There is no CPU instruction interpreter.
   The relinker turns the PS5 executable into a host executable; guest code runs
   on the host CPU. This is why the host CPU must provide the PS5's baseline
   instruction extensions.
2. **The emulation boundary is the ABI and the GPU command stream.** AnyPS5's
   system libraries implement the PS5 imports. The Kyty core consumes the GPU
   command buffers. Everything else is host code.
3. **Imports are bound by NID, not by name.** The relinker and `nid_patcher`
   rewrite exports to the console's NIDs. A missing import must fail at startup
   with a clear error, not silently return a fake success.
4. **Guest memory is shared, not copied wholesale.** The guest sees a memory
   model backed by host mappings; the GPU sees a sparse mirror of the ranges it
   accesses. Copies exist on fallback paths, but the design is a shared model.
5. **The GPU mirror is mandatory.** A device without sparse binding/residency,
   a sparse queue and timeline semaphores is refused. Do not add a silent
   non-mirror fallback without revisiting the memory model and every user of
   device addresses.
6. **Caches are derived data.** A shader store, Vulkan pipeline cache, pipeline
   binary or driver cache can always be discarded and rebuilt. Never make
   correctness depend on a cache being present, and never ship a game-derived
   cache.
7. **Defaults must be general.** No title ID, device-specific VRAM threshold,
   local cache stamp or reference-machine path belongs in a public default.
   Device/driver workarounds are selected from detection.
8. **Presentation is not gameplay.** A flip counter measures presentation. New
   rendered frames are a different signal. Neither proves player-controlled
   progress.

## 2. Process and data flow

```text
input ELF + bundled modules
        │
        ▼
relinker (core/relinker)
  - parse ELF, imports, syscalls, relocations
  - optional --to-intel lowering
  - apply game patches
  - build SysV dynamic section / PE imports
  - convert bundled modules
        │
        ▼
app.elf / app.exe  +  libs/*.prx  +  app0/ (guest modules, resources)
        │
        ▼
host loader binds imports by NID
        │
        ├── guest title code (native x86-64)
        ├── AnyPS5 system libraries (libkernel, libc, libSceAgc, …)
        └── KytyShim
                │  PM4 queues, guest memory, video output
                ▼
        Kyty core (kyty_gpu)
          command processor → Resolve → Execute → Record
                │
                ▼
        Vulkan driver → GPU
                │
                ▼
        libSceVideoOut → window / presentation
```

The stages run on separate threads: the command processor decodes the title's
command buffers, Resolve prepares resources ahead, Execute records draws and
dispatches, Record submits to Vulkan. This pipeline is the CPU-side throughput
model; a stall in one stage backs up the others.

### 2.1 Build-time instruction-set target

`ANYPS5_MARCH` is a CMake cache string passed to the project's C/C++ targets as
`-march=<value>`. The effective default for the Kyty core and AGC shim is
`x86-64-v3` (AVX2). Packagers can pass `-DANYPS5_MARCH=x86-64-v2` for older
x86-64 hosts.

- Empty is not a portable baseline. With the top-level option empty, non-Kyty
  targets follow the compiler's default `-march` (which may be v3 or newer),
  while `core/kyty` and the shim fall back to `x86-64-v3`. Pass `x86-64-v2`
  explicitly for a known lower host baseline.
- `x86-64-v2` is the documented lower target; lower targets are not validated.
- The option requires GCC. The top-level CMake logic rejects a non-GNU C++
  compiler when `ANYPS5_MARCH` (or LTO/PGO) is set.
- This is host-binary code generation. It does not change the converted guest
  title's ISA. A v2 host build on a CPU without AVX2 still cannot run guest code
  that uses AVX2, and AnyKyty does not emulate AVX2.
- Changing it requires a fresh configure and rebuild; there is no runtime ISA
  selector.

## 3. Relinker

### Inputs and outputs

The relinker does not decrypt or extract packages. It takes a decrypted ELF
executable and its bundled modules (`sce_module/`, `sce_modules/`, `prx/` or an
explicit module directory) and writes a native executable. It also writes
converted guest modules under `app0/`, preserving their relative paths.

Linux output is an `ET_EXEC` at a fixed base by default (virtual address 0 at
`0x400000`) without ASLR. Windows output is a PE image with a preferred base and
kept relocations; bundled modules keep `DYNAMIC_BASE`. macOS output exists for
the relinker, but macOS is not a v0.1.0 runtime target.

### Import binding and precedence

- Exports are renamed to NIDs by `nid_patcher`. `APS5_EXPORT("<nid>", func)` sets
  a NID when the name is not enough.
- Bundled guest modules are searched before AnyPS5's host libraries when an
  import names their library. A title that ships its own `libc.prx`,
  `libSceJobManager.prx` or another module therefore runs that module's code for
  the imports it exports; the host library serves the rest.
- On Linux, guest modules loaded at startup are listed before host libraries in
  the executable's `DT_NEEDED`, including `libSceLibcInternal.prx`. On Windows,
  the entry stub tries converted `app0` modules before `libs`, by symbol and then
  by NID.
- A needed module that was not converted is reported; the output still refers to
  a host library of that name. A runtime-loaded module that was never converted
  fails with `[module] dlopen: <path> was not relinked`.

### Patches and conversion options

- `GamePatch` applies checked byte patches before any later stage sees the
  bytes. A patch records the expected bytes, so a patch for another version
  fails instead of corrupting the image.
- `--to-intel` lowers supported AMD-only instructions and replaces cache-flush
  instructions. It cannot translate instructions the title generates at run
  time; such a title needs an AMD host.
- Fixed-base options exist for titles that assume a particular image address.
  The trade-off is reduced ASLR; document it when changing layout defaults.
- `--verify-patches` and manifests allow checking a conversion without running
  the title. Use them in tests.

### Output layout

```text
app.elf / app.exe
libs/                 AnyPS5 system libraries (*.prx), not original PS5 modules
app0/                 title resources, original eboot.bin, converted guest modules
  sce_module/…
  sce_sys/…
```

`libs/` is for AnyPS5's libraries only. Putting an original PS5 module there
makes Windows try to load it as a DLL (error 193) and is wrong on Linux too.
The title's own modules live under `app0/` as `.guest.prx` files.

## 4. System libraries and ABI

- Each library under `core/libs/prx` builds as a shared library and is patched
  to export NIDs.
- `APS5_VABI` marks exports with the console ABI. Every exported function with
  that marker has exactly one declaration reachable from the library's public
  header; duplicate declarations are a test failure.
- A function either does what it says or throws. Unimplemented exports call
  `NotImplemented_nid_no_patch`; missing imports fail at startup. Silent stubs
  are limited to UI-only gaps and recorded in technical debt.
- Guest allocation goes through libc's guest heap. The guest heap takes blocks
  from the guest arena (or `malloc` when there is no arena) and returns them the
  same way, so a block never moves between guest and host allocators.
- Host services (input, audio, save data, trophies, network) are implemented in
  the libraries. They are host-side approximations unless a console measurement
  says otherwise. Do not present an approximation as console-accurate.

## 5. Memory model

This is the most failure-prone area. Read it before changing allocation,
mirroring or import policy.

### 5.1 Guest main and direct memory

- The guest sees a main-memory model plus a direct-memory region. The
  compile-time direct-memory size is large (on the order of 13.5 GiB); the guest
  visible size can be reduced by the title's flexible-memory metadata.
- Direct memory is backed by host mappings (private tmpfs or a memfd depending
  on the selected page mode). Pages are resident only when touched in the
  demand-paged modes. `KYTY_DIRECT_MEMORY_MB` lowers the **guest-visible**
  ceiling; it does not shrink the host sparse mapping. An allocation beyond the
  cap fails with the normal direct-memory error, which a title may not handle.
- `KYTY_DIRECT_MEMORY_PAGES` selects the backing strategy (`private`,
  `populate`, `demand`). Demand paging avoids eager 2 MiB over-allocation but
  uses smaller pages. All modes are still host memory and can be swapped.
- `APS5_DIRECT_MEMORY_FROM_FLEXIBLE` makes the guest-visible direct-memory size
  follow the title's flexible-memory metadata. It reduces the ceiling; it does
  not guarantee a proportional RSS reduction.

### 5.2 Guest heap retention

Freed large guest-heap blocks can be cached instead of returned to the host.
`APS5_HEAP_CACHE_MIB` bounds that cache. Lowering it reduces retained host RSS
but can increase re-fault/decommit work if a title frees and reallocates a lot.
It is a host-memory knob, not a guest-visible memory size.

### 5.3 Device budget and texture/image caches

- `KYTY_MEMORY_BUDGET_MB` caps each large device-local heap. Unset, the limit is
  derived from the driver's reported budget (`VK_EXT_memory_budget`, else the
  heap size) less a reserve for the desktop and for driver allocations the
  extension does not count.
- Texture/image and mirror eviction follow that target. Blocks unused for a
  while are evicted in chunks; a system-memory chunk can be returned once all
  its blocks are old.
- **A lower device budget is not automatically less host RAM.** It can push
  allocations into host-visible memory and increase system RAM pressure. Do not
  use it as a blunt host-RAM knob.
- The pipeline cache is not counted by the memory-budget extension. A large
  loaded Vulkan pipeline cache is a separate host allocation; see §7.

### 5.4 Host imports

The GPU can read guest memory through imported host pages instead of a copy.
The preferred path is DMA-BUF (export the guest memfd), then a host-pointer
import, then a copy. The choice is detected and logged.

- DMA-BUF requires `/dev/udmabuf` access on Linux for drivers that use it. A
  permission failure falls back to copying and can surface as
  `BDA access failed` on GPU stores through FLAT/GLOBAL addresses.
- Host-pointer imports can be refused by a driver; some Polaris/RADV
  combinations are known to refuse them. This is why the path is detected, not
  assumed.
- Imported ranges are **pinned**. They cannot be reclaimed like ordinary host
  pages while the GPU may access them. This is the root of the world-load host
  RAM problem: a title that imports many guest ranges pins host pages, and the
  process can exhaust RAM even when the guest's logical memory fits.
- Import residency/reclamation is future work; do not claim it is fixed in
  v0.1.0.

### 5.5 Guest memory mirror

The GPU accesses guest memory through a sparse Vulkan buffer that mirrors guest
addresses. Video memory is bound to the mirror in 64 KiB blocks as the GPU uses
them.

Key properties:

- The mirror is a sparse buffer (single or segmented). The device must support
  sparse binding/residency and a queue that can bind sparse memory, plus timeline
  semaphores.
- The address space is large (at least 64 GiB of sparse range; the probe may
  find more). This is virtual address space, not physical VRAM.
- A window table tracks 16 MiB windows. A window can be resident, pinned,
  unpinned, in flight, or free. Admission of a contiguous guest range needs a
  run of windows.
- Pinned windows with GPU work cannot be moved. Unpinned resident windows can be
  reclaimed/repacked, but fragmentation and in-flight unbinds can still refuse a
  range.
- A refused range is fatal at the point of use: the GPU requested an unadmitted
  mirror range. The log shows occupancy, pinned/unpinned counts and free slots.
- The mirror has no non-sparse fallback. Do not add one casually: guest device
  addresses, shader bindings and the buffer cache all assume it.

When debugging mirror failures, capture the exact refusal, occupancy, whether
the requested range's own windows were pinned/scattered, and whether reclaim ran.
A planning bug can look like capacity exhaustion; a real capacity problem looks
like many pinned windows and no reclaimable run.

Device limits seen on the reference Polaris RX 580 / RADV path (2026-12-06):

- `maxBufferSize` and `maxMemoryAllocationSize` are 4 GiB
  (`0xfffffffc`), so a single-buffer mirror cannot reach 64 GiB regardless of
  `sparseAddressSpaceSize`. `KYTY_GUEST_MIRROR=0` selects the segmented layout.
- The segmented layout is capped by `MaxSegments = 20` and uses 2 GiB segments
  (4 GiB segments are refused: 4 GiB exceeds `0xfffffffc` once headroom is
  added), so its ceiling is 40 GiB.
- Mesa 25.2.8 reports `sparseAddressSpaceSize = 4 GiB`; Mesa 26.3.1 reports
  128 GiB. The runtime therefore needs a Mesa new enough to expose the larger
  sparse space, but even that does not cover ranges above 128 GiB.
- the PS5 title (`GAME00000` 01.002.001) requested a 263.6 GiB contiguous range and was
  refused; a `SIGSEGV` followed in `libSceAgcDriver.prx+0x836b8f`. Treat ranges
  above the device's sparse address space as unsupported by the current design,
  not as a configuration problem.

With an FPKG backend, some startup paths resolve `/app0/...` on disk and refuse
archive-only files. Materialize only the small `sce_sys` metadata
(`param.json`, `playgo-*.dat`, `playgo-scenario.json`, `pfs-version.dat`,
`keystone`); large assets must stay in the package and stream through
`libpkgstream`.

### 5.6 Why "memory budget" and "RSS" disagree

- Guest direct memory is sparse/demand-paged; untouched pages cost nothing.
- Guest heap retention keeps freed blocks resident.
- Imported host pages are pinned and count as host RSS.
- The Vulkan pipeline cache is a host allocation held for
  `vkCreatePipelineCache`.
- Driver allocations (pipeline code, internal caches) are outside the
  application's allocator and may not be counted by the memory-budget extension.
- Shared memory (`RssShmem`) includes guest mappings and can be reclaimable to
  swap, but swap pressure is not free.

Measure RSS/PSS, swap, GPU VRAM and GTT separately. Do not infer one from
another.

## 6. GPU architecture and feature selection

### 6.1 Command path

1. The title writes DCB/ACB command buffers through `libSceAgc` /
   `libSceAgcDriver`.
2. `KytyShim` hands PM4 queues and guest memory to `core/kyty`.
3. The Kyty command processor decodes packets.
4. Resolve prepares resources (images, buffers, descriptors) ahead of execution.
5. Execute records draws/dispatches and translates shaders to SPIR-V.
6. Record submits Vulkan work; presentation is handled by `libSceVideoOut`.

A GPU hang or device loss is usually first visible at submission or at a fence
wait. Record the last submissions, the shader/pipeline ids and the wait that
failed.

### 6.2 Feature detection

The runtime queries the physical device for:

- Vulkan API version and required 1.1 features;
- sparse binding/residency and a sparse-capable queue;
- timeline semaphores;
- fragment-shader barycentric;
- ray query/acceleration structures;
- graphics pipeline libraries and their properties;
- pipeline binaries (`VK_KHR_pipeline_binary` + maintenance5);
- memory-budget support;
- external-memory host import (DMA-BUF/host pointer);
- present modes and surface capabilities;
- mesh shaders, extended dynamic state and other optional features used by
  specific paths.

Selection rules of note:

- **Pipeline libraries are disabled on RADV**, even when advertised, because
  some fast-linked pipelines hang the GPU. Other drivers use them when the
  required properties are present.
- **Ray tracing is native only when supported.** Otherwise it is emulated or
  served empty according to the selected mode. The mode is visible.
- **Barycentric is enabled only when reported.** A missing feature produces a
  warning and a fallback; it is not forced.
- **Host import path** is DMA-BUF, then host pointer, then copy.
- **Present mode** falls back to FIFO when mailbox/immediate is unavailable.

A required feature missing is a refusal with a specific message. An optional
feature missing is a visible fallback. Keep that distinction.

### 6.3 Presentation

`libSceVideoOut` owns the window and presentation. Flips are paced by vblank by
default. Early flip hands a frame back to the title once its presentation copy
is submitted, before the GPU finishes it, so the title can start the next frame.
Present mode, FPS limit and vblank frequency change pacing, not the title's
rendering work.

Rendered frames and presented frames are different counters. A hidden Wayland
window can be throttled by the compositor; FIFO can hold presents to the
display; a static scene or loading screen can present duplicates. Never use a
presentation counter alone as a gameplay or rendering-throughput metric.

## 7. Shader and pipeline caches

### 7.1 Shader store

The Kyty core translates guest GPU programs to SPIR-V. A Release build with the
shader cache enabled keeps a store in `_PipelineCache/<TITLE>.shaders` in the
process working directory by default.

`KYTY_PIPELINE_CACHE_DIR` relocates that directory. `PipelineCacheDirectory()`
uses the environment value when it is nonempty; unset or empty keeps
`_PipelineCache`. A relative value is resolved from the process working
directory. The setting is the base for the shader store, pipeline manifests,
the Vulkan pipeline cache, per-pipeline compute binaries and the renderer cache;
when ray-tracing statistics are enabled, the `rt-stats` subdirectory is appended
to it. It does not move saves or `app0/` data. Changing it does not migrate an
existing cache: the new location is simply used, and a cache from another build
or device is invalidated as usual.

- The store begins with a **stamp** derived from the sources that decide what
  the translator writes: the shader recompiler, the store/pipeline format and
  related headers. A change under those sources changes the stamp.
- The header also records the SPIR-V profile, shared-memory limit and subgroup
  sizes (the device profile). A store of another stamp is not read; a store of
  the same stamp but another device profile is moved aside.
- Records are zstd frames with checksums. A half-written tail is not trusted;
  recovery ignores an incomplete final record.
- The store holds translated SPIR-V, not the original game shader binaries.
  It is still derived from the title and may contain proprietary shader code.
  Do not publish or ship it.

### 7.2 Vulkan pipeline cache

- A driver pipeline cache is device/driver-specific. Its header records vendor,
  device, driver version and pipeline-cache UUID.
- A cache from another GPU, driver or (on NVIDIA) another `DISPLAY` context is
  invalidated with a log line and rebuilt.
- `vkCreatePipelineCache` accepts one contiguous serialized blob. It cannot be
  lazily streamed entry by entry. A large cache is a large host allocation; the
  load can be capped or disabled, but a truncated blob is not a valid cache.
- The save path has a budget. Growing beyond it is opt-in. Back up a warm cache
  before testing a cap.

### 7.3 Per-pipeline binaries and driver disk cache

- When supported, large compute pipelines can be stored as Vulkan pipeline
  binaries, one file per pipeline, keyed by a hash of the device (vendor,
  device, driver version, driver ID, pipeline-cache UUID) and the driver's key
  for the pipeline. The key depends on SPIR-V, layout, specialization and fixed
  state, not on the shader-store stamp, so binaries can be shared across stamps
  and processes.
- A binary with a wrong key, size or checksum is ignored and rebuilt.
- NVIDIA's driver disk cache is keyed by application name and `DISPLAY`. The
  runtime can isolate it under the pipeline-cache directory (by default
  `_PipelineCache`) when persistent caching is on. The precook and the game must
  use the same cache settings, including `KYTY_PIPELINE_CACHE_DIR`, or the
  driver recompiles everything.
- A driver cache index may use 32-bit positions; a cache file near 4 GiB can
  stop indexing. Move it aside rather than deleting it blindly.

### 7.4 Precooking

Precooking moves translation and pipeline compilation ahead of play:

1. Inventory the title's files for shader code and compute recipes (CPU).
2. Prepare compute modules and, when a readable effect bundle exists, graphics
   stage libraries (CPU, no Vulkan).
3. Warm the real pipeline cache on a headless Vulkan device (`kyty_precache`,
   GPU). This is the only GPU step.
4. Store the result by stamp and device; prepare the title's pipeline-cache
   directory (default `_PipelineCache`).
5. Audit a run to confirm nothing compiled after guest entry.

A precook is **not** a public cache and must never be shipped. No warmed cache
is distributed with v0.1.0; every cache is generated locally. A precook is tied
to the title, GPU, driver and build stamp. Graphics pipelines that are not in a
recorded play manifest may still compile on first use; a first launch can
therefore stall even after a file-only precook. The source tree's
`docs/user/PRECOOK.md` and `docs/dev/PRECOOK_INTERNALS.md` are the detailed
references.

**Validation note:** the CPU-side inventory/prepare/store logic has host tests.
GPU warm paths were exercised on the reference RX 580 / RADV configuration in
several v0.1.0 runs. Do not claim a precook was validated for a device that was
not run.

### 7.5 Invalidation summary

| Change | Effect |
|---|---|
| Shader recompiler/store format changes (stamp) | Translated store is invalid; shaders translate again. Driver binaries keyed only by pipeline description may still be reusable. |
| GPU or driver change | Vulkan cache, per-pipeline binaries and driver disk cache are device-specific. Rebuild. |
| `DISPLAY` set/unset (NVIDIA) | Pipeline-cache UUID and driver cache key change. Rebuild. |
| Image-heap capacity / pipeline-layout change | Pipeline keys change without necessarily changing the stamp. Expect compilations; precook again. |
| Title version (`APP_VER`/`contentVersion`) | Stem changes; new store. |
| `KYTY_NATIVE_RT` profile change | Separate store/profile; may not read the prepared cache. |
| `KYTY_RT_STATS=1` | Uses a separate cache directory and does not read the prepared one. |
| `KYTY_PIPELINE_CACHE_DIR` change | The new directory is used; an existing cache there is read if compatible. The old location is not migrated or read. |
| Corrupt/truncated cache | Ignored/rebuilt; never trusted as correctness. |

### 7.6 What is validated, and what is not

- **Validated on CPU:** store format and stamp computation, merge/refuse/
  recovery logic, cache-store tests, and the pure invalidation decisions.
- **Recorded on the reference configuration:** a warmed shader/pipeline cache
  loaded and served a run, and the image-allocation fix is included in this
  release. This is one device/driver and may include an earlier stack, not a
  general result.
- **Not validated for v0.1.0:** warm-cache behaviour on other AMD/NVIDIA/Intel
  devices, driver-specific cache limits, precook success on any device in this
  session, and cache portability across builds. No cache is shipped, so every
  user starts from their own generated state.
- **Never assume:** a cache that exists is valid, a cache that loads makes the
  render correct, or a cache from another build/GPU will be reused.

## 8. FPKG streaming

### 8.1 Source and build

`libpkgstream.so` is built from source in this repository. The sources are the
vendored GPL-2.0-only KytyPS5 package-reader code under
`core/kyty/common/pkg/**` (the `src/common/pkg/**` import), plus
`core/kyty/common/archiveReader.*`, combined with the in-tree shim
`core/libs/prx/libc/src/pkgstream.cpp`. The standalone project file is
`pkgstream/CMakeLists.txt`; the CMake target is `libpkgstream`.

```sh
cmake -S pkgstream -B build-pkgstream -G Ninja
cmake --build build-pkgstream -j2
```

This is a CPU-only build: no title launch, Vulkan setup or GPU workload. The
output is `build-pkgstream/libpkgstream.so` on Linux or
`build-pkgstream/libpkgstream.dll` on Windows; the launcher locates the installed
library. The launcher itself needs Python 3 with Tkinter.

The target builds on both platforms: `libpkgstream.so` on Linux and
`libpkgstream.dll` on Windows, with the same C ABI. Linux links `dl`/`pthread`;
Windows needs no extra system libraries. The documented Linux build used GCC
16.2.1; the library is reproducible only with the documented toolchain, and CI
`g++-14` may produce different bytes.

The vendored code keeps the Kyty MIT notice and the kraken provenance recorded
with the import. The in-tree licence/provenance summary is
`core/kyty/common/pkg/README-LICENSE.md`; preserve it and the other notices in
source and binary distributions.

A release archive may include the built `libpkgstream.so` (Linux) or
`libpkgstream.dll` (Windows); the git repository
stays source-only. Do not commit the built binary, and do not treat an older
prebuilt copy as interchangeable with a current source build.

### 8.2 Entry points

`ANYPS5_PKG` names the package. At run time the loader opens the built
`libpkgstream.so` from the path in `ANYPS5_PKGSTREAM` if set, otherwise through
the dynamic loader's library search path. The library exports
`pkg_stream_open`, `pkg_stream_lookup`, `pkg_stream_read`, `pkg_stream_list` and
`pkg_stream_name_matches`.

Call chain for a guest read:

```text
guest read/fread
  → libkernel ArchivedFile read
  → libc AppArchive descriptor read
  → libpkgstream pkg_stream_read
  → PkgImageReader::Read
  → decoded-block cache (LRU)
  → package block decode
```

APR whole-file reads and `mmap` materialisation use the same backend.

### 8.3 Implementation facts

- Descriptor reads stage 64 KiB at a time and do one bulk copy-out on the fast
  path. If the destination crosses an unwritable page, the code falls back to
  page-by-page short reads.
- A bounded read-ahead service performs a forward read of at most 128 KiB after
  a sequential package read. It has one worker and at most 16 queued jobs. It
  only warms the package block cache; it does not keep a second raw payload
  cache. `ANYPS5_PKG_PREFETCH=0` disables it for A/B runs. Positioned reads,
  seeks and descriptor teardown cancel the token.
- The package-reader implementation holds a global mutex for
  open/lookup/read/list. File opens and metadata lookups can therefore block a
  data read. Its internal read-ahead also runs synchronously on the calling
  thread. These are limitations of the package-reader implementation, not of the
  libc staging code.
- Without `ANYPS5_PKG`, a prepared `app0.zar` (ZArchive) can supply `app0`
  files; `app0/` files take precedence. The archive is read-only and supports a
  subset of file operations.
- The package is read, not extracted in place. The launcher does not copy the
  whole title out of it.

### 8.4 Failure modes

- `ANYPS5_PKG is set but libpkgstream could not open it` — bad path, unreadable
  package, or missing/incompatible library. Build the current `libpkgstream`
  target rather than reusing an older prebuilt copy.
- An older prebuilt `libpkgstream` that predates the shim exception fix may abort
  on a failed open; a current source build returns the failure cleanly.
- A corrupt package can return short reads or throw from the decoder.
- A path that is not a regular file may be rejected by the APR resolver; a
  guest assert can follow if the title assumes it exists.
- A title that rewrites or reads files while the package is being streamed can
  hit the archive's read-only/limited operation set.

## 9. Known failure modes and diagnosis

### 9.1 Host RAM exhaustion during world load

**Symptoms:** system RAM/swap climbs during load; the process is killed or the
watchdog stops it; GPU memory may look fine. Imports pinned in host memory
dominate.

**Diagnosis:** record RSS/PSS, `RssShmem`, swap, `MemAvailable`, GPU VRAM/GTT and
the `[gpu] host import budget` / `[kyty-mem]` lines. Distinguish guest direct
memory from pinned host imports.

**Do not:** disable overcommit/OOM protection, raise every budget, or blame the
GPU. This is not fixed in v0.1.0.

### 9.2 Image allocation failure

**Symptoms:** `[kyty-image-alloc] failed result=-2 ...` with extent, format and
attempted fallbacks. `2147483647` means a step was never attempted.

**Diagnosis:** note format (depth formats are common), extent, usage, memory
budget, heap usage and whether the unrestricted fallback ran. The release base
retries a broader fallback when the host-only filter fails; a remaining failure
is usually genuine pressure, fragmentation or a driver limit.

### 9.3 Descriptor-pool exhaustion

**Symptoms:** `descriptor pool creation failed: ErrorOutOfDeviceMemory ...`,
`[kyty-descriptors] no submitted retirement to wait for`. The base retires
submitted pools at a safe boundary and uses a bounded pressure fallback. A
remaining failure means the device cannot make progress under the demanded
layout.

### 9.4 Mirror admission refusal

**Symptoms:** `[kyty-mirror] refused guest range ... occupancy ...` followed by
`the GPU requested an unadmitted mirror range`.

**Diagnosis:** occupancy, pinned vs unpinned, free slots, whether the requested
range's windows were scattered, whether reclaim ran, and whether an unbind was
in flight. A pin lifetime bug looks like "all my windows are pinned"; a planning
bug looks like "there are free slots but the run cannot be placed".

### 9.5 Device loss / GPU hang

**Symptoms:** `vkQueueSubmit failed: ErrorDeviceLost`, amdgpu ring timeout, driver
reset. The base reports it as device loss, not "not implemented", and stops.

**Diagnosis:** last submission tick, shader/pipeline ids, indirect dispatch
arguments, whether a loop guard or dispatch refusal fired, GPU temperature/power
(if available), driver version. A lost device is not recoverable by retrying the
same submit.

### 9.6 Shader binding / descriptor errors

**Symptoms:** `shader resource specialization failed`, `buffer descriptor has
reserved dst_sel`, `shader binding resolution failed`, pipeline variant
mismatch.

**Diagnosis:** shader hash, module/variant id, descriptor word, stage, GPU and
driver. Some encodings are AMD-specific and must be normalized for the host;
do not relax validation globally without checking the format semantics.

### 9.7 Guest assert / `int 0x41`

A guest-side assertion trap. It is not necessarily a GPU bug. Common causes are
a failed file/metadata resolution, a missing module, an unexpected return value
or an unsupported service. The trap may be inline in the title's code and not
go through libc's assert printer, so the log may only show the trap address.

**Diagnosis:** the faulting guest address and the last imports that returned an
error; APR/filepath resolution is a frequent culprit. Do not "fix" it by
silencing the assert.

### 9.8 Missing module

`[module] dlopen: <path> was not relinked` means the title loaded a module that
the conversion did not include. Add its directory to preparation and re-run.
Some titles continue with an error; others stop.

### 9.9 Cache mismatch / recompilation

`StoreMismatch`, `Vulkan pipeline cache: invalidating`, or a sudden return of
first-run stalls after an update. This is expected when the stamp, GPU, driver
or `DISPLAY` changed. Confirm the cache is for the current build/device; do not
hand-edit headers.

### 9.10 Compile stalls

`[kyty-gpl] stall`, `[kyty-variant] build`, `runtime_pipeline` or a
`Compiling shaders` notice. A pipeline a draw waits for is built on the draw
thread if async work has not started. No draw is intentionally skipped for a
pipeline miss. Precook and warm caches are the fix; a stall is not proof of a
rendering bug.

## 10. Testing and CI

- **CPU-only:** relinker tests, host-side library tests, shim tests that do not
  need a device, Python tool tests, sanitizer builds. These can run without a
  GPU.
- **GPU-backed:** shim execution tests, mirror/sparse tests, pipeline replay,
  frame capture/replay and any test that creates a real device. They require a
  real Vulkan device and must not be counted as passed when skipped.
- **Sanitizers:** ASan and TSan builds exist. TSan cannot see uninstrumented
  driver/Mesa locking; use the project's suppressions. Guest memory is written
  with plain stores by design, so TSan reports some races that are part of the
  model.
- **Regression discipline:** a change to the shader recompiler changes the store
  stamp and invalidates precooks. Say so in the change description. A change to
  image-heap capacity or pipeline layout changes pipeline keys without changing
  the stamp; expect recompiles.
- **Known baseline failure:** `kyty_shim_mirror_admission` is a pre-existing
  failure in the preparation evidence. Do not present a targeted green subset as
  a full-suite pass.

## 11. Change hazards

1. **Adding a silent fallback for a required feature.** It usually moves the
   failure somewhere less diagnosable. If the mirror or sparse binding is
   missing, refuse.
2. **Hardcoding a title or device.** No per-title shader hashes, VRAM thresholds
   or cache stamps in defaults. Detect and branch.
3. **Changing stamped sources without a precook plan.** Every shader store
   becomes invalid. That is acceptable, but it must be intentional.
4. **Changing pipeline layout/image-heap capacity.** Pipeline keys and driver
   binaries change even when the stamp does not. Expect a wave of compilations.
5. **Assuming a larger device budget is safer.** It can starve the desktop; a
   smaller one can spill to host memory. Use detection and leave reserves.
6. **Treating `MemAvailable` as free RAM.** It includes reclaimable shmem.
   Watch swap and pinned imports too.
7. **Retrying a lost device.** Vulkan work on a lost device is invalid; report
   and stop.
8. **Shipping derived data.** Shader stores, pipeline caches, frame captures and
   logs can contain proprietary title material. Keep them local.
9. **Changing presentation pacing and calling it performance.** Rendered and
   presented frames are different. Measure both, and never call a presentation
   cadence gameplay FPS.
10. **Shipping an ISA target that the host cannot run.** The effective default is
    `x86-64-v3`; older hosts need an explicit `-DANYPS5_MARCH=x86-64-v2` build.
    Empty is not a baseline, and lowering the host target does not lower the
    guest title's ISA requirements.
11. **Assuming a moved cache comes with you.** `KYTY_PIPELINE_CACHE_DIR` changes
    the location; it does not copy or migrate the old cache, and a cache from
    another build/GPU is invalid anyway.

## 12. Diagnostic surface

Commonly useful, without duplicating the full settings reference:

- Host report: OS, CPU, RAM, GPU, driver, Vulkan items.
- Frame profile: per-run flamegraph and report in `_FrameProfile/`.
- Flip telemetry and per-flip timing for completed guest flips.
- Pipeline-stall logging and session logs.
- Hang snapshot: last submissions, semaphores, mirror binds, unfinished ticks and
  thread state.
- Shader-variant logging: module ids and cache-key fingerprints.
- Cache location: `KYTY_PIPELINE_CACHE_DIR` (unset/empty means `_PipelineCache`).
- Build target: the `ANYPS5_MARCH` value and the compiler's default, when
  reporting an illegal-instruction or packaging failure.
- Memory lines: `[kyty-mem]`, host-import budget, texture-cache budget.
- Mirror lines: occupancy, pins, reclaim.
- Crash reports: signal/exception, faulting instruction, registers, stack scan.

The full `APS5_*`, `ANYPS5_*` and `KYTY_*` references live in the source tree
under `docs/dev/`. The launcher exposes the common user-facing subset and keeps
debug controls separate.

## 13. Glossary

| Term | Meaning |
|---|---|
| **NID** | Console export identifier; imports are bound by it. |
| **Relinker** | Converts a PS5 ELF and modules into a native host program. |
| **Guest** | The title's code and memory model. |
| **Host** | The Linux/Windows process and hardware running it. |
| **Shim / KytyShim** | Glue between AnyPS5 libraries and the Kyty core. |
| **PM4** | AMD GPU command packet format used by the console. |
| **Mirror** | Sparse Vulkan buffer mirroring guest memory for the GPU. |
| **Window** | 16 MiB unit of the mirror window table. |
| **Import** | Guest host-memory range exposed to the GPU without a copy. |
| **Stamp** | Hash identifying the shader-store/translator format. |
| **Precook** | Build shaders/pipelines before play on a matching device. |
| **Rendered FPS** | Rate of new frames produced by GPU work. |
| **Presentation FPS** | Rate of frames handed to the display. |
