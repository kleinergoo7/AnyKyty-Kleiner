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
