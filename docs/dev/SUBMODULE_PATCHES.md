# Downstream submodule patches

AnyKyty keeps its submodules at their upstream commits. Two small build fixes
are carried as patches in the parent repository:

```text
3rdparty/patches/tracy/global-dynamic-tls.patch
3rdparty/patches/jxrlib/portable-include.patch
```

## Why

- **Tracy**: `local-exec`/`initial-exec` TLS in `tracy_rpmalloc.cpp` breaks
  `dlopen` of `libSceAgcDriver.prx` on Linux with
  `cannot allocate memory in static TLS block`. The patch uses
  `global-dynamic`.
- **jxrlib**: `strcodec.h` uses a backslash include path that cannot be
  resolved by a Linux-hosted MinGW cross compiler. The patch uses forward
  slashes, which work on every toolchain.

## How they are applied

`CMakeLists.txt` applies both patches at configure time when
`ANYPS5_APPLY_SUBMODULE_PATCHES` is `ON` (the default):

- if `git apply --reverse --check` succeeds, the patch is already present;
- otherwise `git apply` is used;
- a failure aborts configuration with the patch path and the Git error.

Because the patches modify the submodule working trees, `git status` shows:

```text
 m 3rdparty/jxrlib
 m 3rdparty/tracy
```

This is expected. The parent commits are clean; the submodule gitlinks still
point at the upstream revisions. The relinker revision stamp and release
manifest ignore dirty submodule content so packages remain reproducible.

A source tree that is already patched outside Git (for example a release
tarball) can disable the step:

```sh
cmake -DANYPS5_APPLY_SUBMODULE_PATCHES=OFF ...
```

Without Git and without that option, configuration fails instead of silently
building an unpatched tree.

## Updating a submodule

1. Move the submodule gitlink to the new upstream commit.
2. Regenerate the patch against that commit.
3. Update the expected commit in `3rdparty/patches/README.md`.
4. Re-run `git apply --check` for both patches.
5. Rebuild and re-run the relevant smoke tests.

Do not keep a second copy of the same change in another CMake file. There is
one canonical patch per submodule.
