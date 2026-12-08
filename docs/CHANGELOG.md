# Changelog

All notable changes to the public AnyKyty release are recorded here. The
project does not yet follow a fixed calendar or semantic-versioning cadence;
v0.1.0 is the first public preview.

## Revision history

| Version | Date | Base commit | Status |
|---|---|---|---|
| 0.3.0 | 2026-12-08 | `m2-capture-replay` test branch | Internal test build; publication blocked by KI-21/KI-22 |
| 0.1.0 | 2026-12-05 | `0131a76014adbae567d84d4c92162fa04c993253` (final release head) | Experimental Developer Preview |

No earlier public release exists. Development builds before this date were
private and are not compatibility references.

## v0.3.0 — 2026-12-08 (internal test build)

### Added

- A shared Rust core for ZArchive reading, FPKG streaming, CPU policy, platform
  names, `sce_sys` staging, save directories and failure summaries; Windows
  `AnyKyty.exe` and the Linux `anykyty-tool` helper use the same code.
- Linux launcher input parity: an FPKG, an `app0.zar` or an extracted folder
  now share one prepare/launch path. The archive is read in place and only the
  executable, modules and `sce_sys` are written.
- Automatic `--to-intel` conversion from SSE4a/CLWB detection on Linux and
  Windows, with the `ANYKYTY_TO_INTEL` override.
- A structured `error.log` summary on a nonzero exit, with decoded NTSTATUS
  and POSIX signal exits.
- Windows save directories and full `sce_sys` extraction, including trophy
  metadata.
- A winelib developer build and loading-screen target. The native fixed-base
  loader reaches the real guest loading screen; the winelib host remains
  blocked by Wine's low-memory reservation (see `docs/dev/WINELIB.md`).

### Fixed

- Relinker-generated `work/app0` (converted `*.guest.prx` modules) is merged
  into `run/app0`, so prepared executables find their modules (KI-24).
- ZArchive extraction no longer panics on non-ASCII sibling paths, and
  extended name lengths are decoded correctly.
- Linux folder input detects `app0.zar`, avoids copying it into the run tree,
  and no longer reports an intentional Stop as a crash.

### Publication gate

This is an internal test build. KI-21 (SPIRV-Tools licensing) and KI-22
(submodule notices) remain open; do not publish the artifacts as a public
release until both are resolved.

## v0.1.0 — 2026-12-05

### Added

- First public documentation set: quick start, building, compatibility,
  troubleshooting, security, status and maintainer knowledge.
- The v0.1.0 launcher workflow: FPKG selection, automatic executable
  preparation, Potato/Low/Medium/High/Custom presets, reported-resolution
  scaling, async shader compilation, adaptive memory budgets, controller and
  keyboard/mouse mapping, GPU feature detection, a basic/advanced split, and
  separate rendered/presentation FPS readouts. The launcher runs on Python 3 +
  Tkinter and locates the installed `libpkgstream.so`.
- Direct FPKG streaming through `ANYPS5_PKG` and `libpkgstream.so`, with a
  decoded-block cache and bounded read-ahead, as an alternative to a fully
  extracted tree. `libpkgstream` is built from vendored KytyPS5 package-reader
  sources under `core/kyty/common/pkg/**` plus the in-tree shim, via the
  `libpkgstream` target. It builds on Linux (`libpkgstream.so`) and Windows
  (`libpkgstream.dll`) with the same C ABI; the documented GCC 16.2.1 build is
  the reproducibility reference, and CI `g++-14` may produce different bytes.
- Persistent shader-store, Vulkan pipeline-cache, per-pipeline-binary and
  driver-disk-cache handling with documented invalidation rules.
- Hardware-aware feature selection for sparse binding, native ray tracing,
  graphics pipeline libraries, pipeline binaries, fragment-shader barycentric
  and host memory imports, with visible fallbacks where a fallback exists.
- Adaptive default memory budgets derived from driver-reported device budgets
  and host memory, with explicit advanced overrides.
- `-DANYPS5_MARCH` build option. The effective default is `x86-64-v3`;
  `x86-64-v2` is documented for older x86-64 hosts. An empty value is not a
  portable baseline (see [BUILDING.md](BUILDING.md#instruction-set-target-anyps5_march)).
- `KYTY_PIPELINE_CACHE_DIR` runtime setting to relocate the shader/pipeline
  cache. Unset or empty keeps the working-directory `_PipelineCache`.
- Manual-only Linux and Windows build workflows that package and upload the
  compiled runtime, plus separate manual test workflows. Linux runs launcher,
  libpkgstream, CPU and lavapipe GPU tests in one build; Windows runs the CPU
  suite by default and offers an opt-in self-hosted GPU job.
- A release-first archive README and `docs/RELEASE_NOTES.md`, with the current
  evidence and known limits linked from the first screen.

### Changed

- The Kyty graphics core is the only GPU driver in the release. The historical
  AnyPS5 GPU driver and its shader recompiler are not part of this build.
- The default build is a general-purpose build. It does not hardcode the
  reference machine's VRAM, RAM, cache stamp or device-specific workarounds.
- The Kyty core and AGC shim now honour `ANYPS5_MARCH` instead of forcing
  `x86-64-v3` internally. The effective default remains `x86-64-v3`.
- Polaris/RX 580-specific behaviour (for example the absence of
  fragment-shader barycentric and host-import limitations) is selected from the
  detected device/driver, not applied globally.
- High and Custom launcher presets leave `KYTY_MEMORY_BUDGET_MB` unset (shown
  as `0 = automatic`), so the runtime's device-derived budget applies instead
  of a second, tighter launcher cap. Potato, Low and Medium keep their
  conservative shares.
- The image-allocation path retries an unrestricted spill fallback when the
  host-only filter fails, fixing a depth-image allocation stop seen on the
  reference machine (`edd5ee2151b`). This is a general allocator fix, not a
  title-specific one.
- Presentation, command submission and descriptor-pool paths report device loss
  and memory pressure with explicit errors instead of mislabelling them as
  unimplemented features.

### Fixed

- Image allocation could fail for common depth formats when the host-only
  memory-type filter produced no candidate; the allocator now retries a broader
  fallback before failing.
- Descriptor-pool demand can make forward progress by retiring submitted pools
  at the next safe boundary, instead of exiting when no retirement is currently
  waitable.
- Implausible indirect compute group counts are refused rather than submitted,
  avoiding a class of GPU ring timeouts from corrupt guest arguments.
- FPKG descriptor reads stage 64 KiB at a time and use a bulk copy-out on the
  fast path, reducing package round trips for large reads.

### Maintenance

- pkgstream C-shim entry points now catch exceptions at the `extern "C"` boundary and return a clean failure, so a failed package open cannot unwind into the guest.

Release-hygiene changes in the same commit range. They are build/package
cleanup, not rendering or performance improvements.

- Removed the dead `FrameStepHack` call and header left by the imported-source
  cleanup. The symbol had no definition and would break a full host link.
- Removed local home-directory defaults from the precache command-line tools;
  affected tools now require an explicit path.
- Marked shebang tool scripts executable and registered the profile-runtime
  test (`profile_runtime`).

### Known limitations

- **No sustained player-controlled gameplay has been demonstrated.** The test
  title reaches real rendering on the reference machine, but world load can
  exhaust host RAM because imports pin guest pages. The unvalidated
  import-residency work is not part of v0.1.0.
- GPU/runtime testing was resumed on the reference machine. Several runs
  reached real rendering with no new machine-check event. High-memory-budget
  runs still exposed an open 512x512 D16 image-allocation failure and host-RAM
  exhaustion during world load. No GPU validation is claimed for configurations
  that were not run.
- No stable-compatibility list. "Reached rendering" is not "playable".
- Sparse binding and a sufficiently large sparse guest mirror are required; a
  device without them is refused.
- Some titles, engines and features remain unsupported. See
  [KNOWN_ISSUES.md](KNOWN_ISSUES.md).
- Packaging, launcher screenshots and end-to-end install archives are release
  engineering artifacts, not evidence of runtime validation.
- **v0.1.0 is not legally cleared and must not be published.** SPIRV-Tools
  (Apache-2.0) is statically linked into GPL-2.0-only `kyty_gpu`; a relicense,
  isolation or linking-exception decision is required. Four submodules also lack
  explicit top-level licence notices and must be resolved. See
  [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

### Documentation

- Added [README.md](README.md), [QUICKSTART.md](QUICKSTART.md),
  [BUILDING.md](BUILDING.md), [CONTRIBUTING.md](CONTRIBUTING.md),
  [COMPATIBILITY.md](COMPATIBILITY.md), [KNOWN_ISSUES.md](KNOWN_ISSUES.md),
  [TROUBLESHOOTING.md](TROUBLESHOOTING.md), [SECURITY.md](SECURITY.md),
  [STATUS.md](STATUS.md) and
  [EMULATOR6_KNOWLEDGE.md](EMULATOR6_KNOWLEDGE.md).
- Documented rendered FPS separately from presentation FPS, and prohibited
  presenting either as gameplay FPS without evidence.
- Documented the `ANYPS5_MARCH` build target and the
  `KYTY_PIPELINE_CACHE_DIR` cache-location setting, including their defaults
  and caveats.
- Documented `libpkgstream` as an in-tree build from vendored KytyPS5
  package-reader sources plus the shim, with the `libpkgstream` target,
  GPL-2.0-only/Kyty MIT/kraken provenance, the in-tree
  `core/kyty/common/pkg/README-LICENSE.md`, and the release-archive/source-only
  distinction.

## Unreleased

Work that is not part of v0.1.0 and must not be treated as shipped:

- Import-residency and guest-page reclamation work, isolated on a development
  branch, intended to address the world-load host-RAM stop.
- Broader hardware validation and a public compatibility report pipeline.
- Packaging and launcher polish beyond the preview workflow.

Nothing in this section is a promise of a future release.
