# AnyKyty Windows test build — GTA VI

This is a **test build**. It was built from `m2-capture-replay` on Ubuntu with
the llvm-mingw cross toolchain. The launcher is a single self-contained Rust
executable; it needs no Python, .NET or PowerShell installation. The Windows
runtime loads, opens the FPKG and starts. Under Wine it now initializes Vulkan,
creates the game window and runs the present loop; the guest then hits an
unhandled `0xc0000005` after the window appears. Test it on real Windows before
relying on it.

No game data, keys or FPKG are included. You must own the game and provide the
`.pkg` (or an extracted copy).

## Requirements

- Windows 10/11 x64, CPU with x86-64-v3.
- Vulkan GPU with `sparseBinding` and `sparseResidencyBuffer`.
  NVIDIA and AMD Windows drivers are supported; Intel is not guaranteed.
- Current GPU driver (Vulkan runtime comes with it).
- Enough page file / commit for the game's direct memory and the 40 GiB
  segmented guest mirror. Close other memory-heavy applications.
- Run from an interactive desktop, not an SSH/session-0 session.
- Extract to a short, writable path such as `C:\AnyKyty`. Do not use
  `C:\Program Files`; avoid a path with spaces or non-ASCII characters.

## One-click GTA VI

1. Copy the whole folder to `C:\AnyKyty`.
2. Double-click **AnyKyty.exe**.
3. Choose the game's `.pkg`/`.zar`, an extracted game folder, or drag a folder
   onto the executable.
4. Wait while only the executable, bundled modules and `sce_sys` metadata
   (including trophy data) are streamed or extracted. The game data is never
   fully extracted.
5. AnyKyty starts `app.exe` directly; the log is `run.log` in the same folder.
   A console window shows preparation progress and stays open while the game
   runs; keep it open. Do not start a second AnyKyty instance at the same time.

The default profile is conservative for both NVIDIA and AMD:

```text
ANYPS5_FULLSCREEN=windowed
KYTY_ASYNC_PIPELINES=0
KYTY_GUARD_PIXEL_LOOPS=16384
KYTY_GUEST_MIRROR=0
KYTY_GUEST_MIRROR_MAX_MIB=1024
KYTY_MEMORY_BUDGET_MB=4608
KYTY_NATIVE_RT=0
KYTY_PIPELINE_LIBRARIES=0
KYTY_SHADER_CACHE=0
KYTY_SHADER_VALIDATION=1
```

## Supported inputs

### 1. FPKG `.pkg` (recommended)

AnyKyty asks for the `.pkg`, opens it read-only through
`libs\libpkgstream.dll`, streams only `eboot.bin` and the bundled modules,
runs `relinker.exe --windows`, and stages the small `app0/` metadata. The rest
of the game continues to be streamed from the original `.pkg`.

### 2. Extracted game folder

Drag a folder onto `AnyKyty.exe`, or run:

```bat
AnyKyty.exe "C:\Games\GTA6"
```

The folder should contain the extracted `eboot.bin`/`eboot.elf` and
`sce_module` (or `Media/Modules`) plus the `app0/` resources. The Windows
relinker creates `app.exe` and `app0\*.guest.prx`; no FPKG streaming is used.

The launcher copies the executable and modules into `work\inputs` and unwraps
SELF/fSELF containers there; it never modifies the game folder. If the wrapper
says `The input is a SELF container, not an ELF`, the build is older than this
fix.

Folder mode also copies the selected `app0/` tree into the AnyKyty folder so the
runtime can read the extracted resources. For a large game that needs hundreds
of GB of free disk. Use the `.pkg` or `.zar` input to avoid that copy.

### 3. `app0.zar`

Select `app0.zar` in AnyKyty, or put it in the game folder and choose the
folder. If `eboot.bin`/`sce_module` are not already on disk, AnyKyty extracts
only those and the `sce_sys` metadata (including trophy data); the large
`.rpf`/`.ttpf` data stays in the archive. The archive is opened in place through `ANYPS5_APP0_ZAR`; when selected
explicitly its name does not matter and it is not copied. Folder auto-detection
looks for `app0.zar`.

The archive root must be the **contents** of `app0/`:

```text
correct:  sce_sys/param.json, sce_module/..., ...
wrong:    app0/sce_sys/param.json, ...
```

AnyKyty writes `zar-diag.log` when it inspects a `.zar`; `AnyKytyCheck.exe`
writes it without preparing a run. To inspect an archive, double-click
**AnyKytyCheck.exe**.

## Manual commands

```bat
AnyKyty.exe prepare --pkg "D:\Games\GTA6.pkg"
AnyKyty.exe prepare --game-dir "C:\Games\GTA6"
AnyKyty.exe prepare --zar "D:\Games\GTA6\app0.zar" --game-dir "D:\Games\GTA6"
AnyKyty.exe diag --zar "D:\Games\GTA6\app0.zar" --game-dir "D:\Games\GTA6" --output "D:\Games\GTA6\zar-diag.log"
AnyKyty.exe unwrap "eboot.bin" "eboot.elf" --verbose
```

AnyKyty launches `app.exe` directly. For a manual prepare and launch, add `--run`.

## Troubleshooting

- **Error 126 / missing module**: keep the `libs` folder intact next to
  `app.exe`. It contains `libc++.dll`, `libunwind.dll`, `libwinpthread-1.dll`
  and the system `.prx` files. Do not put original PS5 `.prx` files in `libs`.
- **Error 193**: an original PS5 module was placed in `libs`; only the
  converted `.guest.prx` modules belong in `app0`.
- **SmartScreen / antivirus**: the executables are unsigned. If Windows says
  "Windows protected your PC", choose **More info -> Run anyway**. If the ZIP
  was downloaded, right-click it -> **Properties** -> **Unblock** before
  extracting. Do not disable Smart App Control unless you accept that risk.
- **Long paths**: use `C:\AnyKyty`; Windows still has a 260-character limit on
  some paths.
- **`[kyty-mirror] no mirror`**: the GPU/driver cannot provide the required
  sparse buffer; update the driver or use a supported NVIDIA/AMD GPU.
- **Out of memory / commit**: enlarge the page file and close other
  applications. The title may map up to 13.5 GiB of direct memory.
- **No window from SSH**: start it in the signed-in desktop session.
- **`relinker: The input is a SELF container, not an ELF`**: use the current
  `AnyKyty.exe`; it unwraps the executable and every SELF module before
  relinking.
- **`reading /app0/sce_sys/... in app0.zar not implemented`**: the title opens
  `sce_sys` files through stdio, so those files must be on disk. v0.2.4 extracts
  the full `sce_sys` tree, including `trophy00.ucp`; older builds skipped files
  over 1 MiB. Re-prepare with v0.2.4, or extract `sce_sys` next to `app0.zar`.
- **`not a readable ZArchive`**: run `AnyKytyCheck.exe` and send
  `zar-diag.log`. A ZIP/7z/FPKG renamed to `.zar` is not a ZArchive, and a
  `.zar` packed with an extra `app0/` prefix cannot be used as `app0.zar`.
- **Save data**: the launcher creates the two GTA VI save directories under
  `_sd` automatically. If they are missing, create `_sd\SAVEDATAPlayer` and
  `_sd\SAVEDATASettingsProfileSettings`.
- **Logs**: `prepare.log` (launcher decisions), `zar-diag.log` (archive and
  folder layout), `run.log` (the emulator's own log), `console.log`
  (stdout/stderr), and `error.log` (a short crash summary written when the game
  exits with an error). The first lines of `run.log` name the GPU and the mirror
  mode. Report them, the GPU, the driver and how far it reached.
- **Intel CPUs**: the launcher checks the CPU and automatically relinks with
  `--to-intel` when the host lacks an instruction the title uses. Set
  `ANYKYTY_TO_INTEL=1` to force this or `ANYKYTY_TO_INTEL=0` to disable it.

## Building the Windows quickstart on Ubuntu

```bash
./scripts/ci/build-rust-windows.sh
./scripts/ci/package-windows.sh --native-dir "$WINDOWS_BUILD" --version v0.2.2
```

The build machine needs Rust, the `x86_64-pc-windows-gnu` target and the
MinGW-w64 compiler. The end user needs none of these; `AnyKyty.exe` is statically
linked and the release contains no Python or PowerShell.

A developer-only winelib build can compile the Windows `pkgstream` source as a
native Linux ELF for API-level testing; see
[Winelib developer build](docs/dev/WINELIB.md).

## Known limits of this test build

- The M1 runtime validation is still outstanding: the standard profile can hit
  the pre-existing runaway pixel/compute loops. `KYTY_GUARD_PIXEL_LOOPS=16384`
  is the documented diagnostic workaround, not a fix.
- The Wine smoke test opens the FPKG, prepares/relinks the executable,
  initializes Vulkan, creates the window and starts the present loop. Wine's
  1 TiB pagefile-backed section is replaced by file-backed direct-memory
  sections when the pagefile cannot be committed. The guest then hits an
  unhandled `0xc0000005` after the window appears. Real Windows continues to
  use the pagefile; that path is what this build is for.
- The Windows backend is less tested than Linux.
- No game data, keys or saves are included.
