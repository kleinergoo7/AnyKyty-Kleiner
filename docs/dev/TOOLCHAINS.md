# Four-toolchain portability matrix

Date: 2026-12-08  
Status: configured plan, validation pending  
Authority: [MODERNIZATION_PLAN.md](MODERNIZATION_PLAN.md) Phase 5

## Supported configurations

| ID | Host/target | Compiler/linker/runtime | Validation |
|---|---|---|---|
| `linux-clang` | Linux x86-64 | Clang, LLD, libc++ | Native build + native runtime tests (production) |
| `linux-gcc` | Linux x86-64 | GCC, GNU ld, libstdc++ | Native build + native runtime tests (portability) |
| `win-llvm` | Windows x86-64, Linux-hosted | LLVM-MinGW, LLD, libc++ | Compilation/static only (production Windows) |
| `win-gcc` | Windows x86-64, Linux-hosted | GCC MinGW-w64, GNU ld, libstdc++ | Compilation/static only (portability) |

All configurations use Release, O3, `x86-64-v3`, generic tuning,
compiler-appropriate LTO and separate debug symbols. PGO options are preserved
(`ANYPS5_PGO=generate|use`).

## Driver

```sh
scripts/ci/matrix.sh list
scripts/ci/matrix.sh configure linux-clang linux-gcc win-llvm win-gcc
scripts/ci/matrix.sh build linux-clang --jobs 8
scripts/ci/matrix.sh static win-llvm win-gcc
```

`BUILD_ROOT` defaults to `<data-disk>/anykyty-builds` to avoid exhausting the
source filesystem. `LLVM_MINGW_ROOT` defaults to `/opt/llvm-mingw`.

## Windows validation policy

Windows binaries are **never executed**. Validation is limited to:

- compilation and linking;
- PE imports/exports (`llvm-readobj`, `llvm-objdump`);
- runtime dependency closure;
- generated assembly and System V calling conventions;
- unwind metadata;
- compiler-appropriate LTO;
- packaging layout and cache/stamp compatibility.

Native Windows runtime validation is deferred to future manual testing. No
Wine, Proton, Winelib, VM or other compatibility layer is used.

## Toolchain inventory

| Tool | State |
|---|---|
| Linux Clang/LLD/libc++ | present |
| Linux GCC/GNU ld/libstdc++ | present |
| LLVM-MinGW UCRT (`/opt/llvm-mingw`, LLVM 20.1.2) | present |
| GCC MinGW-w64 (`x86_64-w64-mingw32-g++`) | present |
| PE/static tools (`llvm-readobj`, `llvm-objdump`) | present |

## Current evidence (2026-12-08)

See [TOOLCHAIN_EVIDENCE.md](TOOLCHAIN_EVIDENCE.md): four relinker components build; Windows PE imports/exports static checks pass; full guest-runtime and separate-debug packaging remain outstanding.

## Required evidence per configuration

- Configure log with compiler/linker/runtime versions.
- Build log, target list and artifact hashes.
- Linux: native test results and runtime evidence.
- Windows: compile/link result, PE import/export report, dependency list,
  assembly/calling-convention checks, unwind/LTO checks, packaging audit.
- Explicitly label Windows as **compilation-verified and statically validated**.
