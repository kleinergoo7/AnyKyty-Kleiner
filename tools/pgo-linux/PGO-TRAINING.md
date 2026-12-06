# AnyKyty Linux PGO training package

This package is an **instrumented** Linux build of AnyKyty. It records the
branches and call targets your workload exercises so the final release can be
compiled with `-fprofile-use`.

The final production release is **not** this package. Do not publish these
binaries.

## What is instrumented

- `relinker`
- `libpkgstream.so`
- the Kyty GPU core compiled into `libs/libSceAgcDriver.prx`
- all guest PRX libraries under `libs/` built with the profile runtime

The build uses Clang/LLD, libc++, Release, `-O3`, `-march=x86-64-v3` and
ThinLTO. The exact revision and options are in `training-info.json`.

## Run the training

1. Extract the whole package to a writable directory.
2. Run `./run-training.sh`.
3. Run a representative workload:
   - several different titles,
   - every graphics mode you care about,
   - at least 60 seconds per scene,
   - menus, loading, gameplay, and a clean exit.
4. Exit the workload normally. `run-training.sh` writes
   `anykyty-pgo-profiles-<timestamp>.tar.zst` beside itself.

The launcher uses `launcher/launcher.py` when present. You can also run your
normal AnyKyty launcher/emulator from this directory; it must load the
instrumented `libs/*.prx` and `libs/kyty_gpu.prx`.

## Profile collection rules

- Each session uses a fresh `profiles-<timestamp>` directory.
- `LLVM_PROFILE_FILE` is `profiles-<timestamp>/anykyty-%p-%m.profraw`, so every
  process and module writes its own file.
- `kyty_gpu.prx` writes counters every 10 seconds and resets them, so a crash
  still leaves usable data and periodic dumps are not cumulative duplicates.
- Do not reuse a profile directory from a previous run.

## Return the profiles

Return **only** the `anykyty-pgo-profiles-*.tar.zst` archive (the raw
`.profraw` files). Do not merge them, rename them, or edit them. The profiles
are consumed with the matching LLVM 20 `llvm-profdata`.

## Expected environment

- Ubuntu 24.04 or newer, x86-64-v3.
- A Vulkan-capable GPU and driver.
- The runtime libraries in `libs/` (`libc++.so.1`, `libc++abi.so.1`,
  `libunwind.so.1`, `libgcc_s.so.1`).

## Troubleshooting

- No `.profraw` files: the workload did not load the instrumented libraries.
  Point it at this package's `libs/` directory.
- A crash during the workload: profiles written before the crash are still
  valid; return them. If there are none, exit the workload normally next time.
