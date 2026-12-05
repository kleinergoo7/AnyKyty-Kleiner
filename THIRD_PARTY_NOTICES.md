# Third-party notices

AnyKyty is distributed under GPL-2.0 (see `LICENSE`). It contains or depends
on the third-party components listed below. Each component keeps its own
licence and copyright; the upstream licence text governs. Nothing in this
notice relicenses a third-party component.

## Vendored source

| Component | Path | Licence |
|---|---|---|
| AMD FidelityFX Super Resolution 1 | `3rdparty/FidelityFX-FSR/` | MIT, see `3rdparty/FidelityFX-FSR/license.txt` |
| AMD FidelityFX API headers | `3rdparty/ffx-api/` | MIT, see `3rdparty/ffx-api/LICENSE.txt` |

## Kyty graphics core

`core/kyty/` derives from [KytyPS5](https://github.com/KytyPS5/KytyPS5) and is
distributed under GPL-2.0; see `core/kyty/LICENSE`. The original Kyty code by
InoriRus was published under the MIT licence and is reproduced in
`core/kyty/LICENSES/Kyty-MIT.txt`. Two files carry their own notices, kept
verbatim at the top of the file:

| File | Notice |
|---|---|
| `core/kyty/common/alignment.h` | 2014 Jannik Vogel, CC0-1.0 |
| `core/kyty/graphics/host_gpu/shaders/fault_buffer_process.comp` | 2024 shadPS4 Emulator Project, GPL-2.0-or-later |

## Submodules

The following components are fetched as git submodules under `3rdparty/`.
They are not vendored in this repository's history; `git submodule update
--init --recursive` fetches each from its upstream repository. Each keeps the
licence stated by its upstream project.

| Path | Upstream | Licence |
|---|---|---|
| `	3rdparty/jxrlib` | <	https://github.com/4creators/jxrlib.git> | See upstream |
| `	3rdparty/libfvad` | <	https://github.com/dpirch/libfvad.git> | See upstream |
| `	3rdparty/SDL2` | <	https://github.com/libsdl-org/SDL.git> | See upstream |
| `	3rdparty/libressl-openbsd` | <	https://github.com/libressl/openbsd.git> | See upstream |
| `	3rdparty/Vulkan-Headers` | <	https://github.com/KhronosGroup/Vulkan-Headers.git> | See upstream |
| `	3rdparty/SPIRV-Headers` | <	https://github.com/KhronosGroup/SPIRV-Headers.git> | See upstream |
| `	3rdparty/SPIRV-Tools` | <	https://github.com/KhronosGroup/SPIRV-Tools.git> | See upstream |
| `	3rdparty/glslang` | <	https://github.com/KhronosGroup/glslang.git> | See upstream |
| `	3rdparty/VulkanMemoryAllocator` | <	https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git> | See upstream |
| `	3rdparty/LibAtrac9` | <	https://github.com/shadps4-emu/ext-LibAtrac9.git> | See upstream |
| `	3rdparty/ffmpeg-core` | <	https://github.com/KytyPS5/ext-ffmpeg-core.git> | See upstream |
| `	3rdparty/opus` | <	https://github.com/xiph/opus.git> | See upstream |
| `	3rdparty/freetype` | <	https://github.com/freetype/freetype.git> | See upstream |
| `	3rdparty/harfbuzz` | <	https://github.com/harfbuzz/harfbuzz.git> | See upstream |
| `	3rdparty/stb` | <	https://github.com/nothings/stb.git> | See upstream |
| `	3rdparty/tracy` | <	https://github.com/wolfpld/tracy.git> | See upstream |
| `	3rdparty/mimalloc` | <	https://github.com/microsoft/mimalloc.git> | See upstream |
| `	3rdparty/libjpeg-turbo` | <	https://github.com/libjpeg-turbo/libjpeg-turbo.git> | See upstream |
| `	3rdparty/libusb-cmake` | <	https://github.com/libusb/libusb-cmake.git> | See upstream |
| `	3rdparty/mbedtls` | <	https://github.com/Mbed-TLS/mbedtls.git> | See upstream |
| `	3rdparty/zstd` | <	https://github.com/facebook/zstd.git> | See upstream |
| `	3rdparty/ZArchive` | <	https://github.com/Exzap/ZArchive.git> | See upstream |
| `	3rdparty/vgmstream` | <	https://github.com/vgmstream/vgmstream.git> | See upstream |
| `	3rdparty/ogg` | <	https://github.com/xiph/ogg.git> | See upstream |
| `	3rdparty/vorbis` | <	https://github.com/xiph/vorbis.git> | See upstream |
| `	3rdparty/nghttp2` | <	https://github.com/nghttp2/nghttp2.git> | See upstream |
| `	3rdparty/quickjs` | <	https://github.com/quickjs-ng/quickjs.git> | See upstream |
| `	3rdparty/zlib` | <	https://github.com/madler/zlib.git> | See upstream |
| `	3rdparty/sqlite` | <	https://github.com/sqlite/sqlite.git> | See upstream |
| `	3rdparty/fontconfig` | <	https://github.com/fontconfig/fontconfig.git> | See upstream |
| `	3rdparty/curl` | <	https://github.com/curl/curl.git> | See upstream |
| `	3rdparty/libxml2` | <	https://github.com/GNOME/libxml2.git> | See upstream |
| `	3rdparty/libpsl` | <	https://github.com/rockdaboot/libpsl.git> | See upstream |
| `	3rdparty/libwpe` | <	https://github.com/WebPlatformForEmbedded/libwpe.git> | See upstream |
| `	3rdparty/icu` | <	https://github.com/unicode-org/icu.git> | See upstream |
| `	3rdparty/pixman` | <	https://gitlab.freedesktop.org/pixman/pixman.git> | See upstream |
| `	3rdparty/cairo` | <	https://gitlab.freedesktop.org/cairo/cairo.git> | See upstream |
| `	3rdparty/libpng` | <	https://github.com/pnggroup/libpng.git> | See upstream |
| `	3rdparty/fmt` | <	https://github.com/fmtlib/fmt.git> | See upstream |
| `	3rdparty/xxHash` | <	https://github.com/Cyan4973/xxHash.git> | See upstream |
| `	3rdparty/magic_enum` | <	https://github.com/Neargye/magic_enum.git> | See upstream |
| `	3rdparty/xbyak` | <	https://github.com/herumi/xbyak.git> | See upstream |
| `	3rdparty/zydis` | <	https://github.com/zyantific/zydis.git> | See upstream |
| `	3rdparty/libyuv` | <	https://chromium.googlesource.com/libyuv/libyuv> | See upstream |


## PS5 package-streaming sources (`libpkgstream`)

The sources under `core/kyty/common/pkg/`, `core/kyty/common/archiveReader.*`
and `pkgstream/` are vendored from **KytyPS5** (`src/common/pkg/**`,
`src/common/archiveReader.*`) and build the standalone CPU-only
`libpkgstream.so` target. They are **GPL-2.0-only**.

- KytyPS5: <https://github.com/KytyPS5/KytyPS5>
- Upstream container parsing was adapted from **SharpEmu**
  (`src/SharpEmu.HLE/FileSystem/Pkg/*`), GPL-2.0-only,
  Copyright (C) 2026 SharpEmu Emulator Project. Per-file attribution comments
  are preserved.
- The original Kyty MIT notice by InoriRus is preserved in
  `core/kyty/LICENSES/Kyty-MIT.txt`. The package-source licence notice is
  `core/kyty/common/pkg/README-LICENSE.md` (GPL-2.0-only, Kyty MIT, SharpEmu
  attribution). `archiveReader.*` carries SPDX `GPL-2.0-only` identifiers.
- Kraken research provenance and the decoder license boundary are recorded in
  `core/kyty/common/pkg/krakenProvenance.md`. The Kraken decoder is an
  independent implementation; no GPL-3.0 code is included.
- No prebuilt `libpkgstream.so` is committed. A release archive may contain a
  binary built from these sources.

## Upstream AnyPS5

AnyKyty is a derivative of AnyPS5:

- <https://github.com/simnJS/AnyPS5>
- <https://github.com/boykopovar/AnyPS5>

The AnyPS5 code retained here is GPL-2.0. Individual files may carry their
own copyright headers; those headers are preserved.

The public export applies additional redactions to game names and identifiers; private semantics are left untouched.
