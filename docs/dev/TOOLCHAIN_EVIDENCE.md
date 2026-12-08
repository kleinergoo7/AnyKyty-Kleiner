# Four-toolchain evidence — 2026-12-08

Status: **component/static validation only.** Windows binaries were not
executed, and no Wine/Proton/Winelib/VM was used. This is not a four full-runtime
build claim.

## Linux Clang/LLD/libc++ (production)

- Build root: `/work/linux-pristine` inside the Ubuntu 24.04 noble rootfs
  (Clang 20.1.2, libc++, LLD).
- `relinker` built successfully:
  `$HOME/arch-work/noble-linux-pristine/core/relinker/relinker`
- SHA-256: `cb09d4ec3637d85e8f61b5a438d0ea213a9893a18d40952217c5e5ea14d86ff8`
- Native tests used this tree for the M2/ABI/window gates.

## Linux GCC/GNU ld/libstdc++ (portability)

- Build root: `<data-disk>/anykyty-builds/linux-gcc` (GCC 16.2.1).
- `relinker` built successfully:
  `<data-disk>/anykyty-builds/linux-gcc/core/relinker/relinker`
- SHA-256: `1981459724119e7b2a7ebc3378b9cdf09e8a4ff0884bb36d9c751767e2ec81dc`
- `file`: ELF 64-bit, with debug_info, not stripped.

## Windows LLVM-MinGW/LLD/libc++ (compilation/static only)

- Build root: `<data-disk>/anykyty-builds/win-llvm` (LLVM-MinGW 20.1.2 UCRT).
- `relinker.exe` built successfully:
  `<data-disk>/anykyty-builds/win-llvm/core/relinker/relinker.exe`
- SHA-256: `e677e0978206ac7873f7d4be5c6ee1ebd6cc4a26fad674053612a0538f8ec8f9`
- PE32+ console, x86-64.
- Static imports: `KERNEL32.dll`, `libc++.dll`, UCRT API sets
  (`api-ms-win-crt-*`).
- `llvm-readobj --file-headers --coff-exports --coff-imports`,
  `llvm-objdump -p`: pass.

## Windows GCC MinGW-w64/GNU ld/libstdc++ (compilation/static only)

- Build root: `<data-disk>/anykyty-builds/win-gcc-relinker`
  (Fedora MinGW-w64 GCC 16.2.1).
- Full guest-library configure is blocked by the toolchain's
  `[[gnu::sysv_abi]]`/SEH assembler check; this is a component/portability
  validation, not a guest-runtime claim.
- `relinker.exe` built with `-DANYPS5_RELINKER_ONLY=ON`:
  `<data-disk>/anykyty-builds/win-gcc-relinker/core/relinker/relinker.exe`
- SHA-256: `e97a9727532910cbfb372541d1393d84318e9b2b2c8a8e3eab7ebc801e18e731`
- PE32+ console, x86-64.
- Static imports: `KERNEL32.dll`, `msvcrt.dll`, `libwinpthread-1.dll`.
- `llvm-readobj --file-headers --coff-exports --coff-imports`,
  `llvm-objdump -p`: pass.

## Gaps

- Full guest-runtime builds for all four toolchains were not attempted in this
  batch; the Windows GCC guest-library path is blocked by the host MinGW
  exception/toolchain check.
- Separate debug symbols require a debug-info build plus the packaging
  `--split-debug` step; the current component builds are not yet packaged that
  way.
- Windows ABI regression tests are compiled/static only, by design.
