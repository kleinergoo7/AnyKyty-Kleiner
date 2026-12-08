# AnyKyty v0.1.0 — Experimental Developer Preview

> **v0.3.0 test builds.** The `m2-capture-replay` integration branch produces
> v0.3.0 Linux and Windows test artifacts with a shared Rust core, Linux
> `.zar`/folder input and Windows parity. They are **not public releases**;
> KI-21 and KI-22 still block publication. The v0.1.0 material below remains
> the last public developer preview.


**Date:** 2026-12-05  
**Source base:** `0131a76014adbae567d84d4c92162fa04c993253` (final v0.1.0 release head)  
**Licence:** GNU General Public License version 2 (GPL-2.0)

AnyKyty turns a PS5 title that you dumped and decrypted yourself into a native
x86-64 program for Linux or Windows. It is not a virtual machine and it does not
interpret the title's CPU code: the [relinker](EMULATOR6_KNOWLEDGE.md#3-relinker)
converts the executable once, AnyPS5's system libraries answer the title's
imports, and the Kyty graphics core translates the title's GPU work to Vulkan.

This is the first public developer preview. It is **experimental**. There are no
stable-compatibility claims, no supported-game list, and no promise that a
particular title reaches gameplay.

> **Status in one paragraph.** On the project's reference machine — an AMD
> RX 580 (Polaris, RADV), Ryzen 7 5800X, 24 GB RAM, Linux — the test title,
> referred to here as **Game 6 (GAME00000)**, reaches real rendering. Sustained player-controlled
> gameplay has **not** been demonstrated. The remaining local stop is host RAM
> exhaustion while the world loads: guest pages pinned by imports accumulate
> faster than the process releases them. The reference machine is one tested
> configuration, not the target of the release.

## What v0.1.0 contains

- **The relinker.** Converts a decrypted PS5 ELF executable and its bundled
  modules into a native `app.elf` (Linux) or `app.exe` (Windows), with imports
  bound by NID to AnyPS5's reimplemented system libraries.
- **AnyPS5 system libraries.** `libkernel`, `libc`, `libSceAgc`,
  `libSceVideoOut`, input, audio, save data, trophies and the rest of the
  compatibility surface needed by native PS5 titles.
- **The Kyty Vulkan core.** PM4 command processing, resource resolution, draw
  and dispatch recording, shader translation to SPIR-V, ray-tracing paths and
  presentation. It is the only GPU driver in this release.
- **Direct FPKG streaming.** With `ANYPS5_PKG` and the `libpkgstream` library, game data
  is read from the package through a decoded-block cache instead of being fully
  extracted first. `libpkgstream` is built from the vendored package-reader
  sources under `core/kyty/common/pkg/**` plus the in-tree shim; it is built on Linux (`libpkgstream.so`) and Windows (`libpkgstream.dll`) with
  the same C ABI. The documented
  build used GCC 16.2.1; CI `g++-14` may produce a different binary. See
  [the build section](BUILDING.md#package-streaming-library-libpkgstreamso).
  `app0.zar` remains an alternative for prepared trees.
- **Persistent shader and pipeline caches.** A build-stamped shader store,
  device-signed Vulkan pipeline caches, optional per-pipeline binaries and the
  driver's own disk cache. See [cache invalidation](EMULATOR6_KNOWLEDGE.md#7-shader-and-pipeline-caches).
- **The v0.1.0 launcher.** FPKG selection, automatic executable preparation,
  Potato/Low/Medium/High/Custom presets, resolution scaling, async shader
  compilation, adaptive memory budgets, controller and keyboard/mouse mapping,
  GPU feature detection, a basic/advanced split, separate rendered and
  presentation FPS readouts, and actionable error messages. The launcher needs
  Python 3 + Tkinter and locates the installed `libpkgstream.so`.
  See [the launcher](QUICKSTART.md#3-the-v010-launcher).
- **Build and cache configurability.** Packagers can select the host
  instruction-set target with `-DANYPS5_MARCH`, and users can relocate the
  shader/pipeline cache with `KYTY_PIPELINE_CACHE_DIR`. The defaults remain
  x86-64-v3 host code and a working-directory `_PipelineCache`. See
  [BUILDING.md](BUILDING.md#instruction-set-target-anyps5_march) and
  [the cache location](QUICKSTART.md#38-basic-and-advanceddebug-separation).

## Architecture at a glance

```text
PS5 dump (your own, decrypted)
        │
        ▼
  relinker ──► app.elf / app.exe  +  libs/*.prx  +  app0/
        │
        ▼
  native process
        ├── guest title code runs on the host CPU
        ├── AnyPS5 system libraries implement the PS5 ABI
        └── KytyShim hands command buffers to the Kyty core
                │
                ▼
        command processor → Resolve → Execute → Record
                │
                ▼
             Vulkan driver → GPU
                │
                ▼
        libSceVideoOut → window / presentation
```

The title's own CPU code is native. The emulation boundary is the system-library
ABI and the GPU command stream, not an instruction interpreter. The full
maintainer-level description is in
[EMULATOR6_KNOWLEDGE.md](EMULATOR6_KNOWLEDGE.md).

## Hardware, honestly

v0.1.0 is a **general-purpose release**, not a build tuned to the reference
machine. AnyKyty targets **AMD, NVIDIA and Intel GPUs through Vulkan wherever
the required features exist**. It detects the vendor, device, driver, Vulkan
features, memory budgets and display at run time, then chooses budgets,
fallbacks and feature paths from what it finds. It does not ship a preset tuned
to the reference machine.

| Tier | Meaning | Examples |
|---|---|---|
| **Supported** | The release is intended for this general configuration and at least one direct observation on this revision reached rendering. Not a gameplay or compatibility guarantee. | Linux x86-64 as a build/runtime target |
| **Tested reference (not a support guarantee)** | The local machine the project happened to test. It is not a recommended profile, a minimum, or a promise that similar hardware works. | The reference RX 580 / Ryzen 7 5800X / 24 GB configuration |
| **Experimental** | The code path exists and is expected to be usable, but evidence is partial, from an earlier revision, or from contributor reports. | AMD RADV on newer RDNA; NVIDIA proprietary on Linux/Windows |
| **Untested** | No direct evidence for v0.1.0. It may work; do not assume it does. | Intel ANV/Windows, AMDVLK, many CPU/RAM/VRAM combinations |

The evidence basis, including the limits of local testing, is in
[COMPATIBILITY.md](COMPATIBILITY.md). The short version: the reference RX 580 /
RADV machine reached real rendering in several runs with no new machine-check
event, but sustained gameplay is not demonstrated and high-memory-budget runs
exposed open allocation and host-RAM limits.

## Quick start

1. Read [COMPATIBILITY.md](COMPATIBILITY.md) and
   [SECURITY.md](SECURITY.md).
2. Install the release archive or build from source
   ([BUILDING.md](BUILDING.md)).
3. Start the launcher, select your legally dumped FPKG, and let it prepare the
   executable and runtime ([QUICKSTART.md](QUICKSTART.md)).
4. Start with the **Medium** preset on unknown hardware; move down if memory
   pressure or shader stalls dominate, up if the GPU has headroom.
5. Expect first-run compilation stalls unless the title has been precooked.
   See [KNOWN_ISSUES.md](KNOWN_ISSUES.md).

If something fails, [TROUBLESHOOTING.md](TROUBLESHOOTING.md) maps the common
messages to causes and next steps.

## Measuring frame rate correctly

AnyKyty keeps two different numbers apart, and so must any report:

- **Rendered FPS** — how often the title's GPU work produces new rendered
  frames. This is the number that describes rendering throughput.
- **Presentation FPS** — how often completed frames are handed to the window
  and displayed. It is shaped by vblank, present mode, frame pacing, the FPS
  limit and duplicate or early flips.

Neither is automatically "gameplay FPS". A presentation counter can show a
steady cadence while the title is stalled, loading, replaying a cached frame or
waiting on a compile. **Never present presentation cadence as gameplay FPS.**
The launcher shows both values separately; the telemetry and definitions are in
[STATUS.md](STATUS.md#rendered-fps-versus-presentation-fps).

## Documentation map

| Document | Use it for |
|---|---|
| [QUICKSTART.md](QUICKSTART.md) | Install, first launch, launcher UX, input, removal |
| [BUILDING.md](BUILDING.md) | Build dependencies, commands, tests, packaging |
| [CONTRIBUTING.md](CONTRIBUTING.md) | How to contribute code, tests, hardware reports |
| [CHANGELOG.md](CHANGELOG.md) | What changed in v0.1.0 and revision history |
| [COMPATIBILITY.md](COMPATIBILITY.md) | Hardware tiers, requirements, evidence |
| [KNOWN_ISSUES.md](KNOWN_ISSUES.md) | Current defects and workarounds |
| [TROUBLESHOOTING.md](TROUBLESHOOTING.md) | Error messages and recovery |
| [SECURITY.md](SECURITY.md) | Threat model, reporting, hardening |
| [STATUS.md](STATUS.md) | Detailed project and validation status |
| [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) | Third-party notices and the publication/licensing caveat |
| [EMULATOR6_KNOWLEDGE.md](EMULATOR6_KNOWLEDGE.md) | Durable architecture and maintenance knowledge |

## Legal and attribution

AnyKyty is for interoperability, research, preservation and compatibility. It
does not include, distribute or require copyrighted game data, firmware, keys or
proprietary libraries. No game is provided. Use only titles you own and dumped
yourself, as the law where you live allows. This project is independent and is
not affiliated with, authorised or endorsed by Sony Interactive Entertainment.
"PlayStation" and "PS5" are trademarks of Sony Interactive Entertainment Inc.

> **Publication blocker:** v0.1.0 is **not legally cleared** and must not be
> published until the SPIRV-Tools Apache-2.0 / GPL-2.0-only decision and four
> missing submodule notices are resolved. See
> [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

AnyKyty is built on **AnyPS5** by boykopovar and its contributors (relinker and
system libraries) and on **KytyPS5**, itself built on Kyty by InoriRus (graphics
core). AnyPS5 and the Kyty core are distributed under GPL-2.0; the original Kyty
code is MIT. `libpkgstream` is built from vendored KytyPS5 package-reader
sources under GPL-2.0-only, including the SharpEmu GPL-2.0-only attribution for
the container parsing, with the Kyty MIT notice and kraken provenance. The
in-tree summary is `core/kyty/common/pkg/README-LICENSE.md`; see
[the build section](BUILDING.md#package-streaming-library-libpkgstreamso).
File-by-file provenance is maintained in the source tree under
`docs/dev/THIRD_PARTY_KYTY.md`; the full licence text ships as `LICENSE`.
