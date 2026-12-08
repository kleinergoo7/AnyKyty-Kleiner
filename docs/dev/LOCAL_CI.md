# Local CI

This page explains how to reproduce the GitHub Actions builds on a Linux
machine. The scripts in `scripts/ci/` run the same commands as
`manual-linux.yml`; the Windows build still needs a `windows-latest` runner.

## Quick start

```sh
# Syntax + configure + Ninja dry-run only (fast, no compilation)
./scripts/ci/local-ci.sh preflight

# Full local Linux build (same flags as CI: LTO, x86-64-v3, ccache)
./scripts/ci/local-ci.sh build

# Rebuild only what changed (keeps build/, ccache and ThinLTO cache)
./scripts/ci/local-ci.sh incremental

# One target, e.g. the relinker
./scripts/ci/local-ci.sh --target relinker

# Launcher + pkgstream + CPU tests
./scripts/ci/local-ci.sh tests

# Package and validate the release archive
./scripts/ci/local-ci.sh package

# Windows-specific source as a native winelib ELF (developer test)
./scripts/ci/local-ci.sh winelib

# Shared Rust launcher helper for Linux
./scripts/ci/local-ci.sh rust-linux

# Winelib ELF executable showing the real loading screen
./scripts/ci/local-ci.sh winelib-loading
```

Individual steps mirror the workflow step names:

| Script | Workflow step |
|---|---|
| `scripts/ci/setup.sh` | Install CPU-only build tools |
| `scripts/ci/configure.sh` | Configure |
| `scripts/ci/build.sh` | Build |
| `scripts/ci/test.sh` | Launcher / pkgstream / CPU tests, plus the shared Rust core when Cargo is available |
| `scripts/ci/package.sh` | Package compiled builds |
| `scripts/ci/winelib.sh` | Build/test Windows `pkgstream` source as winelib |
| `scripts/ci/build-rust-linux.sh` | Build the shared Rust `anykyty-tool` helper |
| `scripts/ci/winelib-loading.sh` | Build/run the winelib loading-screen target |
| `scripts/ci/validate-artifacts.sh` | Artifact checks (checksums, contents) |
| `scripts/ci/configure-windows.sh` | Linux-hosted Windows cross-configure (llvm-mingw or MinGW) |
| `scripts/ci/diagnostics.sh` | Compiler/linker/cache/disk diagnostics |
| `scripts/ci/windows-preflight.sh` | Windows checks that can run on Linux |

## Caches

Persistent across runs by design; never deleted by the scripts:

- `CCACHE_DIR` (default `~/.cache/ccache`): compiler cache shared with CI keys.
- `build/`: CMake + Ninja incremental state.
- `build/core/kyty/thinlto-cache`: ThinLTO backend cache.
- `core/kyty/pgo/`: LLVM PGO profiles.
- Toolchain downloads stay outside the repo.

Use `build-relinker/` for `ANYPS5_RELINKER_ONLY` builds so the flags never
clash with the full build directory.

## Docker and act

Docker is optional. A reproducible native environment (Fedora 45 here: GCC 16,
Clang 23, lld, pinned llvm-mingw) is sufficient and is the primary local path.
`setup.sh` installs the Ubuntu set with `apt` or the Fedora set with `dnf`.

```sh
# Reproduce the CI image locally (same apt set as the workflow)
docker build -f Dockerfile.ci -t anykyty-ci .
docker compose -f compose.ci.yml run --rm linux-ci ./scripts/ci/local-ci.sh preflight
```

`act` is supported where compatible (`act workflow_dispatch -W
.github/workflows/manual-linux.yml`), but Linux selects the local Docker path
above and Windows cannot be emulated: `windows-latest` steps that compile with
MinGW or run `.exe` tests must run on a real Windows runner. The
`windows-preflight.sh` script states exactly which checks ran locally and which
did not.

## Windows

```sh
./scripts/ci/windows-preflight.sh
```

This validates YAML, reports cross-toolchain availability and checks the AGC
link-ordering and ICU IPO rules. It does not compile Windows binaries and never
claims Windows correctness. The real Windows build is
`manual-windows.yml` with `dry_run: false` on a `windows-latest` runner.

## Windows cross-compilation (Linux host, experimental)

Two pinned paths, both validated on the isolated `pkgstream` component:

```sh
# Path B (preferred): pinned llvm-mingw UCRT (LLVM 23.1.7)
./scripts/ci/configure-windows.sh --toolchain llvm-mingw --build-dir build-win-cross

# Path A (baseline): distribution MinGW-w64 GCC
./scripts/ci/configure-windows.sh --toolchain mingw --build-dir build-win-cross
```

Toolchain files live in `cmake/toolchains/`. Known limitation: build-time
executables such as `nid_patcher` are built with the target compiler, so a
full cross build cannot run its own patching steps on Linux — isolated
components first, host/target tool separation in Phase 2.

## Presets

`CMakePresets.json` provides `linux-release`, `linux-relinker` and
`linux-tests` configure presets with the same compilers, launchers, `MARCH`
(`x86-64-v3`) and `MTUNE` (`generic`) as CI.
