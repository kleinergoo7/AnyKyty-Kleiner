# Four-toolchain evidence — 2026-12-08

Status: **component/static validation only.** Windows binaries were not
executed, and no Wine/Proton/Winelib/VM was used. This is not a four full-runtime
build claim.

Source revision for the relinker batch:
`5b08aedef126b7520a59694424acffcb76e567c8` (`modernization/m3-m4`); later branch tips through `8328b9c6d3` only change window/capture code,
tests and the documentation, not the relinker sources. The `-dirty` revision strings on the GCC builds come
from the documented `3rdparty/jxrlib` and `3rdparty/tracy` submodule build
changes, not from the relinker sources.

All host configurations use `CMAKE_BUILD_TYPE=Release`, `-O3 -DNDEBUG`,
`-march=x86-64-v3`, `-mtune=generic`, compiler-appropriate LTO and PGO options
preserved. The Windows configurations are configured by
`scripts/ci/matrix.sh`.

## Linux Clang/LLD/libc++ (production)

- Build root: `/work/linux-pristine` inside the Ubuntu 24.04 noble rootfs
  (Clang 20.1.2, libc++, LLD).
- Command: `ninja relinker`.
- Artifact: `$HOME/arch-work/noble-linux-pristine/core/relinker/relinker`
- SHA-256: `4dd4ac66985305d0ab774e326fa1eb810e4841bd6342b29b3bfa39d16786b8e1`
- `file`: ELF 64-bit LSB pie, x86-64, not stripped, no `.debug_info`.
- Native tests for M1/M2/ABI/window sizing used this tree.

## Linux GCC/GNU ld/libstdc++ (portability)

- Build root: `<data-disk>/anykyty-builds/linux-gcc` (GCC 16.2.1, clean rebuild).
- Commands:

```sh
rm -rf <data-disk>/anykyty-builds/linux-gcc
BUILD_ROOT=<data-disk>/anykyty-builds scripts/ci/matrix.sh configure linux-gcc
BUILD_ROOT=<data-disk>/anykyty-builds scripts/ci/matrix.sh build linux-gcc --target relinker --jobs 8
```

- Artifact: `<data-disk>/anykyty-builds/linux-gcc/core/relinker/relinker`
- SHA-256: `4911379e28728171dadbbddab6fdf139f8e0afcd32b30124f63f46fe79660ab1`
- `file` reports `with debug_info`. This is **not** a project debug build: the
  compile commands contain no `-g` (verified with `ninja -t commands`), and the
  DWARF producer strings name Fedora's `libstdc++-v3/libsupc++` sources. The
  executable links `libstdc++` statically, so the distribution archive's debug
  info is carried into the final ELF. Release/O3/LTO flags are the matrix flags.
- `ldd`: `libm`, `libc`, `ld-linux` (libstdc++ is static).
- Packaging `--split-debug` would move/strip that DWARF; it is not part of this
  component build.

## Windows LLVM-MinGW/LLD/libc++ (compilation/static only)

- Build root: `<data-disk>/anykyty-builds/win-llvm` (LLVM-MinGW 20.1.2 UCRT).
- Command: `BUILD_ROOT=<data-disk>/anykyty-builds scripts/ci/matrix.sh build win-llvm --target relinker --jobs 8`.
- Artifact: `<data-disk>/anykyty-builds/win-llvm/core/relinker/relinker.exe`
- SHA-256: `b0ae404cd50f43b4be870e7ec70dec16575258581716ff8343f749461920e85f`
- PE32+ console, x86-64, 14 sections, no `.debug_info`.
- Static imports: `KERNEL32.dll`, `libc++.dll`, UCRT API sets
  (`api-ms-win-crt-*`).
- `llvm-readobj --file-headers --coff-exports --coff-imports --unwind` and
  `llvm-objdump -p`: pass.

## Windows GCC MinGW-w64/GNU ld/libstdc++ (compilation/static only)

- Build root: `<data-disk>/anykyty-builds/win-gcc`
  (Fedora MinGW-w64 GCC 16.2.1).
- Full guest-library configure is blocked by the toolchain's
  `sysv_abi`/SEH assembler check. `matrix.sh` configures this ID with
  `ANYPS5_RELINKER_ONLY=ON`; it is a component/static validation, not a
  guest-runtime claim.
- Command: `BUILD_ROOT=<data-disk>/anykyty-builds scripts/ci/matrix.sh build win-gcc --target relinker --jobs 8`.
- Artifact: `<data-disk>/anykyty-builds/win-gcc/core/relinker/relinker.exe`
- SHA-256: `2ca141ed028506867bf20b93317df843111a44f4756471e89338bbd5d3debc0c`
- PE32+ console, x86-64, 19 sections.
- Static imports: `KERNEL32.dll`, `msvcrt.dll`, `libwinpthread-1.dll`.
- `llvm-readobj --file-headers --coff-exports --coff-imports --unwind` and
  `llvm-objdump -p`: pass.

## Windows ABI regression tests (compilation/static only)

`scripts/ci/windows-abi-static.sh` (also `scripts/ci/matrix.sh abi-static`)
compiles `GuestSysvVariadicAbi.cpp` and `GuestSysvVariadicAbiThrow.cpp` with
both Windows compilers, emits LLVM IR, and checks the PE/unwind metadata. It
never executes a Windows binary.

- Source revision: `5b08aedef126b7520a59694424acffcb76e567c8`
- Evidence directory: `<data-disk>/anykyty-builds/windows-abi-static`
- GCC MinGW-w64 executable SHA-256:
  `befd113448fb3b141d9007d8420e76604bde5493e573c98bff5e172bf7b07826`
- LLVM-MinGW executable SHA-256:
  `cfe20bcee42155f8f1ebc4c19c97a4bcdaf89864cfb93f4d4916bf1c285fece5`
- Checks: COFF-x86-64 headers, `KERNEL32.dll` import, `.pdata`/`.xdata`
  unwind, `x86_64_sysvcc` and `__aps5_body` in LLVM IR, minimal register
  capture. No execution.

## Gaps

- Full guest-runtime builds for all four toolchains were not attempted; the
  Windows GCC guest-library path is blocked by the host MinGW exception check.
- Separate debug symbols require a debug-info build plus the packaging
  `--split-debug` step; the component builds above are not packaged that way.
- Windows runtime validation (including SEH and generated wrappers) is deferred
  by design and is labeled compilation-verified/statically validated.
