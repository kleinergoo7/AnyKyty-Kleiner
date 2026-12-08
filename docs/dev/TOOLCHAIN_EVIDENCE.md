# Four-toolchain evidence — 2026-12-08

Status: **Linux Clang, Linux GCC and Windows LLVM-MinGW full builds pass. The
Windows GCC full guest build is blocked by a GCC/PE-LTO linker defect.**
Windows artifacts were not executed; no Wine/Proton/Winelib/VM was used.
Relinker-only builds are not counted as full passes.

Source revision: `1b0b6e98501b5de04912040c210c81c9b235c896`
(`modernization/m3-m4`). The `-dirty` strings in some revision headers come from
the documented `3rdparty/jxrlib`/`tracy` build patches, not the runtime sources.

## Linux Clang/LLD/libc++ (production, native)

- Build root: `$HOME/arch-work/noble-linux-pristine`
  (in-chroot `/work/linux-pristine`), Ubuntu 24.04, Clang 20.1.2, libc++, LLD.
- Full build: `ninja -j8` completed; final incremental at the revision above
  completed.
- Log: `/tmp/opencode/full-linux-clang-final4.log`.
- Artifacts / SHA-256:
  - `$HOME/arch-work/noble-linux-pristine/core/relinker/relinker`
    `565656210fc00f4a6f05806971abdd4649154fe0ddddd1e06dc0881f18b16bb3`
  - `.../core/libs/libs/unpatched/libkernel.prx`
    `ee721e7d1c90a28ebe4f748256390712cf3ef3e0d0ad772609fcc52028f49985`
  - `.../core/libs/libs/unpatched/libc.prx`
    `261f3c46a37d942e0eb87b8961e384cd365b15df046c4708417b3e0bde27f349`
  - `.../core/libs/libs/unpatched/libSceAgcDriver.prx`
    `aaf9d8d1e544e66f99d20981caf18c0659bc3e5292d416317abf34c12b5262e2`
  - `.../core/libs/libs/unpatched/libSceVideoOut.prx`
    `4629d94df73b5d1ec513395ff677256184215a5e9ba966058aff46f04886853a`

## Linux GCC/GNU ld/libstdc++ (portability, native)

- Build root: `<data-disk>/anykyty-builds/linux-gcc` (GCC 16.2.1), Release/O3,
  `x86-64-v3`, generic tuning, full LTO for product libraries.
- Full build: `scripts/ci/matrix.sh build linux-gcc --jobs 8` completed
  (6116/6116; final incremental 3452/3452 at the revision above).
- Logs: `/tmp/opencode/full-linux-gcc8.log`,
  `/tmp/opencode/full-linux-gcc-final.log`.
- GCC full LTO required four retention fixes, not feature exclusions:
  - `Aps5ReturnSavesVectors` in `libkernel/System/src/Exception.cpp` is `used`;
  - `RegisterContext.cpp` and `StandardStreams.cpp` in `libc` are compiled with
    `-fno-lto`, because GCC's LTO plugin does not carry their global-asm
    register capture/aliases;
  - test executables are compiled with `-fno-lto` (link stays LTO) so global
    asm fixtures in tests link reliably; product libraries keep LTO.
- Artifacts / SHA-256:
  - `core/relinker/relinker`
    `a81074e066433b293f156818da9badfa3d4d648309525d0fcfb497f5145bd3fc`
  - `core/libs/libs/unpatched/libkernel.prx`
    `426b0a8cba0c98d06fd6f06453d692759fe2d0a0a9dd256406868e2e2c433d79`
  - `core/libs/libs/unpatched/libc.prx`
    `6f3454a2ad6c53838ee4ea4443c63b0c5d77df18183d8680c23b823a986e9247`
  - `core/libs/libs/unpatched/libSceAgcDriver.prx`
    `94a57ce6daa38cf3d411183779a27dbb61ae87b23c4ebfb2830a359c7c200ca4`
  - `core/libs/libs/unpatched/libSceVideoOut.prx`
    `6d1784247d773c4e2a4cfddf3418322c95b886c5a84fea8ba8e6a7cf98a0dfd4`
- `file` reports `with debug_info`; the producer strings name Fedora's static
  `libstdc++` archive (the executable links it statically). The project flags
  contain no `-g`; the DWARF is distribution runtime data.

## Windows LLVM-MinGW/LLD/libc++ (full build, compilation/static only)

- Build root: `<data-disk>/anykyty-builds/win-llvm` (LLVM-MinGW 20.1.2 UCRT).
- Commands: `scripts/ci/matrix.sh build win-llvm`; explicit
  `libSceAgcDriver`/`libSceVideoOut` targets (they are `EXCLUDE_FROM_ALL`).
- Full default build completed; final incremental at the revision above.
- `scripts/ci/matrix.sh static win-llvm`: 22 PE artifacts checked for COFF
  headers, imports, exports and unwind metadata. No execution.
- Logs: `/tmp/opencode/win-llvm-final4.log`,
  `/tmp/opencode/win-llvm-static-final4.log`.
- Artifacts / SHA-256:
  - `core/relinker/relinker.exe`
    `c14da5d31b74072eeb87b3c01b20b8e0a7d8430178dd6106c97310bde757ecf4`
  - `libkernel.prx`
    `ce9301d7052afcd9345ea987e4097b2181fc7d2e0b3d11099fd7aecbddaf5371`
  - `libc.prx`
    `9210ac6dc8443f9884992f36b664298776b3c949a4e0fab5371833f3948630dc`
  - `libSceAgcDriver.prx`
    `f6ebbb577619e1f5b70a04e9def0b116f9284b345f863a56851854f4626c466b`
  - `libSceVideoOut.prx`
    `65af70fb59dca0cf0f889b72685005072a03b8521fe78b200b29e66186d7d1db`
- `.debug_info` is present from MinGW CRT startup objects (`ucrtexe.c`); the
  project objects carry no project `-g`. Earlier “no debug info” wording was
  wrong.

## Windows GCC MinGW-w64/GNU ld/libstdc++ (full build blocked)

- Fedora `x86_64-w64-mingw32-g++` 16.2.1 uses SEH and cannot full-configure
  (`sysv_abi`/SEH check). It remains the component/static path.
- A Linux-hosted DWARF MinGW-w64 GCC 15.2.0 is at
  `<data-disk>/anykyty-toolchains/mingw-15.2.0` (GCC 15.2.0, binutils 2.46.0,
  MinGW-w64 14.0.0 UCRT; `--disable-sjlj-exceptions --with-dwarf2`). The repo
  toolchain is `cmake/toolchains/mingw-w64-x86_64-dwarf.cmake`; set
  `MINGW_GCC_ROOT` to use it. GCC source SHA-256
  `438fd996826b0c82485a29da03a72d71d6e3541a83ec702df4271f6fe025d24e`;
  binutils SHA-256
  `d75a94f4d73e7a4086f7513e67e439e8fcdcbb726ffe63f4661744e6256b2cf2`.
- Full configure succeeds (`ANYPS5_RELINKER_ONLY=OFF`, `BUILD_TESTING=ON`,
  `ANYPS5_LTO=ON`); the ABI target builds and passes static PE/unwind checks.
- Full guest build does **not** finish. GNU ld aborts under GCC full LTO while
  auto-exporting local C++ lambda/template symbols:
  `cannot export ...: symbol wrong type (4 vs 3)`. First failure:
  `libSceHttp.prx`; after per-library LTO exclusion it fails at
  `libSceAgcDriver.prx` the same way. This is a GCC 15.2 MinGW LTO/PE-export
  defect, not an exception-model failure.
- Logs: `<data-disk>/anykyty-builds/win-gcc-full-configure.log`,
  `<data-disk>/anykyty-builds/win-gcc-full-build*.log`.
- This is a genuine blocker. The GCC Windows guest runtime is
  compilation/component-only and is not packaged.

## Windows ABI static gate

`scripts/ci/windows-abi-static.sh` compiles both ABI sources with each Windows
compiler, emits LLVM IR and GCC assembly, and checks COFF headers,
imports/exports, unwind metadata and SysV register capture. It never executes a
Windows binary. It probes the DWARF unwind model and adds
`-fno-asynchronous-unwind-tables` only when the compiler selects it.

Final revision `1b0b6e9`:

| Compiler | Flags | Executable SHA-256 |
|---|---|---|
| Fedora GCC MinGW 16.2.1 | SEH path | `d154a94dac53c8f65af9ae543e4a7e4beb05aae732d7c7ddaad6e83988a50e15` |
| LLVM-MinGW 20.1.2 | libc++ | `dfcd150da20b12c9df6c81015df20c75d003b87324141773f406eae4d3245952` |
| DWARF GCC 15.2.0 | `-fno-asynchronous-unwind-tables` | `e76f651993a36acca3e092dc754f4dc32a728f33d48481f2aeb4e45093fd8efe` |

PE hashes are build-time-specific because PE timestamps are not deterministic;
the source revision and build-info are recorded with them.

## Gaps

- Windows GCC full guest runtime and packaging are blocked by the LTO/PE export
  defect above. GCC remains a portability/compilation path only.
- Separate debug symbols are produced by the packaging `--split-debug` step;
  the build trees here are not packaged.
- Windows runtime validation (SEH and generated wrappers) is deferred by
  design.
