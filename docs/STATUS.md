# Project status — v0.1.0

> **v0.3.0 test builds.** The `m2-capture-replay` integration branch produces
> v0.3.0 Linux and Windows test artifacts with a shared Rust core, Linux
> `.zar`/folder input and Windows parity. They are **not public releases**;
> KI-21 and KI-22 still block publication. The v0.1.0 material below remains
> the last public developer preview.

## 2026-12-08 modernization status (M1–M2)

The v0.1.0 snapshot below is still the last public developer preview. It is not
the whole current state: the post-release `m1-correctness` and
`m2-capture-replay` work is tracked in [dev/MILESTONES.md](dev/MILESTONES.md),
which is the authoritative M1–M6 index.

- **M1 — implemented and unit-verified; runtime acceptance outstanding.** The
  three fixes are APR compact write-address completion (`bd2fbb8e58`), mirror use
  on cached descriptor read views (`c0828d3a7f`) and live-lane values in quad
  votes (`75bba53518`). Host units pass: 11/11 APR and 17/17
  shader/recompiler. Runtime acceptance is not met: the 600 s pass used the
  diagnostic guard and truncated four compute shaders, and the clean-build rerun
  failed at 413 s with a ring timeout. The remaining runaway pixel/compute loops
  are a pre-existing old-shader-model limitation; **M4a** is the proposed
  dependency for the M1 runtime gate. This is not a 15-minute stability pass.
- **M2 — implemented and pushed; acceptance incomplete.** Capture format v4
  (group-tagged remap snapshots, indirect fields, enforced reference hashes),
  replay/report tools, the capture diff and the shader differential are
  committed on `modernization/m3-m4`. The host strict round-trip and the
  twin/mutant differential pass. A complete live the PS5 title frame is still not
  replayable: the warm-up never reaches a flip, so live-frame and live-remap
  replay remain outstanding. Strict replay deliberately refuses a remap;
  non-strict replay supports at most one remap from the newest snapshot.
- **M3–M6 — not milestone-started.** This includes M4a/M4b; M5 and M6 are out
  of scope for the current phase.

M2 test-count correction: the committed
`title-tools/evidence/2026-12-07/m2/ctest.txt` is 23/23 = 6 capture/replay + 17
shader/recompiler. The 11 APR tests are separate in
`title-tools/evidence/2026-12-07/m1/apr-ctest.txt`; the combined distinct coverage is
11 APR + 6 capture + 17 shader/recompiler = 34 tests.

The v0.1.0 statements below remain accurate for that release; they are not
superseded by the unit-level M1/M2 progress.

**Snapshot date:** 2026-12-05  
**Release:** v0.1.0 Experimental Developer Preview  
**Base commit:** `0131a76014adbae567d84d4c92162fa04c993253` (final v0.1.0 release head)  
**Licence:** GPL-2.0

This page states what is known, what is not known, and how strong the evidence
is. It is deliberately narrower than the code's ambitions.

## Bottom line

On the project's reference machine — AMD RX 580 (Polaris, RADV), Ryzen 7 5800X,
24 GB RAM, Linux — the test title **Game 6 (GAME00000)** reaches real rendering.
**Sustained player-controlled gameplay has not been demonstrated.** The local
stop is host RAM exhaustion during world load, because imports pin guest pages.
The work that might address it is not in v0.1.0.

v0.1.0 is a general-purpose release, not a build tuned to that machine. It
targets AMD, NVIDIA and Intel GPUs through Vulkan where the required features
exist, and selects budgets, scaling, feature paths and fallbacks from detected
capabilities. But code paths are not evidence, and the hardware evidence is
thin.

GPU/runtime testing was resumed on the reference machine after earlier
machine-check events. Several v0.1.0 runs reached real rendering (about
1,900-2,300 presented frames per 3-4 minute run) and no new machine-check event
was observed. One run hit a RADV ring timeout and soft reset; runs with high
device-memory budgets hit an unresolved 512x512 D16 image-allocation failure or
host-RAM exhaustion during world load. No GPU validation is claimed for a
configuration that was not run.

## Publication and licensing blockers

**v0.1.0 is not legally cleared and must not be published until a licensing
decision is recorded.**

- **SPIRV-Tools / Apache-2.0.** The project is GPL-2.0-only, but SPIRV-Tools is
  Apache-2.0 and is statically linked into `kyty_gpu`. The FSF treats
  Apache-2.0 as incompatible with GPL-2.0-only. A recorded decision is required:
  relicense as GPL-2.0-or-later, isolate or replace SPIRV-Tools, or add an
  explicit GPL-2.0 linking exception. Modified Apache-2.0 sources must be marked
  and their notices retained.
- **Four submodules lack an explicit top-level licence notice.**
  `ffmpeg-core` (LGPL-2.1, notice in `copyright`), `libressl-openbsd`
  (per-file ISC/OpenSSL notices), `libxml2` (MIT, notice in `Copyright`) and
  `xbyak` (BSD-3-Clause, notice in `COPYRIGHT`). These must be resolved and the
  notices included before publication.
- See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the release caveat and
  the in-tree notices. Nothing in this document is a legal clearance.

## Validation levels

Use these levels in reports. Do not skip a level when describing a result.

| Level | Meaning |
|---|---|
| **L0 — Builds** | The source or package compiles. |
| **L1 — CPU tests** | Host/relinker tests pass without a GPU. |
| **L2 — Device initialises** | The runtime selects a Vulkan device and creates the required objects. |
| **L3 — Renders** | New frames from the title reach the display. |
| **L4 — Player-controlled gameplay** | The player can control the title through a sustained session. |
| **L5 — Sustained/stable** | L4 over a meaningful session, reproducible, without a crash or leak that ends it. |

v0.1.0 reaches **L3 on the tested reference configuration** — the local machine,
not a support guarantee. It does **not** claim L4 or L5 on any configuration. A
title that reaches a menu or a loading screen is
not L3; a title that renders but cannot be controlled is not L4.

## What works

- **Relinker.** Converts decrypted PS5 executables and bundled modules to native
  Linux ELF or Windows PE, binds imports by NID, handles guest-module
  precedence, game patches, Intel lowering and fixed-base layouts. CPU-side
  relinker tests exist and run without a GPU.
- **System libraries.** AnyPS5's reimplemented `libkernel`, `libc`, AGC,
  VideoOut, input, audio, save data, trophies and related libraries form a broad
  compatibility surface. Many host-side tests run on CPU.
- **Kyty graphics core.** PM4 processing, resource resolution, draw/dispatch
  recording, shader translation to SPIR-V, pipeline caching, ray-tracing paths
  and presentation. It reaches real rendering on the reference configuration.
- **FPKG streaming.** Direct reads through `ANYPS5_PKG` +
  `libpkgstream.so`, with a decoded-block cache, bounded read-ahead and a
  64 KiB staging path. The library is built from the vendored package-reader
  sources under `core/kyty/common/pkg/**` plus the in-tree shim, via the
  `libpkgstream` target; a release archive may include the built library while
  the git repository stays source-only.
- **Persistent caches.** Build-stamped shader store, device-signed Vulkan
  pipeline cache, optional per-pipeline binaries and the driver disk cache, with
  documented invalidation.
- **Hardware-aware runtime.** Sparse-mirror probing, memory-budget adaptation,
  native ray-tracing selection, pipeline-library gating, barycentric fallback,
  host-import path selection and resolution/presentation scaling.
- **Build/cache configurability.** `-DANYPS5_MARCH` selects the host ISA target
  (`x86-64-v3` effective default; `x86-64-v2` for older hosts), and
  `KYTY_PIPELINE_CACHE_DIR` relocates the shader/pipeline cache. These are
  configuration options, not performance claims.
- **Launcher workflow.** FPKG selection, automatic preparation, presets,
  advanced/debug separation, separate rendered/presentation FPS and actionable
  errors. Packaging and screenshots are preview artifacts.
- **Diagnostics.** Host report, frame profiles, flip telemetry, pipeline-stall
  logs, hang snapshots and crash reporting.

## What does not work, or is not demonstrated

- **No sustained gameplay.** The central unsupported claim.
- **No stable-compatibility list.** No title is certified.
- **World-load host-RAM exhaustion** on the test title. Import residency is not
  fixed in this release.
- **No guarantee for any GPU other than the reference path.** AMD RADV on newer
  RDNA, NVIDIA and Intel are experimental/untested by evidence.
- **Windows AMD runtime** has no report of a title reaching gameplay.
- **Intel GPUs** are unvalidated for v0.1.0.
- **PS4 (GNM) titles and VR** are unsupported.
- **Some titles/engines** render incorrectly or stop; these are not enumerated
  as compatibility results.
- **First-run compilation stalls** remain unless the title is precooked; even a
  precook may leave graphics pipelines to build.
- **Sparse mirror is mandatory.** No software fallback.
- **Direct FPKG streaming is available on Linux and Windows in v0.1.0.** The
  `libpkgstream` target builds `libpkgstream.so` on Linux and
  `libpkgstream.dll` on Windows with the same C ABI. Prepared `app0/` or
  `app0.zar` trees remain alternatives.
- **Older prebuilt package-streaming binaries are not supported.** Build the
  current `libpkgstream` target; a stale prebuilt copy may predate the shim's
  exception hardening.
- **`libpkgstream.so` is not compiler-independent.** The documented build used
  GCC 16.2.1; CI `g++-14` may produce different bytes.

## Evidence recorded for this preparation

The following is the state of the evidence available when this document was
written. It is not a substitute for a fresh run.

| Area | Evidence | Strength |
|---|---|---|
| Source identity | Base commit `0131a76014a...` (final release head); includes the image-allocation fix from `edd5ee2151b` and the vendored `libpkgstream` source. | High |
| CPU-only tests | 9 of 9 targeted infrastructure tests passed in the preparation work. | Moderate; targeted, not the full suite |
| Known CPU test failure | `kyty_shim_mirror_admission` is a pre-existing failure. | High that it is known; not fixed here |
| GPU-backed tests | Many tests need a real Vulkan device and were excluded from CPU-only checks. | Not run in this session |
| Reference rendering | Game 6 (GAME00000) reached real rendering on the reference machine. | One configuration, L3 only |
| M1 modernization | APR, descriptor-mirror and quad-live-lane fixes on `m1-correctness`; 11/11 APR and 17/17 shader/recompiler units. | Unit-verified; runtime acceptance outstanding |
| M2 modernization | Capture/replay v3, strict replay, capture diff and shader differential on `m2-capture-replay`. | Host/unit-verified; live acceptance incomplete |
| Sustained gameplay | Not demonstrated. | Absent |
| Other GPUs | Contributor/earlier-revision reports exist (AMD RDNA, NVIDIA), not revalidated on v0.1.0. | Weak for this release |
| Windows | Builds/CI coverage; limited runtime reports. | Weak for runtime |
| Intel | No report. | None |
| Package-reader build | Vendored sources under `core/kyty/common/pkg/**` plus shim; CMake `libpkgstream` target; Linux `.so` / Windows `.dll`; documented GCC 16.2.1; licence summary in `core/kyty/common/pkg/README-LICENSE.md`. | Source-level; not rebuilt in this docs pass |
| Packaging/launcher | Preview artifacts; screenshots pending. | Release-engineering, not runtime |

The 9/9 figure refers to the targeted CPU-only infrastructure set, not "all
tests pass". Do not quote it as a project-wide green build.

## Component status

| Component | Status | Notes |
|---|---|---|
| Relinker | Working, CPU-tested | Output formats and options documented in the source tree. |
| System libraries | Broad, uneven | Missing imports fail loudly; some services are approximations. |
| Kyty core | Reaches rendering | GPU coverage and gameplay are the gaps. |
| Memory / mirror | Functional with known stop | Image allocation and mirror admission improved; import residency not. |
| FPKG streaming | Functional with in-tree build, Linux and Windows | Built from vendored package-reader sources; `libpkgstream.so` / `libpkgstream.dll`; older prebuilt copies may predate the shim exception fix; compiler-dependent bytes; some operations serialise. |
| Shader/pipeline caches | Functional | Device/build-specific; invalidation documented; not shipped. |
| Launcher | Preview | Python 3 + Tkinter; locates installed `libpkgstream.so`; package/screenshot verification pending. |
| Packaging | Preview | Do not treat an archive as runtime validation. |
| Windows | Experimental | Builds and CI; less runtime evidence. |
| Documentation | This set | Public docs intentionally avoid game assets and local paths. |

## Rendered FPS versus presentation FPS

Any report must keep these separate.

**Rendered FPS** is the rate at which the title's GPU work produces new frames.
It is the number that describes rendering throughput.

**Presentation FPS** is the rate at which completed frames are handed to the
window and displayed. It is shaped by:

- vblank and the display refresh rate;
- present mode (FIFO, mailbox, immediate);
- the FPS limit;
- early flip, where the title gets its flip back before the GPU has finished
  the presentation copy;
- duplicate frames, a static scene, a loading screen or a compile stall;
- compositor behaviour (a hidden Wayland window can be throttled).

A steady presentation counter does not prove new frames, gameplay or progress.
**Never present presentation cadence as gameplay FPS.** Measurement should use
the runtime's flip telemetry with a defined window, and should state whether
caches were cold or warm, the scene, resolution, preset and overrides.

## GPU testing status

The preparation machine earlier logged:

- a bank 5 machine-check event at 02:07;
- an uncorrected bank 12 event at 08:35, labelled a system-fatal error.

GPU work was paused at that point. It was later resumed on the same reference
machine and several v0.1.0 runs completed without a new machine-check event. The
runs reached real rendering but exposed:

- a RADV `ring gfx timeout` followed by a successful soft reset with async
  pipelines disabled;
- a reproducible 512x512x1 D16 image-allocation failure with async pipelines
  enabled and a 4608 or 6144 MiB budget;
- host-RAM exhaustion during world load at an 8192 MiB device budget, caused by
  guest pages pinned by imports.

v0.1.0 ships with that evidence and those open limits. It still has less runtime
validation than its feature set implies; see
[KNOWN_ISSUES.md](KNOWN_ISSUES.md).

## 2026-12-06 the PS5 title run (GAME00000 01.002.001)

The optimized v0.1.0 release archive (`fd48c677…fb15`, Release + ThinLTO + PGO,
libc++, `x86-64-v3`) was run inside the Ubuntu 24.04 chroot with a precompiled
Mesa 26.3.1 overlay. The FPKG was streamed without extraction, `eboot.bin` and
two SELF modules were unwrapped and relinked once, and small `sce_sys` metadata
was materialized. The run reached RADV device selection and the segmented guest
mirror (40 GiB in 20 x 2 GiB buffers, `KYTY_GUEST_MIRROR=0`).

It then stopped at a mirror-capacity limit:

```text
refused guest range 0xb617000000+0x41e9000000: no run of adjacent free or
movable slots of the 40 GiB mirror can hold its 16873 windows
```

That range is 263.6 GiB. RADV Polaris caps `maxBufferSize` and
`maxMemoryAllocationSize` at 4 GiB and sparse address space at 128 GiB, so the
current mirror design cannot admit the title on this GPU. A `SIGSEGV` in
`libSceAgcDriver.prx+0x836b8f` follows the refusal. There was no new MCE, no
GPU reset and no thermal event. See
`anykyty-runs/2026-12-06-title-tools/evidence/RUN-REPORT-2026-12-06.md` for the full
evidence. This is a software/mirror limitation, not a compiler or build-type
issue.

## Roadmap (not promises)

Post-release M1–M6 milestones, their evidence and gates are tracked separately in
[dev/MILESTONES.md](dev/MILESTONES.md). The list below remains the v0.1.0 product
roadmap.

Near-term work, in rough priority order:

1. **Sustained gameplay on the test title.** The missing product milestone.
2. **Import residency / guest-page reclamation.** Address the world-load host-RAM
   stop without weakening safety limits.
3. **Broader hardware evidence.** AMD RADV (RDNA), NVIDIA Linux/Windows, Intel
   ANV, Windows AMD; a reproducible report format.
4. **Pipeline-stall reduction.** Precook coverage for graphics pipelines and
   fewer first-run compiles.
5. **Packaging and launcher polish.** Screenshots, install/remove verification,
   reproducible archives, CPU-only CI for host/relinker tests.
6. **Documentation of failure modes.** Turn every verified crash into a known
   issue with a workaround.

Nothing here is a release commitment. Dates are not promised.

## How to help

The most useful contribution is a careful hardware/title report that states its
validation level and does not overclaim. See
[CONTRIBUTING.md](CONTRIBUTING.md#hardware-and-compatibility-reports) and
[COMPATIBILITY.md](COMPATIBILITY.md). Do not attach game data, FPKGs,
executables, modules, game-derived caches or copyrighted screenshots.
