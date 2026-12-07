# AnyKyty Windows test build — GTA VI

This is a **test build**. It was built from `m2-capture-replay` on Ubuntu with
the llvm-mingw cross toolchain. The Windows runtime loads, opens the FPKG and
starts. Under Wine it now initializes Vulkan, creates the game window and runs
the present loop; the guest then hits an unhandled `0xc0000005` after the
window appears. Test it on real Windows before relying on it.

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
2. Double-click **Play GTA6.cmd**.
3. Choose the game's `.pkg`, an extracted game folder, or an `app0.zar`.
4. Wait while only the executable and bundled modules are streamed out of the
   package. The package itself is never modified or fully extracted.
5. The script writes `run-gta6.cmd` and starts `app.exe`; the log is
   `run.log` in the same folder.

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

`Play GTA6.cmd` asks for the `.pkg`, opens it read-only through
`libs\libpkgstream.dll`, streams only `eboot.bin` and the bundled modules,
runs `relinker.exe --windows`, and stages the small `app0/` metadata. The rest
of the game continues to be streamed from the original `.pkg`.

### 2. Extracted game folder

Drag a folder onto `Play GTA6.cmd`, or run:

```bat
Play GTA6.cmd "C:\Games\GTA6"
```

The folder should contain the extracted `eboot.bin`/`eboot.elf` and
`sce_module` (or `Media/Modules`) plus the `app0/` resources. The Windows
relinker creates `app.exe` and `app0\*.guest.prx`; no FPKG streaming is used.

The launcher copies the executable and modules into `work\inputs` and unwraps
SELF/fSELF containers there; it never modifies the game folder. If the wrapper
says `The input is a SELF container, not an ELF`, the build is older than this
fix.

### 3. Extracted folder with `app0.zar`

Put `app0.zar` beside the extracted `app0/` and use the folder mode. The
runtime reads `app0.zar` through ZArchive; the executable, `sce_module/` and
`sce_sys/` stay in `app0/`. A `.zar` alone is not runnable — it needs the
extracted executable and modules.

The archive root must be the **contents** of `app0/`:

```text
correct:  sce_sys/param.json, sce_module/..., ...
wrong:    app0/sce_sys/param.json, ...
```

Selecting any `.zar` makes the launcher inspect it first and write
`zar-diag.log`. If the archive is not a valid `app0.zar`, the launcher says why
and uses the extracted `app0/` instead when possible. To inspect an archive
without preparing a run, double-click **Check ZAR.cmd**.

## Manual commands

```bat
python\python.exe windows\prepare_gta6.py --pkg "D:\Games\GTA6.pkg"
python\python.exe windows\prepare_gta6.py --game-dir "C:\Games\GTA6"
python\python.exe windows\prepare_gta6.py --scan-only --pkg "D:\Games\GTA6.pkg"
```

Then run `run-gta6.cmd`.

## Troubleshooting

- **Error 126 / missing module**: keep the `libs` folder intact next to
  `app.exe`. It contains `libc++.dll`, `libunwind.dll`, `libwinpthread-1.dll`
  and the system `.prx` files. Do not put original PS5 `.prx` files in `libs`.
- **Error 193**: an original PS5 module was placed in `libs`; only the
  converted `.guest.prx` modules belong in `app0`.
- **Smart App Control / antivirus**: these unsigned executables may be blocked.
  Allow the extracted folder or turn Smart App Control off for testing.
- **Long paths**: use `C:\AnyKyty`; Windows still has a 260-character limit on
  some paths.
- **`[kyty-mirror] no mirror`**: the GPU/driver cannot provide the required
  sparse buffer; update the driver or use a supported NVIDIA/AMD GPU.
- **Out of memory / commit**: enlarge the page file and close other
  applications. The title may map up to 13.5 GiB of direct memory.
- **No window from SSH**: start it in the signed-in desktop session.
- **`relinker: The input is a SELF container, not an ELF`**: the launcher
  must unwrap `eboot.bin` before relinking. Use the current `prepare_gta6.py`
  and `launcher\anykyty_launcher\relinker.py`; the updated build stages and
  unwraps the executable and every SELF module automatically.
- **`app0.zar is not a readable ZArchive`**: run `Check ZAR.cmd` and send
  `zar-diag.log`. A ZIP/7z/FPKG renamed to `.zar` is not a ZArchive, and a
  `.zar` packed with an extra `app0/` prefix cannot be used as `app0.zar`.
- **Logs**: `prepare.log` (launcher decisions), `zar-diag.log` (archive and
  folder layout), `run.log` (the emulator's own log) and `console.log`
  (stdout/stderr). The first lines of `run.log` name the GPU and the mirror
  mode. Report them, the GPU, the driver and how far it reached.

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
