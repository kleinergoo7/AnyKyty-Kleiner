# Windows GCC non-LTO full build — 2026-12-08

Status: **full guest build completed at source `aab62aaa24`; 413 patched/413
unpatched PRX, 827 COFF static checks pass (no failures). Compilation/static
only; no Windows binary was executed.**

## Decision

GCC MinGW is the portability validation toolchain. The maintainable result is a
complete **non-LTO** GCC guest build. Both production LLVM toolchains keep
ThinLTO; the root PGO is empty but the Kyty GPU subproject still applies its
`ANYPS5_KYTY_PGO` profile (Linux GCC/win-llvm) or a stale Kyty profile (win-gcc):

- `linux-clang`: `ANYPS5_LTO=ON`, `ANYPS5_KYTY_THIN_LTO=ON`, root/Kyty PGO empty.
- `win-llvm`: `ANYPS5_LTO=ON`, `ANYPS5_KYTY_DLL_THIN_LTO=ON`, Kyty static PGO
  applied, DLL PGO OFF.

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

Result: the final one-revision full default target completed (`aab62aaa24`).
The archived log `<data-disk>/anykyty-test/phase8-20261208/final/win-gcc.log` ends
after the last link step, and an appended `ninja -n` check exits 0; the earlier
`...-build-complete.log`/`build4.log` citations are historical. The hashes below
are from the final tree. Root `build.ninja` has zero `-flto`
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

- 413 patched `.prx`, 413 unpatched `.prx`, 2763 test executables at the top level of `tests/`, `core/relinker/relinker.exe`,
  `core/kyty/libkyty_gpu.a`.
- No `app`/`app.exe` target exists in this guest build, so no app hash is
  produced.
- Key SHA-256:
  - `core/relinker/relinker.exe`
    `32f531f8469c1b454f1d4a0a44c625f4ada53dee38c419adcb84ea0f9bd0cb52`
  - `core/libs/libs/libkernel.prx`
    `e922ca5f26efcb4bc1036723657833fd005fbd94c6dbc34d5bd576c91e5516af`
  - `core/libs/libs/libc.prx`
    `c371b3524127811bab2aca49102bf0af27f488cf361aa4132c65367d27f3ec4a`
  - `core/libs/libs/libSceAgcDriver.prx`
    `d3ab32c87ac3336df7c1ec73d1e6dd1aeb4aef1242db690c9fa887aae6da4b64`
  - `core/libs/libs/libSceVideoOut.prx`
    `9601bcd23fdc3c310117eb17e4d473d856b22c88b2172aeb957a1d4f5d7255a3`
  - `tests/guest_sysv_variadic_abi_tests.exe`
    `8eb2e0e4ade7209252c1d757df786471a0906d7036aceb0aa56843b3297686d8`

## Static validation

- Parallel `llvm-readobj --file-headers --coff-imports --coff-exports --unwind`
  and `llvm-objdump -p` over the relinker, ABI executable and 413 unpatched
  Historical targeted scope: **415 checked, 0 failures** at `fe0dfcc96e1b`. The final `aab62aaa24` scope is **827 checked / 0 failures** (413 patched + 413 unpatched + relinker). `scripts/ci/matrix.sh static win-gcc` now
  scans all `.exe`/`.dll`/`.prx` artifacts; its final run checked **3,991
  artifacts with rc 0** (`/tmp/opencode/matrix-static-final.log`). That is a
  superset of the historical 415 check (413 unpatched PRX + relinker + ABI), which
  was also rerun manually with 0 failures. The recorded manual run is in the
  build-tree evidence logs.
- ABI executable: COFF x86-64, console subsystem, 85 `.pdata`/`.xdata` entries,
  no export table, KERNEL32/UCRT/`libstdc++-6.dll` imports.
- No Windows binary was executed.

## Remaining

- Windows runtime remains deferred; packaging this GCC build is not part of the
  shipped Windows artifact.
- GCC LTO is still affected by the GNU ld PE export-symbol defect; this build
  intentionally does not use it.
