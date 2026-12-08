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
`KYTY_PLATFORM_WINDOWS`, and Win32 file APIs.

The build produces both kinds of winelib module:

- `pkgstream.dll.so` — an ELF shared object containing the Windows pkgstream
  library and Wine DLL metadata. `pkgstream.dll` is a build-time symlink to it
  so Wine's loader can resolve the module name.
- `pkgstream_cpu_test.exe.so` — an ELF executable that imports
  `pkgstream.dll` through the Win32 loader and runs the CPU test.
- `pkgstream_cpu_test.exe` — the generated winelib shell launcher, which starts
  the `.exe.so` through Wine.

No Windows PE executable or DLL is produced, and no MinGW compiler is used.
Winelib ignores `__declspec(dllexport)`, so `pkgstream/winelib/pkgstream.spec`
declares the exported C ABI; `wineg++` turns that into the DLL module metadata
and a matching import library.

```bash
WINEPREFIX=/path/to/prefix ./scripts/ci/winelib.sh
```

or:

```bash
./scripts/ci/local-ci.sh winelib
```

The script configures `build-winelib/` with
`cmake/toolchains/winelib.cmake`, which selects `winegcc`/`wineg++` and keeps
the native Linux GCC backend, builds the DLL and the test, verifies both with
`file` and `readelf`, then runs the generated `pkgstream_cpu_test.exe` launcher
through the Wine loader.

The equivalent manual configuration is:

```bash
cmake -S pkgstream -B build-winelib -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/winelib.cmake \
  -DANYPS5_WINELIB=ON \
  -DPKGSTREAM_STATIC_TEST=OFF
cmake --build build-winelib
```

For debug symbols and Wine tracing:

```bash
BUILD_TYPE=RelWithDebInfo WINEDEBUG=+relay ./scripts/ci/winelib.sh
```

Use `WINEDEBUG=+loaddll`, `+file`, `+virtual` or `+relay` to diagnose the
Windows code under winelib. The generated `.exe.so` and `.dll.so` contain the
debug information when `BUILD_TYPE=RelWithDebInfo` or `Debug` is used.

To keep the old single-executable static test as an extra check:

```bash
STATIC_TEST=1 ./scripts/ci/winelib.sh
```

## Binary format checks

```bash
file build-winelib/pkgstream.dll.so build-winelib/pkgstream_cpu_test.exe.so
readelf -h build-winelib/pkgstream.dll.so
readelf -d build-winelib/pkgstream_cpu_test.exe.so
```

Expected: `ELF 64-bit LSB shared object, x86-64`, `Type: DYN`, `Machine:
Advanced Micro Devices X86-64`. The executable's `NEEDED` entries are native
Linux libraries such as `libstdc++.so.6`, `libm.so.6`, `libc.so.6` and
`libgcc_s.so.1`; the pkgstream import is resolved by Wine's loader from
`pkgstream.dll`, not by the host ELF loader.

## Loading-screen target

`winelib-loading/` builds the real Kyty compile-notice layout as a pair of
winelib modules:

- `anykyty_loading.dll.so` — an ELF DLL containing the layout renderer, with
  Wine DLL metadata and a native X11 window.
- `loading_screen.exe.so` — an ELF executable that imports
  `anykyty_loading.dll` through Wine's loader.
- `loading_screen.exe` — the generated winelib launcher.
- `anykyty_loading.dll` — the build-time symlink that lets Wine resolve the
  DLL's module name.

The host uses the Win32 API for `GetModuleFileNameA` and `GetTickCount64`; the
renderer calls `KytyShim::CompileNotice::LayOut` and draws the same
"Compiling shaders" panel the runtime shows before the first game frame. The
window title is `AnyKyty - Compiling shaders (winelib)`.

```bash
WINEPREFIX=/path/to/prefix ./scripts/ci/winelib-loading.sh
```

or:

```bash
./scripts/ci/local-ci.sh winelib-loading
```

Expected output includes:

```text
anykyty_loading.dll.so: ELF 64-bit LSB shared object, x86-64 ...
  Type: DYN (Shared object file)
  NEEDED libX11.so.6
loading_screen.exe.so: ELF 64-bit LSB shared object, x86-64 ...
  Type: DYN (Shared object file)
window: AnyKyty - Compiling shaders (winelib)
screenshot: build-winelib-loading/loading-screen.png
winelib loading host: __WINE__ build
winelib loading renderer: anykyty_loading.dll
winelib loading host: title=AnyKyty - Compiling shaders (winelib)
```

`ANYKYTY_LOADING_SECONDS` controls how long the window stays open (default 8),
and `WINELIB_SCREENSHOT` sets the screenshot path when `xdotool` and `maim`
are installed.

This is not yet the full guest runtime. It proves the winelib DLL/executable
boundary, the Win32 API path, and the real loading-screen layout on an Intel or
AMD Linux host; the guest executable and system libraries still need the
full-runtime work below.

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
3. Limiting winelib to isolated Windows-specific units, as the pkgstream and
   loading-screen targets do.

Option 1 is the practical route. Option 2 is a large toolchain project.
Option 3 is what is implemented now.

## Native Windows compatibility

All winelib adaptations are guarded by `__WINE__` and `ANYPS5_WINELIB`; the
native MinGW Windows build still uses `_WIN32` and the wide Win32 path APIs.

## Fixed-base guest loader findings

The real prepared `app.elf` runs natively and creates the game window, but a
loader that maps it as a module cannot replace the Linux kernel's main-image
setup:

- A native loader that maps the real guest at `0x400000`, applies its
  relocations and loads the real system libraries starts the Kyty runtime and
  creates the `Grand Theft Auto VI` window, then crashes in
  `GuestHostView::DropHolesLocked` / `WindowContext::CreateVulkan` before the
  first loading-screen present.
- Rebasing the guest to another low address still reaches the same Vulkan
  host-import failure.
- Under Wine, `0x400000` is already occupied by the Wine loader, so a winelib
  host cannot map the guest there at all:

  ```text
  fixed loader: cannot reserve app range 0x400000-0x10859000: File exists
  ```

The guest is a fixed-address `ET_EXEC` with hundreds of thousands of dynamic
relocations. A correct winelib build therefore needs the guest executable
itself emitted as a winelib main module (a `relinker --winelib` target), with
main-image TLS and process parameters, rather than a host that maps the Linux
`ET_EXEC` as a side module.

### Winelib target status

`relinker --winelib` now emits a position-independent eager Linux ELF
(`ET_DYN`, `BIND_NOW`) with converted guest modules.  It is still not enough
for the title runtime: the guest image keeps absolute addressing that the
current conversion does not rebase, and the result crashes in
`GuestHostView::DropHolesLocked` before the first present.

The fixed-base variants fail for two independent reasons:

- `--linux-fixed-base 0x10000000` produces a rebased `ET_EXEC`, but it still
  crashes in the same guest-host path.  The title depends on more than the ELF
  load address being rebased.
- Wine reserves the low address range:

  ```text
  00010000-7ffe0000 ---p
  ```

  A loader that maps the guest at `0x400000` with `MAP_FIXED` instead of
  `MAP_FIXED_NOREPLACE` gets past the reservation but crashes inside
  `ntdll.dll`; carving into Wine's low-memory reservation is not safe.

A real solution needs guest-image rebasing/PIE code generation (rewriting
absolute addressing, not only ELF headers), or a winelib loader that does not
conflict with Wine's low-memory reservation.  Neither is a local host-side
loader change.

### Process-parameter/auxv finding

The fixed-base loader needed more than `dl_iterate_phdr`: the guest runtime also
reads `AT_PHDR`, `AT_PHNUM`, `AT_ENTRY` and `AT_PHENT` through `getauxval`.
Interposing `getauxval` so those values describe the mapped guest image fixed
the native fixed-base run.  With that interposer the real prepared guest reaches
its actual loading screen:

```text
Preparing pipelines 27 / 86
```

Screenshot: [`winelib-actual-loading.png`](winelib-actual-loading.png)

The same loader compiled as a winelib `.exe.so` still cannot map the guest:
Wine reserves `00010000-7ffe0000` as `PROT_NONE`, and mapping at `0x400000`
(including `munmap` first or `MAP_FIXED`) crashes inside `ntdll.dll`.  A winelib
build therefore needs either guest PIE rebasing or a Wine loader change that
does not reserve the guest's low address range.
