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

All configurations use Release, O3, `x86-64-v3`, generic tuning and
compiler-appropriate LTO. PGO options are preserved
(`ANYPS5_PGO=generate|use`). Separate debug symbols are produced by the
packaging `--split-debug` step; that packaging step is still pending for the
component builds in [TOOLCHAIN_EVIDENCE.md](TOOLCHAIN_EVIDENCE.md).

## Driver

```sh
scripts/ci/matrix.sh list
scripts/ci/matrix.sh configure linux-clang linux-gcc win-llvm win-gcc
scripts/ci/matrix.sh build linux-clang --jobs 8
scripts/ci/matrix.sh static win-llvm win-gcc
scripts/ci/matrix.sh test linux-clang        # native ctest in the build tree
scripts/ci/matrix.sh abi-static              # Windows ABI compile/static checks
```

`BUILD_ROOT` defaults to `<data-disk>/anykyty-builds` to avoid exhausting the
source filesystem. `LLVM_MINGW_ROOT` defaults to `/opt/llvm-mingw`. Set
`MINGW_GCC_ROOT` to a DWARF MinGW-w64 GCC installation to configure the full
`win-gcc` guest runtime with
`cmake/toolchains/mingw-w64-x86_64-dwarf.cmake`; without it, `win-gcc` remains
the component/static Fedora path.

## Windows validation policy

Windows binaries are **never executed**. Validation performed by
`matrix.sh static` and `windows-abi-static.sh` is limited to:

- compilation and linking;
- PE headers, imports and exports (`llvm-readobj`, `llvm-objdump`);
- the runtime DLL dependency list;
- unwind metadata (`llvm-readobj --unwind`);
- System V calling convention and `__aps5_body` retention in LLVM IR for the
  ABI tests;
- compiler-appropriate LTO as part of the build/link result.

Packaging layout, cache/stamp compatibility and runtime dependency closure are
documented as pending or explicitly out of scope for this batch; they are not
claimed by the static checks above. Native Windows runtime validation is
deferred to future manual testing. No Wine, Proton, Winelib, VM or other
compatibility layer is used.

## Toolchain inventory

| Tool | State |
|---|---|
| Linux Clang/LLD/libc++ | present |
| Linux GCC/GNU ld/libstdc++ | present |
| LLVM-MinGW UCRT (`/opt/llvm-mingw`, LLVM 20.1.2) | present |
| GCC MinGW-w64 (`x86_64-w64-mingw32-g++`) | present; Fedora 16.2.1 is SEH-only and full-configure-blocked |
| DWARF MinGW-w64 GCC 15.2.0 (`MINGW_GCC_ROOT`) | present at `<data-disk>/anykyty-toolchains/mingw-15.2.0`; full guest configure passes |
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
