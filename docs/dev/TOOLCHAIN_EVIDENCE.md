# Four-toolchain evidence — 2026-12-08

Status: **Linux native and Windows LLVM-MinGW full builds pass; Windows GCC
full guest build is blocked by a GCC/PE-LTO linker defect.** Windows artifacts
were not executed; no Wine/Proton/Winelib/VM was used. Relinker-only builds are
not counted as full passes.

Source revision: `0fdf3a00c5c2d050aa4aa066d2a9dec1f7dcb2d5`
(`modernization/m3-m4`). The `-dirty` revision strings on GCC builds come from
the documented `3rdparty/jxrlib`/`tracy` build patches, not the runtime sources.

## Linux Clang/LLD/libc++ (production, native)

- Build root: `/work/linux-pristine` in the Ubuntu 24.04 noble rootfs (Clang
  20.1.2, libc++, LLD).
- Full build: `ninja -j8` completed (`9730/9730`).
- Final incremental at the revision above: `ninja -j8` completed.
- Artifacts / SHA-256:
  - `core/relinker/relinker`: `d735c2246401a12dd0446f7c24a36f99c95e020aa93d7e314c5818dc3ea10e6a`
  - `core/libs/libs/unpatched/libkernel.prx`: `f0087bb582813d3eb7d9f2cda3da688f8893935fc1c0e00944d6cca81c8c5624`
  - `core/libs/libs/unpatched/libc.prx`: `7f0f5cef0f2fe0a2fe38418dcae9ce480ad13cc3f585c1893cadae76bf2e1754`
  - `core/libs/libs/unpatched/libSceAgcDriver.prx`: `af9487092bd4a75e8c78e39b7dd7c062f858534d7768537bfc54de23ba8feb70`
  - `core/libs/libs/unpatched/libSceVideoOut.prx`: `00d0f686f9e27918b22f40b089289fa7ad1097612d5d670c068de06d30df8f40`
- Native tests used this tree; 47/47 selected unit tests passed (one
  environment skip), plus the host M2 GPU gates below.

## Linux GCC/GNU ld/libstdc++ (portability, native)

- Build root: `<data-disk>/anykyty-builds/linux-gcc` (GCC 16.2.1), Release/O3,
  `x86-64-v3`, generic tuning, full LTO.
- Full build: see the final result in this file; the build required two
  GCC-LTO retention fixes:
  - `Aps5ReturnSavesVectors` referenced only from inline asm in
    `libkernel/System/src/Exception.cpp`;
  - `LibcCaptureRegisters`/`LibcRestoreRegisters` and the
    `_thread_autoinit_dummy_decl_stub` aliases in `libc`, whose translation
    units are now compiled with `-fno-lto` (global-asm definitions are not
    carried by GCC's LTO plugin).
- Without those fixes, `libkernel.prx`/`libc.prx` and the `kyty_rt_probe` /
  `guest_standard_stream_tests` links fail with undefined asm symbols. These
  are correctness/build fixes, not LTO exclusions for feature targets.

## Windows LLVM-MinGW/LLD/libc++ (full build, compilation/static only)

- Build root: `<data-disk>/anykyty-builds/win-llvm` (LLVM-MinGW 20.1.2 UCRT).
- Commands: `scripts/ci/matrix.sh build win-llvm`; then explicit
  `libSceAgcDriver` and `libSceVideoOut` targets (they are `EXCLUDE_FROM_ALL`).
- Full default build completed (`663/663` in the first run; incremental relinks
  at the final revision).
- `scripts/ci/matrix.sh static win-llvm`: 22 PE artifacts checked for COFF
  headers, imports, exports and unwind metadata.
- Artifacts / SHA-256:
  - `core/relinker/relinker.exe`: `d533fc19f6cfc4e34ba9e27b69c85b0c71e06b54fb424c86de311cbef0fb4160`
  - `libkernel.prx`: `4f95c37493e85e09d8ddc2ae1b6c39d92495324b95f5d4507a8ccd6e4b43667b`
  - `libc.prx`: `c52909d94531358e6b69997b74008bea935afbc556aec8c8c9004a81f58c1a0a`
  - `libSceAgcDriver.prx`: `59a708b78fe0f5696e45439be278c946e80eeceeee1b7a7fbc9c93c25bed7138`
  - `libSceVideoOut.prx`: `c5012f543ddb5259ef8c0099471a966175a014cfc20f1ac815d5b749a32ae249`
- `.debug_info` is present in these PE files from the MinGW CRT startup
  objects; the project objects themselves carry no `-g`. The earlier blanket
  “no debug info” statement was wrong.

## Windows GCC MinGW-w64/GNU ld/libstdc++ (full build blocked)

- Fedora `x86_64-w64-mingw32-g++` 16.2.1 uses SEH and cannot full-configure the
  guest libraries (`sysv_abi`/SEH check). It remains the component/static path.
- A Linux-hosted DWARF MinGW-w64 GCC 15.2.0 was built at
  `<data-disk>/anykyty-toolchains/mingw-15.2.0` (GCC 15.2.0, binutils 2.46.0,
  MinGW-w64 14.0.0 UCRT; `--disable-sjlj-exceptions --with-dwarf2`). The
  repo toolchain file is
  `cmake/toolchains/mingw-w64-x86_64-dwarf.cmake`; set `MINGW_GCC_ROOT` to use
  it. The toolchain was built from GNU GCC 15.2.0
  (`438fd996826b0c82485a29da03a72d71d6e3541a83ec702df4271f6fe025d24e`) and
  binutils 2.46.0 (`d75a94f4d73e7a4086f7513e67e439e8fcdcbb726ffe63f4661744e6256b2cf2`)
  with `--disable-sjlj-exceptions --with-dwarf2 --enable-threads=posix
  --enable-languages=c,c++,lto` against MinGW-w64 14.0.0 UCRT headers/CRT;
  the MSYS2 `TARGET_SEH` patch is deliberately not applied.
- Full configure succeeds with `ANYPS5_RELINKER_ONLY=OFF`,
  `BUILD_TESTING=ON`, `ANYPS5_LTO=ON`; the ABI target
  `guest_sysv_variadic_abi_tests` builds and passes static PE/unwind checks.
- Full guest build does **not** finish. GNU ld aborts under GCC full LTO while
  auto-exporting local C++ lambda/template symbols:
  `cannot export ...: symbol wrong type (4 vs 3)`. First failure:
  `libSceHttp.prx`; after per-library LTO exclusion it fails at
  `libSceAgcDriver.prx` the same way. This is a GCC 15.2 MinGW LTO/PE-export
  defect, not an exception-model failure. Logs:
  `<data-disk>/anykyty-builds/win-gcc-full-build*.log`.
- This is a genuine blocker. The GCC Windows guest runtime is compilation/
  component-only; it is not a full pass and is not packaged.

## Windows ABI static gate

`scripts/ci/windows-abi-static.sh` compiles both ABI sources with each Windows
compiler, emits LLVM IR and GCC assembly, and checks COFF headers,
imports/exports, unwind metadata and SysV register capture. It never executes a
Windows binary. It probes the DWARF unwind model and adds
`-fno-asynchronous-unwind-tables` only when the compiler selects it.

Final revision `0fdf3a0`:

| Compiler | Flags | Executable SHA-256 |
|---|---|---|
| Fedora GCC MinGW 16.2.1 | SEH path | `0625738909df3a192a47e372578233ff93011b1e83f7538549e2c8bd9e334ad0` |
| LLVM-MinGW 20.1.2 | libc++ | `aad9ea4c3270c5ae2064e1b8554e5f5f83a8e4e2170a76fed0ac7bcc0549da19` |
| DWARF GCC 15.2.0 | `-fno-asynchronous-unwind-tables` | `b602a4f61e7890a473765fc70177fd3aa03e222193ba6f3233a39170122ac4f1` |

The PE hashes are build-time-specific because PE timestamps are not
deterministic; the source revision and build-info are recorded with them.

## Gaps

- Windows GCC full guest runtime and packaging are blocked by the LTO/PE export
  defect above. GCC remains a portability/compilation path only.
- Separate debug symbols are produced by the packaging `--split-debug` step;
  the component/full build trees here are not packaged.
- Windows runtime validation (SEH and generated wrappers) is deferred by
  design.
