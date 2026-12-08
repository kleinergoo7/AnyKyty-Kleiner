#!/usr/bin/env bash
# Local CI orchestrator. Runs the same steps as GitHub Actions.
# Usage:
#   local-ci.sh preflight            # syntax + configure + ninja dry-run only
#   local-ci.sh build                # full local Linux build
#   local-ci.sh incremental          # rebuild changed targets only
#   local-ci.sh --target T           # build one target
#   local-ci.sh tests                # launcher + pkgstream + CPU tests
#   local-ci.sh package              # package + validate artifacts
#   local-ci.sh rust-windows         # cross-build the Rust AnyKyty executables on Ubuntu
#   local-ci.sh rust-linux           # build the shared Rust helper for Linux
#   local-ci.sh package-windows      # assemble the no-Python Windows quickstart
#   local-ci.sh winelib              # build/test Windows pkgstream code as winelib
#   local-ci.sh winelib-loading      # winelib ELF loading-screen target
set -euo pipefail
cd "$(dirname "$0")/../.."
MODE="${1:---help}"
case "$MODE" in
  preflight)
    python3 -c 'import yaml; [yaml.safe_load(open(p)) for p in [".github/workflows/manual-linux.yml", ".github/workflows/manual-windows.yml", ".github/workflows/manual-linux-tests.yml", ".github/workflows/manual-windows-tests.yml"]]; print("workflows: YAML OK")'
    bash -n scripts/ci/setup.sh && bash -n scripts/ci/configure.sh && bash -n scripts/ci/build.sh && bash -n scripts/ci/test.sh && bash -n scripts/ci/package.sh && bash -n scripts/ci/validate-artifacts.sh && bash -n scripts/ci/build-rust-windows.sh && bash -n scripts/ci/build-rust-linux.sh && bash -n scripts/ci/package-windows.sh && bash -n scripts/ci/winelib.sh && bash -n scripts/ci/winelib-loading.sh && echo "scripts: bash -n OK"
    python3 -m py_compile tools/package_release.py && echo "package_release.py: compile OK"
    ./scripts/ci/configure.sh --mode full --march x86-64-v3 --optimize true --testing OFF
    cmake --build build --target kyty_gpu-configure
    ninja -C build/core/kyty -n kyty_gpu_bundle > kyty-plan.log && tail -5 kyty-plan.log
    ninja -C build -n kyty_gpu libs relinker > build-plan.log && tail -5 build-plan.log
    echo "preflight OK"
    ;;
  build)
    ./scripts/ci/configure.sh --mode full --march x86-64-v3 --optimize true --testing OFF
    ./scripts/ci/build.sh --mode full
    PKG_CXX=${CXX:-$(command -v g++-14 || command -v g++)}
    PKG_LAUNCHER=()
    if command -v ccache >/dev/null 2>&1; then PKG_LAUNCHER=(-DCMAKE_CXX_COMPILER_LAUNCHER=ccache); fi
    cmake -S pkgstream -B build/pkgstream -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER="$PKG_CXX" -DANYPS5_MARCH=x86-64-v3 -DANYPS5_MTUNE=generic "${PKG_LAUNCHER[@]}"
    cmake --build build/pkgstream --target libpkgstream pkgstream_cpu_test --parallel "$(nproc)"
    ./build/pkgstream/pkgstream_cpu_test
    ;;
  incremental)
    cmake --build build --parallel "$(nproc)"
    ;;
  --target)
    cmake --build build --target "$2" --parallel "$(nproc)"
    ;;
  tests)
    ./scripts/ci/test.sh --all
    ;;
  package)
    ./scripts/ci/package.sh
    ./scripts/ci/validate-artifacts.sh
    ;;
  rust-windows)
    ./scripts/ci/build-rust-windows.sh
    ;;
  rust-linux)
    ./scripts/ci/build-rust-linux.sh
    ;;
  package-windows)
    ./scripts/ci/package-windows.sh
    ;;
  winelib)
    ./scripts/ci/winelib.sh
    ;;
  winelib-loading)
    ./scripts/ci/winelib-loading.sh
    ;;
  *)
    echo "usage: local-ci.sh {preflight|build|incremental|--target T|tests|package|rust-windows|rust-linux|package-windows|winelib|winelib-loading}" >&2
    exit 2
    ;;
esac
