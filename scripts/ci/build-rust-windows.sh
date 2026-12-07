#!/usr/bin/env bash
# Build the Rust Windows quickstart executable on Ubuntu.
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

mkdir -p "$OUT_DIR"
cargo build --release --locked --target x86_64-pc-windows-gnu \
  --manifest-path "$ROOT_DIR/rust/anykyty/Cargo.toml"
cp "$ROOT_DIR/rust/anykyty/target/x86_64-pc-windows-gnu/release/anykyty.exe" "$OUT_DIR/AnyKyty.exe"
cp "$ROOT_DIR/rust/anykyty/target/x86_64-pc-windows-gnu/release/AnyKytyCheck.exe" "$OUT_DIR/AnyKytyCheck.exe"
echo "built $OUT_DIR/AnyKyty.exe and $OUT_DIR/AnyKytyCheck.exe"
