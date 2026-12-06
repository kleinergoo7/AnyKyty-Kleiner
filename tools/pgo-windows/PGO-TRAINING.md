# AnyKyty Windows PGO training package

This package is an **instrumented** Windows build of AnyKyty. It records the
branches and call targets your workload exercises so that the final release can
be compiled with `-fprofile-use`.

The final production release is **not** this package. Do not publish these
binaries.

## What is instrumented

- `relinker.exe`
- `libpkgstream.dll`
- `libs/kyty_gpu.prx`
- all guest PRX libraries under `libs/` that were built with the profile
  runtime

The build uses Clang/LLD, libc++, Release, `-O3`, `-march=x86-64-v3` and
ThinLTO. The exact revision and options are in `training-info.json`.

## Run the training

1. Extract the whole package to a writable directory.
2. Double-click `run-training.cmd`, or run it from a Command Prompt.
3. Run a representative workload:
   - several different titles,
   - every graphics mode you care about,
   - at least 60 seconds per scene,
   - include menus, loading, gameplay, and a clean exit.
4. Exit the workload normally. `run-training.cmd` then writes
   `anykyty-pgo-profiles-<timestamp>.zip` beside itself.

Each run uses a fresh `profiles-<timestamp>` directory, so a previous run is
never merged twice.

You can also run your normal AnyKyty launcher/emulator from this directory with
`libs/` on its search path. The important part is that the process loads the
instrumented `libs/*.prx` and the instrumented `kyty_gpu.prx`.

If the workload is killed rather than exited, `kyty_gpu.prx` still writes a
profile every 10 seconds (`KYTY_PGO_WRITE_SECONDS`). Guest libraries write
their profiles when the process exits normally.

## Return the profiles

Return **only** `anykyty-pgo-profiles.zip` (the raw `.profraw` files). Do not
merge them, rename them, or edit them. The profiles are consumed with the
matching LLVM 20 `llvm-profdata`.

Before returning, run `run-abi-tests.cmd`. It executes the native Windows
SysV variadic ABI differential test and reports whether the guest calling
convention survives the cross-compiled wrapper path.

The final optimized build will use the same source revision, compiler, ISA
baseline and ThinLTO settings.

## Expected environment

- Windows 10 or newer, x64.
- A Vulkan-capable GPU and driver.
- The same runtime DLLs that are in `libs/` (`libc++.dll`,
  `libunwind.dll`). They are included in this package.
- Python 3 with Tkinter only if you use the bundled launcher.

## Troubleshooting

- No `profiles\*.profraw`: the workload did not load the instrumented
  libraries. Point it at this package's `libs/` directory.
- `libc++.dll` or `libunwind.dll` not found: run from the package directory,
  or add `libs\` to `PATH`.
- A crash during the workload: profiles written before the crash are still
  valid; return them. If there are none, exit the workload normally next time.
