# Downstream submodule patches

These patches are applied automatically by the top-level CMake configure step
when `ANYPS5_APPLY_SUBMODULE_PATCHES` is `ON` (default).

Expected upstream commits:

```text
3rdparty/tracy   30997d5ca6bb632cc10807a1da8a6d3de0aeeb3c  (v0.14.1)
3rdparty/jxrlib  f7521879862b9085318e814c6157490dd9dbbdb4  (v2019.10.9)
```

Patches:

```text
tracy/global-dynamic-tls.patch
jxrlib/portable-include.patch
```

## Verify from a clean submodule

```sh
git -C 3rdparty/tracy apply --check ../../3rdparty/patches/tracy/global-dynamic-tls.patch
git -C 3rdparty/jxrlib apply --check ../../3rdparty/patches/jxrlib/portable-include.patch
```

## Regenerate after a submodule update

```sh
git -C 3rdparty/tracy diff <old-upstream> <new-upstream> > 3rdparty/patches/tracy/global-dynamic-tls.patch
git -C 3rdparty/jxrlib diff <old-upstream> <new-upstream> > 3rdparty/patches/jxrlib/portable-include.patch
```

Replace the expected commit list above with the new upstream revisions and
re-run the checks. A patch that no longer applies aborts CMake configuration
with the patch name and Git error; update the patch rather than disabling the
check.
