# Windows GCC non-LTO full build — 2026-12-08

Status: **full guest build completed; compilation/static validation only. No
Windows binary was executed.**

## Decision

GCC MinGW is the portability validation toolchain. The maintainable result is a
complete **non-LTO** GCC guest build. Both production LLVM toolchains keep
ThinLTO/PGO unchanged:

- `linux-clang`: `ANYPS5_LTO=ON`, `ANYPS5_KYTY_THIN_LTO=ON`, PGO unchanged.
- `win-llvm`: `ANYPS5_LTO=ON`, `ANYPS5_KYTY_DLL_THIN_LTO=ON`, PGO unchanged.

## Toolchain

- `<data-disk>/anykyty-toolchains/mingw-15.2.0`
- GCC/G++ 15.2.0 DWARF MinGW-w64; GNU ld/ar 2.46.0.20260210.
- Repo toolchain: `cmake/toolchains/mingw-w64-x86_64-dwarf.cmake`.
- `MINGW_GCC_ROOT` must be exported for the whole build, including the
  libjpeg-turbo ExternalProject.
- Kyty GPU subproject uses the recorded
  `<data-disk>/anykyty-toolchains/mingw-15.2.0/clang-wrapper/clang{++,}` and
  `ANYPS5_KYTY_THIN_LTO=OFF`.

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

Result: full default target completed (exit 0). Root `build.ninja` has zero
`-flto` flags for the GCC guest build. Logs:
`<data-disk>/anykyty-builds/win-gcc-full-nolto-build-complete.log`.

Only real link failure: `video_out_window_visual_tests.exe` selected the GUI
subsystem and expected `WinMain`; fixed in commit `ef21edba` with
`SDL_MAIN_HANDLED` plus `-mconsole` on Windows.

## Artifacts

- 413 patched `.prx`, 413 unpatched `.prx`, 2762 test executables,
  `core/relinker/relinker.exe`, `libkyty_gpu.a`.
- No `app`/`app.exe` target exists in this guest build, so no app hash is
  produced.
- Key SHA-256:
  - `core/relinker/relinker.exe`
    `c655ffd739f3cebb7f47b36a611abde7be1f4a9ce540c76cb9ce82c12d30d666`
  - `core/libs/libs/libkernel.prx`
    `5166955802106255d79e376dc7be1489eceb87f7feda80fa4d6410891df0618b`
  - `core/libs/libs/libc.prx`
    `07e3a6b07bdeae0de3ab4f9df34ee74f263c823e739f88d1c74618e71bbfbdc0`
  - `core/libs/libs/libSceAgcDriver.prx`
    `7ffc5d083e158d1a459088d3f379c888461d02898cfcb07b9005c7eb5be61504`
  - `core/libs/libs/libSceVideoOut.prx`
    `0a2e5774c2c2b5e4412d7a751e6154e8e496ee4db9d1a8d547a6be9313983abc`
  - `tests/guest_sysv_variadic_abi_tests.exe`
    `8eb2e0e4ade7209252c1d757df786471a0906d7036aceb0aa56843b3297686d8`

## Static validation

- Parallel `llvm-readobj --file-headers --coff-imports --coff-exports --unwind`
  and `llvm-objdump -p` over the relinker, ABI executable and 413 unpatched
  PRX files: **415 checked, 0 failures**.
- ABI executable: COFF x86-64, console subsystem, 85 `.pdata`/`.xdata` entries,
  no export table, KERNEL32/UCRT/`libstdc++-6.dll` imports.
- No Windows binary was executed.

## Remaining

- Windows runtime remains deferred; packaging this GCC build is not part of the
  shipped Windows artifact.
- GCC LTO is still affected by the GNU ld PE export-symbol defect; this build
  intentionally does not use it.
