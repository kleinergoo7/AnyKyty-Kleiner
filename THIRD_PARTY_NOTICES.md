# Third-party notices

AnyKyty is distributed under GPL-2.0-only; see `LICENSE`.

This file lists the third-party components shipped in the Windows test
release. It is not a legal clearance statement. The open publication blockers
in `docs/KNOWN_ISSUES.md` (KI-21 and KI-22) still apply.

## Upstream projects

- AnyPS5: <https://github.com/simnJS/AnyPS5>
- KytyPS5: <https://github.com/KytyPS5/KytyPS5>
- ZArchive: <https://github.com/Exzap/ZArchive>

## Rust quickstart

`AnyKyty.exe` and `AnyKytyCheck.exe` are statically linked Rust binaries. The
authoritative dependency list is `rust/anykyty/Cargo.lock`; the main crates are:

| Crate | Licence |
|---|---|
| `anyhow` | MIT OR Apache-2.0 |
| `libloading` | ISC |
| `zstd`, `zstd-safe`, `zstd-sys` | MIT; the bundled zstd C library is BSD-3-Clause |
| `rfd` | MIT |
| `windows-sys`, `windows-targets`, `windows_*` | MIT OR Apache-2.0 |
| `raw-window-handle` | MIT OR Apache-2.0 |
| `log`, `cfg-if`, `libc`, `cc`, `shlex`, `pkg-config`, `jobserver`, `find-msvc-tools` | MIT OR Apache-2.0 |
| `urlencoding` | MIT |

## Windows runtime DLLs

The release ships `libs/libc++.dll`, `libs/libunwind.dll` and
`libs/libwinpthread-1.dll` from the pinned llvm-mingw toolchain.

- libc++: Apache-2.0 with the LLVM exception.
- libunwind: MIT.
- libwinpthread / MinGW-w64 runtime: permissive MinGW-w64 runtime terms.

## Graphics

`libs/kyty_gpu.prx` statically links SPIRV-Tools (Apache-2.0). KI-21 documents
that this is not yet compatible with the project's GPL-2.0-only licensing and
requires a recorded decision before publication. This test release does not
claim that the issue is resolved.

## Game data

No game data, keys, packages, saves or decryption material are included.

## Complete dependency table (audit 2026-12-09)

The table below was produced by a full in-tree license audit. "Licence
(SPDX as in-tree)" records the identifier supported by each component's own
license file/header; where upstream offers dual terms the elected branch
for this GPL-2.0-only distribution is marked.

## 4. Complete submodule table (paste-ready for `THIRD_PARTY_NOTICES.md`)

Notes on reading this table: "Licence (SPDX)" is the identifier *as supported by the
in-tree licence file/header*; "dual"/"OR" means upstream offers both and the project
must record which branch it takes (recommended election for GPL-2.0-only is marked
▶). "Licence file" is the in-tree root file; **Present = No** only for
`libressl-openbsd` at root (see §1). Copyright holders are abbreviated from the licence
file's own copyright lines; long per-file holder lists remain in-tree.

| # | Path | Upstream URL | Pinned commit / version | Licence (SPDX as in-tree) | Copyright holder(s) (per licence file) | Licence file | Present? |
|---|---|---|---|---|---|---|---|
| 1 | 3rdparty/jxrlib | https://github.com/4creators/jxrlib.git | f7521879 / v2019.10.9 | BSD-2-Clause | Microsoft Corp. | LICENSE | Yes |
| 2 | 3rdparty/libfvad | https://github.com/dpirch/libfvad.git | 532ab666 / v1.0-14 | BSD-3-Clause (plus PATENTS file) | The WebRTC project authors; Daniel Pirch | LICENSE | Yes |
| 3 | 3rdparty/SDL2 | https://github.com/libsdl-org/SDL.git | 74be4c28 / release-2.32.0-260 | Zlib (licence text in file is the zlib/libpng-style permission; file does not name it) | Sam Lantinga | LICENSE.txt | Yes |
| 4 | 3rdparty/libressl-openbsd | https://github.com/libressl/openbsd.git | 078b3d1d / OPENBSD_7_0_BASE | ISC / OpenSSL / SSLeay per-file (no single SPDX) — see §1 | OpenBSD contributors; Eric Young; The OpenSSL Project (per-file headers) | *(none at root; nested `src/lib/libssl/LICENSE`)* | **No (root)** |
| 5 | 3rdparty/Vulkan-Headers | https://github.com/KhronosGroup/Vulkan-Headers.git | 2fa20342 / v1.4.335 | Apache-2.0 OR MIT ▶ elect MIT | The Khronos Group Inc. | LICENSE.md (+ LICENSES/) | Yes |
| 6 | 3rdparty/SPIRV-Headers | https://github.com/KhronosGroup/SPIRV-Headers.git | b824a462 / vulkan-sdk-1.4.335.0 | MIT (code); CC-BY-4.0 (docs `**.md`/`WORKSPACE`); Public-Domain/MIT (`tools/buildHeaders/jsoncpp/*`) | The Khronos Group Inc. (Baptiste Lepilleur for jsoncpp part) | LICENSE (+ LICENSES/) | Yes |
| 7 | 3rdparty/SPIRV-Tools | https://github.com/KhronosGroup/SPIRV-Tools.git | 262bdab4 / v2025.5 | Apache-2.0 — see §3 (KI-21) | Per-file: Google Inc.; The Khronos Group Inc.; others | LICENSE | Yes |
| 8 | 3rdparty/glslang | https://github.com/KhronosGroup/glslang.git | ba164044 / 15.2.0-14 | Per-file aggregate: BSD-3-Clause / BSD-2-Clause / MIT / Apache-2.0 (+ NVIDIA terms; GPL-3-with-Bison-exception section) — no single SPDX | Google, Inc.; The Khronos Group Inc.; 3Dlabs Inc. Ltd.; NVIDIA Corporation (per sections) | LICENSE.txt | Yes |
| 9 | 3rdparty/VulkanMemoryAllocator | https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git | a1d43470 / v3.3.0-66 | MIT | Advanced Micro Devices, Inc. | LICENSE.txt | Yes |
| 10 | 3rdparty/LibAtrac9 | https://github.com/shadps4-emu/ext-LibAtrac9.git | 946e05a9 / (no tag) | MIT | Alex Barney | LICENSE | Yes |
| 11 | 3rdparty/ffmpeg-core | https://github.com/KytyPS5/ext-ffmpeg-core.git | 9ac4cfd1 / (no tag) | LGPL-2.1 (bare licence text in file; no "or-later" in file) | Free Software Foundation, Inc. (licence text); FFmpeg holders per-file in `include/` | copyright | Yes (non-standard name) |
| 12 | 3rdparty/opus | https://github.com/xiph/opus.git | 22244de5 / v1.6.1 | BSD-3-Clause | Xiph.Org, Skype Limited, Octasic, Jean-Marc Valin et al. (as listed in COPYING) | COPYING | Yes |
| 13 | 3rdparty/freetype | https://github.com/freetype/freetype.git | 37515cf5 / VER-2-15-0 | FTL OR GPL-2.0-or-later ▶ elect GPL-2.0-or-later (FTL incompatible with GPLv2 per LICENSE.TXT:20-26) | The FreeType Project | LICENSE.TXT | Yes |
| 14 | 3rdparty/harfbuzz | https://github.com/harfbuzz/harfbuzz.git | a1d9bfe6 / 10.0.1 | MIT ("Old MIT"; subdir COPYINGs for parts) | Google, Inc.; Ebrahim Byagowi; Facebook, Inc.; Mozilla Foundation; Codethink Limited et al. | COPYING | Yes |
| 15 | 3rdparty/stb | https://github.com/nothings/stb.git | 2c980bb5 / (no tag) | MIT OR Unlicense (Alternative A/B in file) | Sean Barrett | LICENSE | Yes |
| 16 | 3rdparty/tracy | https://github.com/wolfpld/tracy.git | 30997d5c / v0.14.1 (+ project patch, §5.1) | BSD-3-Clause | Bartosz Taudul | LICENSE | Yes |
| 17 | 3rdparty/mimalloc | https://github.com/microsoft/mimalloc.git | f8401bef / v3.5.4 | MIT | Microsoft Corporation; Daan Leijen | LICENSE | Yes |
| 18 | 3rdparty/libjpeg-turbo | https://github.com/libjpeg-turbo/libjpeg-turbo.git | c85e6b90 / 3.2.0 | IJG License + BSD-3-Clause (subsuming Zlib / libpng-2.0 / BSD-2-Clause components, per LICENSE.md) | Independent JPEG Group / libjpeg-turbo contributors | LICENSE.md (+ README.ijg) | Yes |
| 19 | 3rdparty/libusb-cmake | https://github.com/libusb/libusb-cmake.git | bea6567b / v1.0.30-0-12 | LGPL-2.1-or-later (per `libusb/libusb/libusb.h` SPDX header; root LICENSE is the bare 2.1 text) | Johannes Erdfelt; Daniel Drake; Pete Batard; Nathan Hjelm; Chris Dickens et al. (per-file) | LICENSE | Yes |
| 20 | 3rdparty/mbedtls | https://github.com/Mbed-TLS/mbedtls.git | 068ff080 / mbedtls-3.6.7 | Apache-2.0 OR GPL-2.0-or-later ▶ elect GPL-2.0-or-later | Mbed TLS contributors (per-file) | LICENSE | Yes |
| 21 | 3rdparty/zstd | https://github.com/facebook/zstd.git | f8745da6 / v1.5.7 | BSD-3-Clause OR GPL-2.0-only ▶ elect BSD-3-Clause | Meta Platforms, Inc. and affiliates (BSD text); Free Software Foundation, Inc. (GPL text) | LICENSE + COPYING | Yes |
| 22 | 3rdparty/ZArchive | https://github.com/Exzap/ZArchive.git | 965b66c8 / v0.1.2-4 | MIT-0 (MIT No Attribution) | Exzap | LICENSE | Yes |
| 23 | 3rdparty/vgmstream | https://github.com/vgmstream/vgmstream.git | 7c520e8f / r2117-312 | ISC-form permission text in COPYING (no SPDX id in-tree) | Adam Gashlin, Fastelbja, Ronny Elfert, bnnm et al.; portions Marko Kreen, jagarl/Kazunori Ueno, Nullsoft et al. | COPYING | Yes |
| 24 | 3rdparty/ogg | https://github.com/xiph/ogg.git | be05b13e / v1.3.6 | BSD-3-Clause | Xiph.org Foundation | COPYING | Yes |
| 25 | 3rdparty/vorbis | https://github.com/xiph/vorbis.git | c2aa86b0 / v1.3.7-21 | BSD-3-Clause | Xiph.org Foundation | COPYING | Yes |
| 26 | 3rdparty/nghttp2 | https://github.com/nghttp2/nghttp2.git | 85e300c7 / v1.70.0 | MIT | Tatsuhiro Tsujikawa; nghttp2 contributors | COPYING (LICENSE is a stub "See COPYING") | Yes |
| 27 | 3rdparty/quickjs | https://github.com/quickjs-ng/quickjs.git | 6d46d07d / v0.17.0 | MIT | Fabrice Bellard; Charlie Gordon; Ben Noordhuis; Saúl Ibarra Corretgé | LICENSE | Yes |
| 28 | 3rdparty/zlib | https://github.com/madler/zlib.git | da607da7 / v1.3.2 | Zlib | Jean-loup Gailly; Mark Adler | LICENSE | Yes |
| 29 | 3rdparty/sqlite | https://github.com/sqlite/sqlite.git | 57520227 / release (no tag) | Public Domain (per LICENSE.md; non-public-domain build scripts excluded from product) | SQLite authors (see LICENSE.md) | LICENSE.md | Yes |
| 30 | 3rdparty/fontconfig | https://github.com/fontconfig/fontconfig.git | 72b9a48f / 2.15.0 | MIT-style/HPND composite per-file (COPYING aggregates several permission texts; no single SPDX) | Keith Packard; Patrick Lam; Red Hat, Inc.; Google, Inc. et al. | COPYING | Yes |
| 31 | 3rdparty/curl | https://github.com/curl/curl.git | 801bd513 / curl-7_81_0 | MIT-style permission text in COPYING (ISC-form paragraph; no SPDX id in-tree) | Daniel Stenberg; many contributors (THANKS file) | COPYING | Yes |
| 32 | 3rdparty/libxml2 | https://github.com/GNOME/libxml2.git | 7846b0a6 / v2.9.14 | MIT | Daniel Veillard | Copyright | Yes (non-standard name) |
| 33 | 3rdparty/libpsl | https://github.com/rockdaboot/libpsl.git | ba4c49a2 / 0.21.5 | MIT | Tim Rühsen | COPYING (= LICENSE, identical text) | Yes |
| 34 | 3rdparty/libwpe | https://github.com/WebPlatformForEmbedded/libwpe.git | b90a8396 / 1.14.0 | BSD-2-Clause | Igalia S.L.; Metrological | COPYING | Yes |
| 35 | 3rdparty/icu | https://github.com/unicode-org/icu.git | 049e0d6a / (no tag) | Unicode-3.0 ("UNICODE LICENSE V3"; bundled subcomponents listed inside LICENSE under BSD/MIT/etc.) | Unicode, Inc. | LICENSE | Yes |
| 36 | 3rdparty/pixman | https://gitlab.freedesktop.org/pixman/pixman.git | 37216a32 / pixman-0.42.2 | MIT | The Open Group; Digital Equipment Corporation; Keith Packard; SuSE, Inc. et al. (list in COPYING) | COPYING | Yes |
| 37 | 3rdparty/cairo | https://gitlab.freedesktop.org/cairo/cairo.git | 39090901 / 1.18.0 | LGPL-2.1-only OR MPL-1.1 (dual; some files under more liberal terms) | cairo contributors (see AUTHORS) | COPYING + COPYING-LGPL-2.1 + COPYING-MPL-1.1 | Yes |
| 38 | 3rdparty/libpng | https://github.com/pnggroup/libpng.git | cd952f49 / v1.6.59 | libpng-2.0 (PNG Reference Library License version 2) | The PNG Reference Library Authors; Cosmin Truta; Glenn Randers-Pehrson; Andreas Dilger et al. | LICENSE (+ LICENSES/) | Yes |
| 39 | 3rdparty/fmt | https://github.com/fmtlib/fmt.git | 11ddbcb7 / 12.1.0-221 | MIT | Victor Zverovich; {fmt} contributors | LICENSE | Yes |
| 40 | 3rdparty/xxHash | https://github.com/Cyan4973/xxHash.git | e573d4d2 / v0.7.4-1019 | BSD-2-Clause | Yann Collet | LICENSE | Yes |
| 41 | 3rdparty/magic_enum | https://github.com/Neargye/magic_enum.git | 1384769c / v0.9.8 | MIT | Daniil Goncharov | LICENSE | Yes |
| 42 | 3rdparty/xbyak | https://github.com/herumi/xbyak.git | 44a72f36 / v7.24.2-3 | BSD-3-Clause | MITSUNARI Shigeo | COPYRIGHT | Yes (non-standard name) |
| 43 | 3rdparty/zydis | https://github.com/zyantific/zydis.git | 120e0e70 / v4.0.0-65 | MIT (nested `dependencies/zycore` also MIT, §5.2) | Florian Bernd; Joel Höner | LICENSE | Yes |
| 44 | 3rdparty/libyuv | https://chromium.googlesource.com/libyuv/libyuv | 10592b60 / (no tag) | BSD-3-Clause | The LibYuv Project Authors | LICENSE | Yes |
| 45 | 3rdparty/imgui | https://github.com/ocornut/imgui.git | f1cc2ae1 / v1.92.9b | MIT | Omar Cornut | LICENSE.txt | Yes |

Counts: 45 submodules in `.gitmodules` (verified by parsing the file). Licence-file
present at root: **44/45** (incl. the 3 non-standard names in rows 11, 32, 42);
**1/45 with none at root: row 4 (`libressl-openbsd`)**, which instead carries per-file
headers plus one nested `src/lib/libssl/LICENSE`.

## 5. Non-submodule vendored code and adjacent items

`3rdparty/` contains 48 entries: the 45 submodule paths above plus the three below.
(`3rdparty/patches/` is project-owned patch content, not third-party code.)

### 5.1 Rows for `THIRD_PARTY_NOTICES.md`

| # | Path | Origin / upstream | Licence (SPDX as in-tree) | Copyright holder(s) | Licence file | Present? |
|---|---|---|---|---|---|---|
| N1 | 3rdparty/ffx-api | AMD FidelityFX API headers, FidelityFX-SDK **v2.4.0** (`Kits/FidelityFX`), unmodified — per `LICENSE.txt` header note; https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v2.4.0/Kits/FidelityFX | MIT | Advanced Micro Devices, Inc. | LICENSE.txt | Yes |
| N2 | 3rdparty/FidelityFX-FSR | AMD FidelityFX Super Resolution 1.0 headers, tag **v1.0.2**, commit `a21ffb8f6c13233ba336352bdff293894c706575` — per `README.md` (copied, not a submodule, to avoid ~337 MB–1.47 GB of Cauldron sample submodules for 243 KB of headers); https://github.com/GPUOpen-Effects/FidelityFX-FSR | MIT | Advanced Micro Devices, Inc. | license.txt | Yes |
| N3 | core/kyty/ (Kyty import, GPL-2.0-only tree) | Derived from KytyPS5 https://github.com/KytyPS5/KytyPS5; imported base recorded in `core/kyty/CMakeLists.txt:20-21` (`KYTY_UPSTREAM_TAG "v24"`, revision `40ddebbe21cd8a75f9da41fb66dad8104c341904`) and `docs/dev/THIRD_PARTY_KYTY.md` | GPL-2.0-only (imported tree licence, `core/kyty/LICENSE` = GPLv2 text) — **with original MIT notice preserved, row N4** | KytyPS5 contributors (per `docs/dev/THIRD_PARTY_KYTY.md:3,9`) | LICENSE | Yes |
| N4 | core/kyty/LICENSES/Kyty-MIT.txt (original Kyty licence) | Original Kyty code by InoriRus | MIT | InoriRus (2021) | LICENSES/Kyty-MIT.txt | Yes |
| N5 | core/kyty/common/pkg/ + core/kyty/common/archiveReader.* (package-reader vendoring) | Copied from KytyPS5; container parsing adapted from SharpEmu; kraken decoder independent — per `core/kyty/common/pkg/README-LICENSE.md` and root `NOTICE:25-36` | GPL-2.0-only (Kyty-derived portions carry the preserved MIT notice N4; SharpEmu portions GPL-2.0-only) | SharpEmu Emulator Project (2026, SharpEmu portions); KytyPS5 contributors | README-LICENSE.md (+ krakenProvenance.md) | Yes |
| N6 | core/kyty/common/alignment.h (per-file exception within N3) | In-tree SPDX header | CC0-1.0 | Jannik Vogel (2014) | SPDX header in file | Yes |
| N7 | core/kyty/graphics/host_gpu/shaders/fault_buffer_process.comp (per-file exception within N3) | In-tree SPDX header | GPL-2.0-or-later | shadPS4 Emulator Project (2024) | SPDX header in file | Yes |

Also in-tree but **not third-party code** (for completeness, do not list as deps):
`3rdparty/patches/` — the project's own patches to `tracy` (`global-dynamic-tls.patch`)
and `jxrlib` (`portable-include.patch`), applied automatically at configure time
(`3rdparty/patches/README.md` pins both upstream commits, matching rows 16 and 1 above).
These are the reason `git status` shows submodules `jxrlib`/`tracy` as modified-content.
When redistributing patched sources of those BSD-licensed submodules, keep the patches
visible (they are the project's modifications to those trees).

### 5.2 Nested submodules (spot-checked; not part of the 45)

`git submodule status --recursive` = 56 entries. Spot-checked in-tree:

| Nested path | Parent | Licence evidence in-tree |
|---|---|---|
| 3rdparty/zydis/dependencies/zycore (38d4f028) | zydis (row 43) | MIT (LICENSE: Florian Bernd; Joel Höner) |
| 3rdparty/freetype/subprojects/dlg (395ccad2) | freetype (row 13) | BSL-1.0 (Boost Software License 1.0, LICENSE head) |
| 3rdparty/mbedtls/framework (dde0c4a0) | mbedtls (row 20) | Apache-2.0 OR GPL-2.0-or-later (LICENSE head, same dual wording) ▶ elect GPL |
| 3rdparty/quickjs/test262 (-5ef1e572, **uninitialised**) | quickjs (row 27) | Not checked out — no licence present in-tree; nothing to audit, ensure it stays out of any source distribution or initialise+list it |
| 3rdparty/libpsl/list, 3rdparty/nghttp2/tests/munit, 3rdparty/nghttp2/third-party/{mruby,neverbleed,urlparse,urlparse/http-parser,urlparse/munit} | rows 33, 26 | Present in `--recursive` status; not individually audited in this pass — owner to confirm whether any are compiled/shipped (several look test/example-only) |

### 5.3 Rust crates (already in `THIRD_PARTY_NOTICES.md`; election note)

The Rust quickstart binaries statically link crates listed in `THIRD_PARTY_NOTICES.md:20-29`
and pinned by `rust/anykyty/Cargo.lock` (not re-audited here). Several are dual
"MIT OR Apache-2.0" (`anyhow`, `windows-sys*`, `raw-window-handle`, `log`, `cfg-if`,
`libc`, `cc`, `shlex`, `pkg-config`, `jobserver`, `find-msvc-tools`). For a
GPL-2.0-only work the **MIT branch** should be recorded as the election (the current
table prints both branches without electing). `zstd`/`zstd-safe`/`zstd-sys` are MIT,
with the bundled zstd C library under BSD-3-Clause (consistent with row 21's election).

---

## Open item KI-21 — SPIRV-Tools (Apache-2.0) vs GPL-2.0-only

SPIRV-Tools v2025.5 (`3rdparty/SPIRV-Tools`, Apache-2.0, no NOTICE file and
no exceptions) is built statically and linked whole-archive into
`kyty_gpu` (`SPIRV_TOOLS_BUILD_STATIC`, ThinLTO whole-archive pre-link).
Apache-2.0 and GPL-2.0-only are not directly compatible for distribution
as a combined work (see license texts in-tree: Apache-2.0 sections 3-4;
GPL-2.0 sections 2(b), 6-7). **The repository therefore stays private
until the owner resolves KI-21** (options assessed in the private audit:
dynamic-link/replace the optimizer, relicense with holder consent, or
isolate the component). SPIRV-Headers (MIT) is not part of the conflict.

Apache-2.0 section 4(b) modified-files notice: at configure time,
`core/kyty/cmake/PatchSpirvTools.cmake` writes patched copies of these
SPIRV-Tools sources into the build directory:
`redundancy_elimination.cpp`, `local_redundancy_elimination.cpp`,
`val/validate_id.cpp`, `binary.cpp`. The pristine submodule sources under
`3rdparty/SPIRV-Tools/` are unmodified in-tree.

## Open item KI-22 — license-file coverage

44 of 45 submodules carry a root license file (three under non-standard
names: `ffmpeg-core/copyright`, `libxml2/Copyright`, `xbyak/COPYRIGHT`).
`libressl-openbsd` has no root license file; it carries per-file
ISC/BSD/OpenSSL headers (1,356 C/H files) plus a nested
`src/lib/libssl/LICENSE`. The nested recursive submodule
`quickjs/test262` is uninitialised and must stay out of source
distributions (or be initialised and listed).

