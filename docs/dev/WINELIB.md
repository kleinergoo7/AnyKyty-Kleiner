# Winelib developer build

Winelib compiles Windows source code into a native Linux ELF that still calls
the Win32 API through Wine's libraries. It is useful for exercising the Windows
code paths without a Windows installation or VM.

Winelib still requires the Wine runtime. The generated launcher starts the
`.exe.so` through the Wine loader.

## Current scope

The first winelib target is the standalone `pkgstream` package reader:

- `core/kyty/common/pkg/*` and `pkgstream/pkgArchiveHooks.cpp`
- `core/libs/prx/libc/src/pkgstream.cpp`
- `pkgstream/tests/test_pkgstream_cpu.cpp`

This is real Windows-specific source: it uses the Windows package layout,
`KYTY_PLATFORM_WINDOWS`, and Win32 file APIs. The CPU test runs as a winelib
ELF.

```bash
WINEPREFIX=/path/to/prefix ./scripts/ci/winelib.sh
```

or:

```bash
./scripts/ci/local-ci.sh winelib
```

The script configures `build-winelib/` with `winegcc`/`wineg++`,
`ANYPS5_WINELIB=ON` and `PKGSTREAM_STATIC_TEST=ON`, builds the test, and runs
the generated `pkgstream_cpu_test.exe` launcher through the Wine loader.

For debug symbols and Wine tracing:

```bash
BUILD_TYPE=RelWithDebInfo WINEDEBUG=+relay ./scripts/ci/winelib.sh
```

Use `WINEDEBUG=+loaddll`, `+file`, `+virtual` or `+relay` to diagnose the
Windows code under winelib. The generated `.exe.so` contains the debug
information when `BUILD_TYPE=RelWithDebInfo` or `Debug` is used.

## The `_WIN32` / `std::filesystem` issue

`wineg++` defines `_WIN32`. That makes the Win32 headers and the Windows code
paths available, but it also makes libstdc++ select its Windows
`std::filesystem::path` ABI, which stores a `wchar_t` path. The host libstdc++
on Linux is built with the POSIX `char` path ABI, so linking a winelib binary
that calls non-inline `std::filesystem` functions fails, for example:

```text
undefined reference to std::filesystem::__cxx11::path::_M_concat(
    std::basic_string_view<wchar_t>)
```

The `pkgstream` winelib target works around that by compiling with
`-U_WIN32`, so `std::filesystem::path` uses the host `char` ABI. The few places
that need a Win32 path call use an explicit `__WINE__` branch, such as
`CreateFileA`/`fopen` instead of `CreateFileW`/`_wfopen_s`. Native Windows
builds keep `_WIN32` and the wide path APIs unchanged.

## Full-runtime status

The full AnyKyty runtime is not yet a winelib target. It uses
`std::filesystem::path` heavily and has thousands of `_WIN32` conditionals.
Making it winelib-compatible requires one of:

1. A path abstraction that uses narrow paths under winelib and wide paths on
   native Windows, with explicit Win32 A/W calls at the boundary.
2. A Windows-path-aware libstdc++/libc++ built as an ELF library for winelib.
3. Limiting winelib to isolated Windows-specific units, as this first target
   does.

Option 1 is the practical route. Option 2 is a large toolchain project.
Option 3 is what is implemented now.

## Native Windows compatibility

All winelib adaptations are guarded by `__WINE__` and `ANYPS5_WINELIB`; the
native MinGW Windows build still uses `_WIN32` and the wide Win32 path APIs.
