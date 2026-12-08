# Windows GCC non-LTO full build — 2026-12-08

Status: **full guest build completed from a `407ff7a97b`-dirty working tree
(product source `ef21edba` plus the EXECZ regression test); compilation/static
validation only. No Windows binary was executed.**

## Decision

GCC MinGW is the portability validation toolchain. The maintainable result is a
complete **non-LTO** GCC guest build. Both production LLVM toolchains keep
ThinLTO; the recorded build caches have an empty PGO profile, so this evidence
does not claim PGO was applied:

- `linux-clang`: `ANYPS5_LTO=ON`, `ANYPS5_KYTY_THIN_LTO=ON`, PGO profile empty.
- `win-llvm`: `ANYPS5_LTO=ON`, `ANYPS5_KYTY_DLL_THIN_LTO=ON`, PGO profile empty/off.

## Toolchain

- `<data-disk>/anykyty-toolchains/mingw-15.2.0`
- GCC/G++ 15.2.0 DWARF MinGW-w64; GNU ld/ar 2.46.0.20260210.
- Repo toolchain: `cmake/toolchains/mingw-w64-x86_64-dwarf.cmake`.
- `MINGW_GCC_ROOT` must be exported for the whole build, including the
  libjpeg-turbo ExternalProject.
- Kyty GPU subproject uses the recorded
  `<data-disk>/anykyty-toolchains/mingw-15.2.0/clang-wrapper/clang{++,}` and
  `ANYPS5_KYTY_THIN_LTO=OFF`. The GPU subproject is Clang-built, not GCC-built;
  the configure warns that its `kyty_gpu.proftext` PGO profile is stale (223 of
  502 sources changed). That is a subproject PGO caveat, not an LTO regression.

## Configure/build

```sh
export MINGW_GCC_ROOT=<data-disk>/anykyty-toolchains/mingw-15.2.0
cmake -S . -B <data-disk>/anykyty-builds/win-gcc-full-nolto -G Ninja \
  --toolchain cmake/toolchains/mingw-w64-x86_64-dwarf.cmake \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DANYPS5_MARCH=x86-64-v3 -DANYPS5_MTUNE=generic \
  -DANYPS5_LTO=OFF -DANYPS5_PGO= \
  -DANYPS5_USE_LIBCXX=OFF -DANYPS5_USE_LLD=OFF \
  -DANYPS5_KYTY_SYSROOT=<data-disk>/anykyty-toolchains/mingw-15.2.0/x86_64-w64-mingw32/sysroot \
  -DANYPS5_KYTY_THIN_LTO=OFF \
  -DANYPS5_KYTY_C_COMPILER=<data-disk>/anykyty-toolchains/mingw-15.2.0/clang-wrapper/clang \
  -DANYPS5_KYTY_CXX_COMPILER=<data-disk>/anykyty-toolchains/mingw-15.2.0/clang-wrapper/clang++ \
  -DFFMPEG_PREBUILT_DIR=<data-disk>/anykyty-builds/win-llvm/externals/ffmpeg-9ac4cfd195f1
cmake --build <data-disk>/anykyty-builds/win-gcc-full-nolto --parallel 16
```

Result: the final full default target completed (exit 0, `[636/637]` then the
post-build step). The earlier `...-build-complete.log` ends at `[15/16]` and is
not the exit proof; the full-build log is
`/tmp/opencode/win-gcc-nolto-build4.log` (last line `[636/637]`), and
`cmake --build ... -- -n` reports no work. A final incremental build after both EXECZ
regression variants (`/tmp/opencode/win-gcc-final2.log`, `[17/18]`, exit 0)
rebuilt the changed test; the PRX hashes below are unchanged from the preceding
incremental build. Root `build.ninja` has zero `-flto`
flags for the GCC guest build.

The final link failure was `video_out_window_visual_tests.exe` selecting the GUI
subsystem and expecting `WinMain`; fixed in commit `ef21edba` with
`SDL_MAIN_HANDLED` plus `-mconsole` on Windows. Earlier libjpeg-turbo and
kyty_gpu configure failures were environment fixes (exporting `MINGW_GCC_ROOT`,
the Clang wrapper), recorded in `win-gcc-nolto-build.log` and `build2.log`.

The build reuses the prebuilt FFmpeg from the win-llvm tree
(`externals/ffmpeg-9ac4cfd195f1`). That archive has no recipe or hash in this
document, so a clean environment needs the same prebuilt directory or its own
FFmpeg build; this is a reproducibility gap, not a GCC compile failure.

## Artifacts

- 413 patched `.prx`, 413 unpatched `.prx`, 2762 test executables at the top
  level of `tests/` (the artifact list has 2797 entries and `tests/` has 2801
  `.exe` files including subdirectories), `core/relinker/relinker.exe`,
  `core/kyty/libkyty_gpu.a`.
- No `app`/`app.exe` target exists in this guest build, so no app hash is
  produced.
- Key SHA-256:
  - `core/relinker/relinker.exe`
    `556ca352f8b6302fafb6863a0bfe615875586cd5a0420a8f1602d88e672a2455`
  - `core/libs/libs/libkernel.prx`
    `684678b4aaa3f8ff86542e5ae383744a1bee8fb3b7e75999c2878b5ebce69448`
  - `core/libs/libs/libc.prx`
    `8c14e55e7ca14d8c5aa5d3300ea8f8da5981f281d924ce2ccab0e4fe9d90578b`
  - `core/libs/libs/libSceAgcDriver.prx`
    `1eaf15b6308ec0a04dd18f99208b8d8c12a8edec66757234e990c3730f523dca`
  - `core/libs/libs/libSceVideoOut.prx`
    `569690154d5e26dc14e4b09402bd7c6eb34a1cb0d29c39d5ae81d9043303fb33`
  - `tests/guest_sysv_variadic_abi_tests.exe`
    `8eb2e0e4ade7209252c1d757df786471a0906d7036aceb0aa56843b3297686d8`

## Static validation

- Parallel `llvm-readobj --file-headers --coff-imports --coff-exports --unwind`
  and `llvm-objdump -p` over the relinker, ABI executable and 413 unpatched
  PRX files: **415 checked, 0 failures**. `scripts/ci/matrix.sh static win-gcc` now
  scans all `.exe`/`.dll`/`.prx` artifacts (a superset of these 415); the exact
  413 unpatched PRX + relinker + ABI check was rerun manually with 0 failures.
  The recorded manual run is in the build-tree evidence logs.
- ABI executable: COFF x86-64, console subsystem, 85 `.pdata`/`.xdata` entries,
  no export table, KERNEL32/UCRT/`libstdc++-6.dll` imports.
- No Windows binary was executed.

## Remaining

- Windows runtime remains deferred; packaging this GCC build is not part of the
  shipped Windows artifact.
- GCC LTO is still affected by the GNU ld PE export-symbol defect; this build
  intentionally does not use it.
