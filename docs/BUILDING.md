# Building AnyKyty v0.1.0

AnyKyty is built with CMake and Ninja. The Kyty graphics core is compiled by
Clang in a sub-project against the same libstdc++ as the rest of AnyPS5; the
rest is compiled by GCC on Linux and by MinGW-w64 GCC on Windows. There is one
GPU driver and no option to choose another.

The source base for this preview is the final `release/v0.1.0` head,
`0131a76014adbae567d84d4c92162fa04c993253`. Build output is not shipped as
part of the documentation set.

## Host requirements

- **x86-64** host. Converted titles run natively and need the PS5's Zen 2-era
  CPU extensions (AVX2, FMA, F16C, BMI1, BMI2, LZCNT, MOVBE) unless the title is
  converted for a lower baseline with the relinker's `--to-intel`/`--to-avx`
  options. See [COMPATIBILITY.md](COMPATIBILITY.md#cpu).
- **A host instruction-set target.** The effective default for the Kyty core
  and shim is `x86-64-v3` (AVX2). Packagers who need older x86-64 hosts can
  configure `-DANYPS5_MARCH=x86-64-v2`. This changes the host build baseline,
  not the guest title's requirements; see
  [Instruction-set target](#instruction-set-target-anyps5_march).
- **Linux** (main target) or **Windows** (builds and runs; less tested).
- **CMake 3.22.1 or newer** for the full build with bundled dependencies
  (3.24+ on macOS for the relinker-only build; `CMakeLists.txt` declares 3.20,
  but the bundled dependency projects and test scripts need the newer
  features).
- **Ninja** and a **C++20** compiler.
- **GCC 14** (Linux) or **MinGW-w64 GCC 15.2** (Windows) for AnyPS5, and
  **Clang/LLVM 21** (`clang`, `clang++`, `ld.lld`, `llvm-profdata`) for the
  Kyty core. The LLVM major version must be on `PATH`; a mismatched
  `llvm-profdata` breaks the profile-guided build.
- **Git** with submodule support. The full build needs
  `git submodule update --init --recursive`.
- **Python 3.9+** for some relinker tests; **Python 3.11+** for the patch
  advisor and catalog tests (`tomllib`).
- **Python 3 + Tkinter for the launcher.** Install `python3-tk` on
  Debian/Ubuntu, `python3-tkinter` on Fedora, `tk` on Arch, or `python3-tk` on
  openSUSE. The launcher is a Tk application and will not start without it.

The reference build machine is one configuration, not a requirement. Any
x86-64 Linux distribution with a current toolchain and Vulkan development files
should be able to build the source.

## Packages by distribution

Package names move between releases. The lists below are starting points; use
your distribution's search when a name is missing. The important pieces are:
X11/Xext/Xrandr, Wayland + xkbcommon + EGL + libdecor, SDL's audio backends,
Vulkan loader/headers, udev, DRM/GBM, and LLVM 21.

### Fedora

```sh
sudo dnf install -y git cmake ninja-build gcc gcc-c++ pkgconf-pkg-config \
  glibc-static libstdc++-static \
  libX11-devel libXext-devel libXrandr-devel libxkbcommon-devel wayland-devel \
  mesa-libEGL-devel libdecor-devel libXcursor-devel libXi-devel libXfixes-devel \
  libXinerama-devel libXScrnSaver-devel libXxf86vm-devel systemd-devel \
  libdrm-devel mesa-libgbm-devel alsa-lib-devel pulseaudio-libs-devel \
  pipewire-devel vulkan-loader-devel vulkan-tools mesa-vulkan-drivers \
  clang lld llvm ccache python3-tkinter
```

Fedora releases that do not yet package LLVM 21 need LLVM 21 from a trusted
upstream repository (for example the LLVM project's packages) or a COPR you
trust. Put its `bin` directory first on `PATH`.

If CMake reports `Could NOT find Threads`, install `glibc-static` and
`libstdc++-static` as shown above and re-run configuration: the project enables
static executable linking and FFmpeg's thread check needs those libraries.

### Debian / Ubuntu

```sh
sudo apt-get install -y git cmake ninja-build pkg-config ccache \
  gcc-14 g++-14 \
  libx11-dev libxext-dev libxrandr-dev libxkbcommon-dev libwayland-dev \
  libegl-dev libdecor-0-dev libxcursor-dev libxi-dev libxfixes-dev \
  libxinerama-dev libxss-dev libxxf86vm-dev libudev-dev libdrm-dev libgbm-dev \
  libasound2-dev libpulse-dev libpipewire-0.3-dev \
  libvulkan1 libvulkan-dev mesa-vulkan-drivers \
  clang-21 lld-21 llvm-21 python3-tk
```

On Ubuntu 24.04 the CI installs LLVM 21 from `apt.llvm.org` and puts
`/usr/lib/llvm-21/bin` on `PATH`. Keep `clang`, `clang++` and `ld.lld` from the
same major version.

### Arch Linux

```sh
sudo pacman -S --needed git cmake ninja base-devel ccache \
  clang lld llvm \
  libx11 libxext libxrandr libxkbcommon wayland mesa libdecor \
  libxcursor libxi libxfixes libxinerama libxss libxxf86vm systemd-libs \
  libdrm alsa-lib libpulse pipewire \
  vulkan-icd-loader vulkan-headers mesa-vulkan-drivers tk
```

### openSUSE Tumbleweed / Leap

```sh
sudo zypper install -y git cmake ninja gcc gcc-c++ pkg-config ccache \
  libX11-devel libXext-devel libXrandr-devel libxkbcommon-devel wayland-devel \
  Mesa-libEGL-devel libdecor-devel libXcursor-devel libXi-devel \
  libXfixes-devel libXinerama-devel libXss-devel libXxf86vm-devel \
  libudev-devel libdrm-devel Mesa-libgbm-devel alsa-devel pulseaudio-devel \
  pipewire-devel vulkan-devel vulkan-tools Mesa-vulkan-drivers \
  clang lld llvm python3-tk
```

Package names such as `clang21`/`llvm21` may be versioned. Install LLVM 21 if
the unversioned package is older.

### Windows

Use WinLibs GCC 15.2.0 (UCRT, POSIX threads) and LLVM 21.1.x for
`x86_64-w64-windows-gnu`, plus Git for Windows with Bash, Python 3, CMake and
Ninja. Put the WinLibs and LLVM `bin` directories first on `PATH`. The Kyty core
uses the headers and libstdc++ of that GCC; `ANYPS5_KYTY_SYSROOT` defaults to
the directory above the `bin` of `g++`. ThinLTO and Kyty's pipeline helper
processes are off on Windows. The toolchain runtime DLLs
(`libgcc_s_seh-1.dll`, `libstdc++-6.dll`, `libwinpthread-1.dll`) must sit beside
the patched libraries for a self-built runtime.

## Clone and configure

```sh
git clone --recurse-submodules <repository-url> AnyKyty
cd AnyKyty
git checkout 0131a76014adbae567d84d4c92162fa04c993253   # final v0.1.0 release head
```

If you cloned without submodules:

```sh
git submodule update --init --recursive
```

Configure a Release build:

```sh
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DCMAKE_C_COMPILER=gcc-14 \
  -DCMAKE_CXX_COMPILER=g++-14 \
  -DANYPS5_KYTY_JOBS="$(nproc)"
```

Adjust the compiler names for your distribution (`gcc`/`g++` when GCC 14 is the
default). `-DANYPS5_KYTY_JOBS` bounds the Kyty core's parallel compile jobs.
`-DANYPS5_KYTY_THIN_LTO=OFF` speeds up iteration but changes the optimized
build; keep the default for a release-like build.

Build the runtime pieces:

```sh
cmake --build build --target kyty_gpu libs relinker --parallel "$(nproc)"
```

The `libs` target is separate on purpose: with `BUILD_TESTING=OFF`, the default
build does not produce the patched `.prx` libraries. Titles load them from
`build/core/libs/libs`. After changing a library, rebuild `libs` (or the
single `libs_<name>` target), or you will test the previous binaries.

The relinker is `build/core/relinker/relinker`; the system libraries are under
`build/core/libs/libs`.

## Instruction-set target (ANYPS5_MARCH)

`ANYPS5_MARCH` selects the `-march` value for the project's C and C++ targets,
including the Kyty core and the AGC shim. The effective default is
`x86-64-v3` (the PS5-era AVX2 baseline). Packagers who need a binary that runs
on older x86-64 hosts can build for the v2 baseline:

```sh
cmake -S . -B build-v2 -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DCMAKE_C_COMPILER=gcc-14 \
  -DCMAKE_CXX_COMPILER=g++-14 \
  -DANYPS5_MARCH=x86-64-v2
cmake --build build-v2 --target kyty_gpu libs relinker --parallel "$(nproc)"
```

- `x86-64-v2` is the lower target documented for older x86-64 hosts. It is a
  build baseline, not a promise that a particular title runs: converted guest
  code still needs the PS5 CPU extensions unless the title itself was converted
  for a lower baseline. A v2 host build on a CPU without AVX2 does not make an
  AVX2-using guest title run.
- **Empty is not the same as baseline.** `ANYPS5_MARCH` defaults to empty at the
  top level. With an empty value, non-Kyty targets follow the compiler's default
  `-march` (which can be v3 or newer on a modern GCC), while the Kyty core and
  shim still build with `x86-64-v3`. For a known portable baseline, pass
  `-DANYPS5_MARCH=x86-64-v2` explicitly.
- Targets below v2 are not a validated release configuration.
- `ANYPS5_MARCH` requires GCC at configure time; the project stops with a
  configuration error when a non-GNU C++ compiler is selected together with it.
  The supported paths are Linux GCC and Windows MinGW GCC; Clang is not a
  supported compiler for this option.
- Changing the target requires a fresh configure and rebuild. It is a
  build-time option; the runtime does not select an instruction-set variant.

The relinker-only build accepts the same option for the conversion tool.

## Package streaming library (libpkgstream.so on Linux, libpkgstream.dll on Windows)

Direct FPKG streaming is built entirely from source in this repository.

- **Sources:** the vendored package-reader code under
  `core/kyty/common/pkg/**` — the GPL-2.0-only KytyPS5 `src/common/pkg/**`
  import plus `core/kyty/common/archiveReader.*` — together with the in-tree
  shim `core/libs/prx/libc/src/pkgstream.cpp`. The standalone project file is
  `pkgstream/CMakeLists.txt`.
- **CMake target:** `libpkgstream` (output `libpkgstream.so` on Linux, `libpkgstream.dll` on Windows; same C ABI).
- **Runtime ABI:** `pkg_stream_open`, `pkg_stream_lookup`, `pkg_stream_read`,
  `pkg_stream_list`, `pkg_stream_name_matches`.
- **Release packaging:** a release archive may include the built
  `libpkgstream.so` on Linux or `libpkgstream.dll` on Windows. The git repository stays source-only; do not commit the
  built binary or a game-derived cache.

### Build it

The library has its own CPU-only CMake project. It does not start a title,
configure Vulkan or run a GPU workload:

```sh
# Linux
cmake -S pkgstream -B build-pkgstream -G Ninja
cmake --build build-pkgstream -j2

# Windows (MinGW shown; MSVC is also supported)
cmake -S pkgstream -B build-pkgstream -G Ninja -DCMAKE_CXX_COMPILER=g++
cmake --build build-pkgstream -j2
```

The output is `build-pkgstream/libpkgstream.so` on Linux or
`build-pkgstream/libpkgstream.dll` on Windows. Put it in the runtime layout,
or point `ANYPS5_PKGSTREAM` at it. The launcher locates the installed library;
the exact path can also be set in its advanced settings. The build also produces
the CPU-only `pkgstream_cpu_test`.

**Platform:** direct FPKG streaming through the in-tree `libpkgstream` is
built on both Linux (`libpkgstream.so`) and Windows (`libpkgstream.dll`) with
the same C ABI. Linux links `dl`/`pthread`; Windows needs no extra system
libraries. Build with GCC/Clang on Linux or MinGW/MSVC on Windows.

**Reproducibility:** the documented Linux build used **GCC 16.2.1**. The
library is reproducible only with the documented compiler/toolchain; a different compiler
produces different bytes. In particular, CI `g++-14` may differ from the
documented GCC 16.2.1 build. Record `g++ --version`, CMake and Ninja versions
with any hash you publish, and do not treat a hash from another toolchain as the
same artifact.

Direct streaming is opened only when `ANYPS5_PKG` names a package. At run time
the loader uses the path in `ANYPS5_PKGSTREAM` if set; otherwise it searches
for `libpkgstream.so` on Linux (through `LD_LIBRARY_PATH`, RUNPATH or the system
loader configuration) or `libpkgstream.dll` on Windows (the runtime directory
and `PATH`).

### Provenance and licence

The vendored package-reader code derives from KytyPS5 under GPL-2.0-only,
including the SharpEmu GPL-2.0-only attribution for the container parsing. It
carries the original Kyty MIT notice and the kraken provenance recorded with the
import; the Kraken decoder is independently written and contains no GPL-3.0
code. The in-tree licence and provenance summary is
`core/kyty/common/pkg/README-LICENSE.md`; keep it, the licence headers and
`THIRD_PARTY_NOTICES.md` with the sources and with any built library you
redistribute. AnyKyty itself remains GPL-2.0. See
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the publication-blocking
SPIRV-Tools and submodule-notice issues; v0.1.0 is not legally cleared.

### Streaming, not extraction

Direct streaming reads package blocks on demand through the decoded-block
cache; a full extraction is **not required**. A prepared `app0/` tree or
`app0.zar` remains an alternative for runtimes that do not load the library.

### Older prebuilt copies

A libpkgstream library built before the in-tree shim's exception hardening may
abort on a failed package open instead of returning a clean error. Build the
current `libpkgstream` target rather than reusing an old prebuilt copy. A build
from current source is the supported path.

## Relinker-only build

The relinker can be built without submodules, Vulkan, SDL, FFmpeg, FreeType or
the shader recompiler. This is the fastest way to work on conversion and runs on
Linux, Windows and macOS:

```sh
cmake -S . -B build-relinker -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DANYPS5_RELINKER_ONLY=ON \
  -DBUILD_TESTING=ON
cmake --build build-relinker --parallel
ctest --test-dir build-relinker --output-on-failure
```

This mode produces a host-format executable for the selected output
(`--windows`, `--macos`, default Linux), but not the system libraries a
converted title needs.

## Tests

The test suite has three broad groups:

1. **CPU-only host and relinker tests.** These run without a GPU. Configure
   with `-DBUILD_TESTING=ON` and run the relevant ctest labels/targets.
2. **Guest/system-library tests.** Many are CPU-only; some need a real Vulkan
   device or a display.
3. **GPU-backed tests.** These need a working Vulkan device and are not part of
   a CPU-only CI run.

For a CPU-only check, configure with testing enabled and select host/relinker
tests explicitly rather than running the whole suite and treating GPU skips or
device-dependent failures as product regressions:

```sh
cmake -S . -B build-test -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=ON \
  -DCMAKE_C_COMPILER=gcc-14 \
  -DCMAKE_CXX_COMPILER=g++-14
cmake --build build-test --target relinker --parallel "$(nproc)"
ctest --test-dir build-test -R 'relinker|input_magic|patch' --output-on-failure
```

The shim tests are built as separate targets. On a machine with a GPU, the
project's CI command is:

```sh
mapfile -t tests < <(ninja -C build -t targets all \
  | grep -oE '^(kyty_shim_[A-Za-z0-9_]+_tests|guest_gpu_fault_tests|guest_host_write_filter_tests|agc_kyty_shaders_tests|guest_clock_pause_tests):' \
  | tr -d ':' | sort -u)
cmake --build build --target "${tests[@]}" --parallel "$(nproc)"
sudo sysctl -w vm.unprivileged_userfaultfd=1 vm.max_map_count=2147483642
ctest --test-dir build -R '^(kyty_shim_.*|guest_gpu_fault|guest_host_write_filter|agc_kyty_shaders|guest_clock_pause(_scaled)?)$' \
  --output-on-failure --timeout 300
```

Do not run the GPU-backed subset in an environment where GPU work is not
permitted. A skipped GPU test is not a pass; record it as skipped.

Known test caveats for this preview are listed in
[STATUS.md](STATUS.md#evidence-recorded-for-this-preparation) and [KNOWN_ISSUES.md](KNOWN_ISSUES.md).

## Useful CMake switches

| Switch | Default | Effect |
|---|---|---|
| `-DBUILD_TESTING=ON` | `OFF` | Build and register tests. |
| `-DANYPS5_MARCH=<target>` | empty; effective `x86-64-v3` for Kyty/shim | `-march` for project C/C++ targets. Use `x86-64-v2` for older x86-64 hosts; see the caveat above. Requires GCC. |
| `-DANYPS5_RELINKER_ONLY=ON` | `OFF` | Build only the relinker and its tests, without third-party dependencies. |
| `-DANYPS5_KYTY_THIN_LTO=OFF` | on | Disable ThinLTO and the pre-link of the Kyty core; faster iteration. |
| `-DANYPS5_KYTY_JOBS=<n>` | automatic | Parallel compile jobs for the Kyty core. |
| `-DANYPS5_KYTY_PGO=` | on | Build the Kyty core without the checked-in PGO profile. |
| `-DANYPS5_ENABLE_SPIRV_TOOLS=ON` | `OFF` | Enable SPIR-V validation and optimization. |
| `-DANYPS5_ENABLE_ASAN=ON` | `OFF` | AddressSanitizer build (Linux). |
| `-DANYPS5_ENABLE_TSAN=ON` | `OFF` | ThreadSanitizer build (Linux; cannot combine with ASan). |
| `-DANYPS5_USE_SYSTEM_DEPS=ON` | `OFF` | Use system SDL2, FreeType, Vulkan/SPIR-V headers, glslang and SPIRV-Tools instead of the submodules. |
| `-DAPS5_ENABLE_TIMING_LOG=ON` | `OFF` | Compile frame timing logging. |
| `-DAPS5_ENABLE_TRACY=ON` | `OFF` | Build the Tracy profiler client into the AGC driver. |

The full list and their exact meanings are in the source tree's
`docs/dev/BUILD.md`.

## Install and removal

A build tree is not an installation. For a non-destructive staging layout:

```sh
STAGE="$HOME/.local/opt/AnyKyty-0.1.0"
mkdir -p "$STAGE"
cp build/core/relinker/relinker "$STAGE/"
cp -r build/core/libs/libs "$STAGE/libs"
```

Keep the converted title's `libs/` pointing at that copy (or copy the `.prx`
files beside the title). The launcher and packaging step, when present, handle
this automatically. Do not install the `.prx` files into `/usr/lib` or
`/usr/local/lib`; they are loaded from the runtime layout, and system-wide
copies can conflict with other software.

To remove a source build, delete the staging directory and the build directory.
To remove a packaged install, delete the extracted application directory. User
configuration, caches, saves and logs are separate; remove them only if you
want to discard that data. See
[QUICKSTART.md](QUICKSTART.md#2-install-without-disturbing-the-system).

## Troubleshooting the build

- `Could NOT find Threads` on Fedora: install `glibc-static` and
  `libstdc++-static`.
- `ld.lld: unknown file type` from the runtime libraries on Windows: use the
  default GNU linker for those; LLD cannot replace it there.
- Bundled dependency download fails on Windows (status 60): set
  `SSL_CERT_FILE` to a CA bundle, for example the one shipped with Git for
  Windows.
- A build directory with stale generator state: configure a fresh directory.
  CMake stores absolute paths; moving a build tree does not relocate it.
- A title behaves as if a library change had no effect: rebuild `libs`, not just
  the default target.
- LLVM tool not found or wrong `llvm-profdata`: put the same LLVM 21 `bin`
  directory first on `PATH`.
- `ANYPS5_MARCH`, `ANYPS5_LTO` or `ANYPS5_PGO` with a non-GNU C++ compiler:
  these options require GCC. Select a GCC toolchain or leave the option empty.
- A build that runs on the build machine but dies with an illegal instruction
  elsewhere: it may have been built for a higher ISA than the target host.
  Rebuild with an explicit lower `ANYPS5_MARCH` (for example `x86-64-v2`) and
  confirm the guest title's own CPU requirements separately.

Runtime failures after a successful build are covered in
[TROUBLESHOOTING.md](TROUBLESHOOTING.md).
