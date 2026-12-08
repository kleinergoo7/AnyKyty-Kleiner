# AnyKyty v0.1.0 — Experimental Developer Preview

> **v0.3.0 test builds.** The `m2-capture-replay` integration branch produces
> v0.3.0 Linux and Windows test artifacts with a shared Rust core, Linux
> `.zar`/folder input and Windows parity. They are **not public releases**;
> KI-21 and KI-22 still block publication. The v0.1.0 material below remains
> the last public developer preview.


Release date: 2026-12-05
Licence: GPL-2.0
Status: experimental developer preview. Not a stable release.

## What this is

AnyKyty converts a supported PS5 title into a native Linux or Windows program
and runs its GPU work through Vulkan. Game data is read directly from the
package; a full package extraction is not required. The v0.1.0 preview adds a
graphical launcher, automatic executable preparation, hardware detection,
graphics presets, persistent pipeline caches and clearer diagnostics.

## What is demonstrated

- The test title, referred to here as **Game 6**, reaches real rendering on the
  reference AMD RADV configuration (RX 580, Ryzen 7 5800X, 24 GB).
- Image allocation, shader/pipeline caching, FPKG streaming and the launcher
  flow are implemented.
- Rendered FPS and presentation FPS are reported separately.

## What is not demonstrated

- **Sustained player-controlled gameplay has not been demonstrated.**
- No compatibility list, no stability guarantee, and no claim that presentation
  cadence is gameplay FPS.
- NVIDIA, Intel, newer AMD, Windows and hybrid-GPU configurations are
  experimental or untested as documented in COMPATIBILITY.md.
- GPU/runtime testing on the reference RX 580 / RADV machine was resumed after
  earlier machine-check events. Several runs reached real rendering and no new
  machine-check event was observed. One run hit a RADV ring timeout and soft
  reset; high-memory-budget runs exposed an unresolved 512x512 D16 image
  allocation failure or host-RAM exhaustion during world load.

## Hardware

AnyKyty targets AMD (RADV/AMDVLK), NVIDIA and Intel GPUs through Vulkan.
Capabilities, budgets, resolution scale and fallbacks are detected at run time.
The reference machine is one tested configuration, not a default profile.
Polaris-era workarounds are conditional on detection.

See `COMPATIBILITY.md` for the Supported / Experimental / Untested tiers.

## Install

1. Install the runtime dependencies for your distribution (see
   `BUILDING.md`).
2. Unpack the archive and run `launcher/run-launcher.sh`.
3. Select your package, let the launcher prepare the executable, choose a
   preset and launch.

Installation and removal are non-destructive; see `QUICKSTART.md`.

## Contents

- `docs/` — README, quick start, building, compatibility, known issues,
  troubleshooting, security, status, architecture knowledge.
- `launcher/` — graphical launcher.
- `packaging/` — build, setup, archive and CI tooling.
- Source tree (sanitized; no game content, packages, executables, modules or
  game-derived caches).

## Integrity

`SHA256SUMS` accompanies the release archive. Verify with
`sha256sum -c SHA256SUMS`.

## No game content

This release contains no game packages, game executables/modules, proprietary
SDK material, or game-derived shader/pipeline caches. You must supply your own
legally obtained package.
