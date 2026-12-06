#!/usr/bin/env bash
# Install the Linux CI dependencies.
# Ubuntu set from .github/workflows/manual-linux.yml; Fedora set otherwise.
set -euo pipefail
if command -v apt-get >/dev/null 2>&1; then
sudo apt-get update
sudo apt-get install -y --no-install-recommends \
  gcc-14 g++-14 cmake ninja-build pkg-config ccache ca-certificates \
  git python3 python3-tk \
  libx11-dev libxext-dev libxrandr-dev libxkbcommon-dev libwayland-dev \
  libegl-dev libdecor-0-dev libxcursor-dev libxi-dev libxfixes-dev \
  libxinerama-dev libxss-dev libxxf86vm-dev libudev-dev libdrm-dev libgbm-dev \
  libasound2-dev libpulse-dev libpipewire-0.3-dev \
  libvulkan1 libvulkan-dev
elif command -v dnf >/dev/null 2>&1; then
sudo dnf install -y gcc gcc-c++ cmake ninja-build pkgconf-pkg-config ccache ca-certificates \
  git python3 python3-tkinter \
  libX11-devel libXext-devel libXrandr-devel libxkbcommon-devel wayland-devel \
  mesa-libEGL-devel libdecor-devel libXcursor-devel libXi-devel libXfixes-devel \
  libXinerama-devel libXScrnSaver-devel libXxf86vm-devel libudev-devel libdrm-devel mesa-libgbm-devel \
  alsa-lib-devel pulseaudio-libs-devel pipewire-devel \
  vulkan-loader vulkan-headers clang llvm lld glibc-static libstdc++-static
else
  echo "unsupported package manager (need apt or dnf)" >&2; exit 2
fi
ccache --version | head -1
