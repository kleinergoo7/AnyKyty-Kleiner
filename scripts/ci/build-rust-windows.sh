#!/usr/bin/env bash
# Build the Rust Windows quickstart executables on Ubuntu.
# The end user does not need Rust; only the build machine does.
set -euo pipefail
ROOT_DIR=$(cd "$(dirname "$0")/../.." && pwd -P)
OUT_DIR=${OUT_DIR:-"$ROOT_DIR/build-rust"}
export PATH="$HOME/.cargo/bin:$PATH"

if ! command -v cargo >/dev/null 2>&1; then
  echo "cargo was not found. Install Rust and the Windows GNU target:" >&2
  echo "  curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --profile minimal --default-toolchain stable --target x86_64-pc-windows-gnu" >&2
  exit 2
fi
if ! command -v rustup >/dev/null 2>&1; then
  echo "rustup was not found; install the x86_64-pc-windows-gnu target for your Rust toolchain" >&2
  exit 2
fi
if ! rustup target list --installed 2>/dev/null | grep -qx x86_64-pc-windows-gnu; then
  echo "installing the Rust x86_64-pc-windows-gnu target" >&2
  rustup target add x86_64-pc-windows-gnu
fi

CC=${CC_x86_64_pc_windows_gnu:-$(command -v x86_64-w64-mingw32-gcc || true)}
AR=${AR_x86_64_pc_windows_gnu:-$(command -v x86_64-w64-mingw32-ar || true)}
if [ -z "$CC" ] || [ -z "$AR" ]; then
  echo "the MinGW-w64 target compiler was not found (x86_64-w64-mingw32-gcc/ar)" >&2
  exit 2
fi
export CC_x86_64_pc_windows_gnu="$CC"
export AR_x86_64_pc_windows_gnu="$AR"
export CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER="${CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER:-$CC}"
# Keep the developer's home, cargo cache and checkout path out of the shipped binaries.
REMAP="--remap-path-prefix=${CARGO_HOME:-$HOME/.cargo}=/build/cargo"
REMAP="$REMAP --remap-path-prefix=$ROOT_DIR=/build/src"
REMAP="$REMAP --remap-path-prefix=$HOME=/build"
export RUSTFLAGS="${RUSTFLAGS:-} $REMAP"

mkdir -p "$OUT_DIR"
cd "$ROOT_DIR/rust/anykyty"
cargo build --release --locked --target x86_64-pc-windows-gnu
for spec in "anykyty:AnyKyty" "AnyKytyCheck:AnyKytyCheck"; do
  src=${spec%%:*}
  dst=${spec##*:}
  if [ ! -f "target/x86_64-pc-windows-gnu/release/$src.exe" ]; then
    echo "the Rust build did not produce $src.exe" >&2
    exit 2
  fi
  cp "target/x86_64-pc-windows-gnu/release/$src.exe" "$OUT_DIR/$dst.exe"
done
echo "built $OUT_DIR/AnyKyty.exe and $OUT_DIR/AnyKytyCheck.exe"
