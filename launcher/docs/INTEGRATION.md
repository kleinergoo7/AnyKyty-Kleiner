# Integration notes

The launcher is self-contained under `launcher/`. It does not modify the core
source tree. This page records the interfaces it consumes so a future core
change can be integrated without guessing.

## Tool and library paths

| Item | Auto-detection order | Advanced override |
|---|---|---|
| `relinker` | `ANYKYTY_RELINKER`, `<source>/build/core/relinker/relinker`, `<source>/core/relinker/relinker`, `PATH` | Relinker entry |
| `libpkgstream.so` | Advanced path, `ANYPS5_PKGSTREAM`, `ANYKYTY_LIBPKGSTREAM`, install/runtime layout, `<source>/runtime/libpkgstream.so`, build locations, `PATH` | libpkgstream entry |
| runtime `libs/` | `ANYKYTY_LIBS`, `<source>/build/core/libs/libs`, `<source>/runtime/libs`, `<source>/libs` | Runtime libraries entry |
| SELF helper | `ANYKYTY_UNWRAP_SELF`, `<source>/tools/unwrap_self.py`, `<launcher>/tools/unwrap_self.py`, `PATH` | SELF unwrap helper entry |

`<source>` is the optional "Core source tree" field. Nothing needs to be
installed system-wide. The runtime libraries are linked into the game profile
as `run/libs`; the link is created only if it does not exist and is never made
over a real directory.

## Input sources

The launcher now accepts three read-only sources through one preparation path:

| Source | Adapter | Launch environment |
|---|---|---|
| FPKG `.pkg` | `PkgStream` + `libpkgstream.so` | `ANYPS5_PKG`, `ANYPS5_PKGSTREAM` |
| ZArchive `.zar` | `ZarStream` calling `anykyty-tool` | `ANYPS5_APP0_ZAR` |
| extracted folder | `FolderStream` | `ANYPS5_APP0_ZAR_NONE=1`, staged `app0` |

`ZarStream` uses the Rust `anykyty-tool` helper (`zar-list`, `zar-read`,
`zar-extract`). The helper is built by `scripts/ci/build-rust-linux.sh` and is
resolved from `build-rust`, the source target directory, beside the launcher,
or `PATH`. The archive is read in place; only the executable, modules and
`sce_sys` are written.

## Executable preparation contract

The launcher uses the same two-step model as the project:

1. A decrypted, plain ELF is required by the relinker. If the streamed object
   starts with the SELF or fSELF magic (`0x1D3D154F` or `0xEEF51454`), the
   configured `tools/unwrap_self.py` must be available. Its interface is:

   ```text
   python3 unwrap_self.py <input.self> <output.elf>
   ```

   A non-zero exit or a non-ELF output is an error and is shown to the user.

2. The relinker is invoked as:

   ```text
   relinker --sce-module-path <work>/inputs \
            [--to-intel] [--registry] [extra relinker args] \
            -- <work>/inputs/eboot.elf <work>/app.elf.new
   ```

   `--to-intel` is selected automatically on an Intel CPU unless the Advanced
   setting overrides it. The launcher does not pass `--autorun`.

The output is verified by ELF magic and atomically moved to
`<profile>/run/app.elf`. A failed preparation leaves the previous executable
untouched. The relinker's generated `work/app0` tree (including converted
`*.guest.prx` modules) is merged into `<profile>/run/app0`. The full `sce_sys`
tree is staged into `<profile>/run/app0/sce_sys` because the runtime opens
those files through stdio; `_sd` save directories are created automatically.

## Shipped libpkgstream library

`libpkgstream.so` is built and shipped with the release from the source
included in the repository. It is part of the release install. The launcher
resolves a path from the Advanced field, `ANYPS5_PKGSTREAM`, the launcher
alias `ANYKYTY_LIBPKGSTREAM`, the install/runtime layout
(`runtime/libpkgstream.so`, `lib/libpkgstream.so`, or `libpkgstream.so` beside
the launcher), conventional source-tree runtime/build locations, or `PATH`.
Before use it verifies:

- the path exists and is a regular file,
- the file can be opened for reading,
- if an expected SHA-256 is configured, the full-file hash matches it.

The release artifact audited on 2026-12-02 had:

```text
sha256 93ae11c04f30075e2831f953c46f7130b8504b27a9190141673a33998cf025ca
```

A different hash is not automatically wrong; it may be the matching build for
another release revision. The UI distinguishes an optional expected-hash
mismatch (blocking) from a difference from the audited hash (warning with
evidence).

A missing library produces an actionable error that says the installation is
incomplete or broken and names the expected install/runtime path. The selected
FPKG is separately checked for regular-file status and readability before
launch.

## Direct package streaming

`libpkgstream.so` is used through this C ABI (from
`core/libs/prx/libc/include/pkgstream.h`):

```c
int pkg_stream_open(const char *path);
int pkg_stream_lookup(const char *path, uint32_t *handle, int *is_dir, uint64_t *size);
uint64_t pkg_stream_read(uint32_t handle, uint64_t offset, void *buffer, uint64_t length);
int pkg_stream_list_path(const char *path, pkg_stream_list_cb callback, void *user);
```

Paths are relative to the mounted package root (the same namespace the
emulator maps to `/app0`). The launcher:

- reads `sce_sys/param.json` first, then `sce_sys/param.sfo`;
- searches for an executable in a bounded, case-insensitive walk of the
  package root, preferring `eboot.bin`, `eboot.elf`, `eboot`, and `.elf`;
- reads only the first four bytes of candidates to detect ELF/SELF;
- streams only the selected executable and files directly in `sce_module`,
  `sce_modules`, or `prx`;
- never scans or extracts the rest of the package.

If the package layout changes, adjust `EXECUTABLE_NAMES`, `MODULE_DIRS`, or the
bounded search in `anykyty_launcher/pkgstream.py`. Do not add a full-extraction
fallback.

Each `PkgStream` instance loads a private copy of the library so the C
library's process-global state cannot cross game profiles. If the project ever
adds an explicit `pkg_stream_close` or an opener that can switch packages, the
private copy can be removed.

## Launch environment

The launcher builds the environment from the user environment, then profile
advanced overrides, then the preset and mandatory package variables. Mandatory
values win, so a saved override cannot point a profile at another package.

Mandatory for direct streaming:

```text
ANYPS5_PKG=<selected FPKG>
ANYPS5_PKGSTREAM=<libpkgstream.so>
```

Preset-derived settings use the documented runtime variables:

```text
APS5_OUTPUT_RESOLUTION=<width>x<height>
ANYPS5_UPSCALE=fsr|cmaa2|rcas        (omitted for off)
ANYPS5_FSR_SHARPNESS=<0.0-2.0>       (FSR only)
KYTY_ASYNC_PIPELINES=0|1|2
KYTY_SHADER_CACHE=0|1
KYTY_COMPILE_WORKERS=<1-16>
KYTY_MEMORY_BUDGET_MB=<MiB>
KYTY_PIPELINE_LIBRARIES=0|1
KYTY_TABLE_DESCRIPTOR_WRITES=0|1
KYTY_NATIVE_RT=0|1                  (omitted for auto)
KYTY_DEVICE_MEMORY_REPORT=0         (Polaris/RADV conditional only)
```

Input and logging:

```text
ANYPS5_INPUT_CONFIG=<generated or custom mapping>
ANYPS5_LOG_FILE=<profile log>
KYTY_PRINTF_DIRECTION=Console|Silent
```

The default working directory is `<profile>/run`, so `$ORIGIN/libs`,
`_PipelineCache`, `_FrameProfile`, and `anyps5-report.json` resolve there.

## Custom launch command

The default command is `{app_elf}`. It is split with `shlex` and each token is
formatted, so an absolute path with spaces remains one argument. Supported
placeholders:

```text
{app_elf} {pkg} {profile} {run_dir} {libpkgstream} {libs}
```

A wrapper such as `gamemoderun {app_elf}` works. There is no shell execution;
shell metacharacters are not interpreted.

## Report and frame-profile parsers

The launcher consumes two project outputs without modifying them:

1. `anyps5-report.json` (`run-report.md`): presentation FPS is
   `run.averageFps`, or `run.framesPresented / run.fpsWindowSeconds` when the
   average is absent. Shader counts come from `shaders.compiled`,
   `shaders.failed`, and `shaders.cacheHits`.
2. `_FrameProfile/<timestamp>/summary.json` or `frames.jsonl`
   (`THIRD_PARTY_KYTY.md`, "Live frame profile window"): rendered FPS is
   `summary.json`'s `fps`, or the number of complete (non-`"partial"`)
   `frames.jsonl` records divided by the time span. A `partial` line is never
   counted as a rendered frame.

The two numbers are intentionally not summed or compared as gameplay FPS.
If the project changes either format, update `anykyty_launcher/fps.py` and the
fixtures in `tests/test_fps.py`.

## Hardware detection hooks

Detection reads:

```text
/sys/bus/pci/devices/*/class
/sys/bus/pci/devices/*/vendor
/sys/bus/pci/devices/*/device
/sys/bus/pci/devices/*/driver
/sys/bus/pci/devices/*/mem_info_vram_total
/sys/bus/pci/devices/*/drm/card*/device/mem_info_vram_total
/proc/cpuinfo
/proc/meminfo
```

and optionally runs, read-only:

```text
lspci -Dnnk
nvidia-smi --query-gpu=name,memory.total,driver_version --format=csv,noheader,nounits
vulkaninfo --summary
vulkaninfo
```

`vulkaninfo` is never used in tests. `ANYKYTY_VULKAN_QUERY=off` or
`--no-vulkan-query` disables it. A missing query is not treated as a supported
configuration; the basis list says what was and was not confirmed.

The classification thresholds live in `anykyty_launcher/hardware.py`; the
preset policy lives in `anykyty_launcher/presets.py`. Hardware-family
conditionals (such as Polaris/RADV) are evaluated from the selected device and
driver and are off by default.

## Data directory and profile key

Default Linux data directory:

```text
$XDG_DATA_HOME/AnyKytyLauncher
~/.local/share/AnyKytyLauncher        (when XDG_DATA_HOME is unset or relative)
```

Override with `ANYKYTY_LAUNCHER_DATA` or `--data-dir`. The key is built from
title id, content version, and a sampled content fingerprint. Missing metadata
still produces a safe key. A corrupt `profile.json` or `launcher.json` is
reported and left in place; the launcher does not delete it.

## Tests

```sh
cd launcher
python3 -m unittest discover -s tests -v
```

The tests replace the package stream with an in-memory object, replace the
relinker and SELF helper with small local scripts, mock detection input, and
never start the emulator or any GPU workload.
