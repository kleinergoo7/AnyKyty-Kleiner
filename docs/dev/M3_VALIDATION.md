# M3 validation baseline — 2026-12-08

Status: **partial, baseline only.** This is a pre-M4a validation attempt using
the `noble-linux-pristine` build tree and the Ubuntu noble chroot. It does not
close M3.

## Environment

- Host: RX 580 (RADV POLARIS10), Ryzen 7 5800X.
- Chroot: Ubuntu 24.04, Mesa 25.2.8 (about 4 GiB sparse VA).
- Build tree: `/work/linux-pristine` (host bind
  `$HOME/arch-work/noble-linux-pristine`), `BUILD_TESTING=ON`, rebuilt at
  source revision `5b08aedef126b7520a59694424acffcb76e567c8` (M3 tests
  unaffected by the later window/capture-only tips through `8328b9c6d3`).
- Command (exact test list):

```sh
NOBLE_BINDS="$HOME/arch-work/AnyKyty-Public:/work/src \
  $HOME/arch-work/noble-linux-pristine:/work/linux-pristine" \
  $HOME/arch-work/noble-run.sh sh -lc \
  'cd /work/linux-pristine && ctest -R "^(kyty_shim_mirror_eviction|kyty_shim_atomic_divergent_barrier_gpu|kyty_shim_gpl_multisample_fragment_draw|kyty_shim_compute_execution|kyty_shim_image_heap_exhaustion|kyty_shim_image_heap_dcc_epoch|kyty_shim_wave_split_codegen|kyty_shim_atomic_divergent_barrier|kyty_shim_mirror_windows|kyty_shim_mirror_windows_checked|kyty_shim_gpl_generated_module_lifetime_draw|kyty_shim_wave64_cross_lane|kyty_shim_wave_split_written_reads)$" --output-on-failure --timeout 180'
```

## Results

13 selected tests: **8 passed, 2 failed, 3 skipped.**

| Result | Tests |
|---|---|
| Passed (8) | `kyty_shim_mirror_eviction`, `kyty_shim_atomic_divergent_barrier`, `kyty_shim_atomic_divergent_barrier_gpu`, `kyty_shim_gpl_multisample_fragment_draw`, `kyty_shim_compute_execution`, `kyty_shim_image_heap_exhaustion`, `kyty_shim_image_heap_dcc_epoch`, `kyty_shim_wave_split_codegen` |
| Failed (2) | `kyty_shim_mirror_windows`, `kyty_shim_mirror_windows_checked` — capacity refusal changed live mappings under the chroot's limited sparse VA |
| Skipped (3) | `kyty_shim_gpl_generated_module_lifetime_draw`, `kyty_shim_wave64_cross_lane`, `kyty_shim_wave_split_written_reads` — device/environment gated |

The chroot Mesa 25.2.8 exposes only about 4 GiB of sparse VA, so mirror results
are not a valid host-Mesa M3 acceptance result. The RX 580 host with Mesa 26.2.8
exposes ~128 GiB and is the intended validation target.

## What this does and does not establish

- Establishes that the existing host/unit wave, atomic, DCC-image-heap,
  pipeline-binary and mirror-eviction paths execute in the current branch.
- Does **not** establish M3 acceptance: no DCC `RADV_DEBUG=nodcc` A/B, no
  sparse/PRT stress with dmesg/other-app checks, no live `KYTY_WAVE_SPLIT_CHECK`,
  no GPL/pipeline-binary reload/dynamic-offset acceptance, no fp16/SDMA A/B, and
  no host-Mesa mirror result.
- The two mirror failures are environment-sensitive and must be re-run on the
  host Mesa 26.2.8 build/test tree before being treated as code defects.

## Next M3 work

- Run the same explicit set outside the chroot on host Mesa 26.2.8.
- Add/execute the missing A/B items from `MODERNIZATION_PLAN.md` Phase 3.
- Keep Windows validation compilation/static only.
