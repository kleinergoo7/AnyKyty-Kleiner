#!/usr/bin/env bash
# Install the Linux CI dependencies.
# Same package set as .github/workflows/manual-linux.yml.
set -euo pipefail
sudo apt-get update
sudo apt-get install -y --no-install-recommends \
  gcc-14 g++-14 cmake ninja-build pkg-config ccache ca-certificates \
  git python3 python3-tk \
  libx11-dev libxext-dev libxrandr-dev libxkbcommon-dev libwayland-dev \
  libegl-dev libdecor-0-dev libxcursor-dev libxi-dev libxfixes-dev \
  libxinerama-dev libxss-dev libxxf86vm-dev libudev-dev libdrm-dev libgbm-dev \
  libasound2-dev libpulse-dev libpipewire-0.3-dev \
  libvulkan1 libvulkan-dev
ccache --version | head -1
