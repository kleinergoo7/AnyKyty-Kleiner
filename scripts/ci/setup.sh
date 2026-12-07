#!/usr/bin/env bash
# Install the Linux CI dependencies.
# Ubuntu set from .github/workflows/manual-linux.yml; Fedora set otherwise.
set -euo pipefail
if command -v apt-get >/dev/null 2>&1; then
sudo apt-get update
sudo apt-get install -y --no-install-recommends \
  gcc-14 g++-14 cmake ninja-build pkg-config ccache ca-certificates \
  git python3 python3-tk python3-yaml zip unzip gcc-mingw-w64-x86-64 g++-mingw-w64-x86-64 binutils-mingw-w64-x86-64 clang lld \
  libx11-dev libxext-dev libxrandr-dev libxkbcommon-dev libwayland-dev \
  libegl-dev libdecor-0-dev libxcursor-dev libxi-dev libxfixes-dev \
  libxinerama-dev libxss-dev libxxf86vm-dev libudev-dev libdrm-dev libgbm-dev \
  libasound2-dev libpulse-dev libpipewire-0.3-dev \
  libvulkan1 libvulkan-dev
elif command -v dnf >/dev/null 2>&1; then
sudo dnf install -y gcc gcc-c++ cmake ninja-build pkgconf-pkg-config ccache ca-certificates \
  git python3 python3-tkinter python3-pyyaml zip unzip mingw64-gcc mingw64-binutils \
  libX11-devel libXext-devel libXrandr-devel libxkbcommon-devel wayland-devel \
  mesa-libEGL-devel libdecor-devel libXcursor-devel libXi-devel libXfixes-devel \
  libXinerama-devel libXScrnSaver-devel libXxf86vm-devel libudev-devel libdrm-devel mesa-libgbm-devel \
  alsa-lib-devel pulseaudio-libs-devel pipewire-devel \
  vulkan-loader vulkan-headers clang llvm lld glibc-static libstdc++-static
else
  echo "unsupported package manager (need apt or dnf)" >&2; exit 2
fi
ccache --version | head -1
if ! command -v cargo >/dev/null 2>&1; then
  echo "installing Rust for the Windows GNU cross build"
  curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --profile minimal --default-toolchain stable --target x86_64-pc-windows-gnu
fi
if [ -f "$HOME/.cargo/env" ]; then . "$HOME/.cargo/env"; fi
rustc --version
cargo --version
if command -v rustup >/dev/null 2>&1; then
  rustup target list --installed | grep -qx x86_64-pc-windows-gnu || rustup target add x86_64-pc-windows-gnu
else
  echo "rustup was not found; install the x86_64-pc-windows-gnu target for your Rust toolchain" >&2
fi
