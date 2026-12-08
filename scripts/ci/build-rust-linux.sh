#!/usr/bin/env bash
# Build the shared Rust launcher helper for Linux.
set -euo pipefail
ROOT_DIR=$(cd "$(dirname "$0")/../.." && pwd -P)
OUT_DIR=${OUT_DIR:-"$ROOT_DIR/build-rust"}
export PATH="$HOME/.cargo/bin:$PATH"
if ! command -v cargo >/dev/null 2>&1; then
    echo "cargo was not found." >&2
    exit 2
fi
mkdir -p "$OUT_DIR"
# Keep the developer's home, cargo cache and checkout path out of the shipped
# binary so release strings stay generic.
REMAP="--remap-path-prefix=${CARGO_HOME:-$HOME/.cargo}=/build/cargo"
REMAP="$REMAP --remap-path-prefix=$ROOT_DIR=/build/src"
REMAP="$REMAP --remap-path-prefix=$HOME=/build"
export RUSTFLAGS="${RUSTFLAGS:-} $REMAP"
cargo build --release --locked --manifest-path "$ROOT_DIR/rust/anykyty-core/Cargo.toml"
cp "$ROOT_DIR/rust/anykyty-core/target/release/anykyty-tool" "$OUT_DIR/anykyty-tool"
chmod 755 "$OUT_DIR/anykyty-tool"
echo "built $OUT_DIR/anykyty-tool"
