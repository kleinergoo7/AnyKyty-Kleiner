# Four-toolchain evidence — 2026-12-08

Status: **all four supported builds have a complete pass: Linux Clang, Linux
GCC, Windows LLVM-MinGW, and Windows GCC (non-LTO).** Windows artifacts were not
executed; no Wine/Proton/Winelib/VM was used. Relinker-only builds are not
counted as full passes. Separate debug-symbol packaging is still pending; the
Windows GCC build is a portability build, not the shipped Windows artifact.

The builds are not all at one revision. The Linux Clang tree was rebuilt at
`407ff7a97b` (documentation commit; product source `ef21edba`). Linux GCC and
win-llvm are the earlier `1b0b6e9` full builds and therefore do not contain the
EXECZ change. The win-gcc tree is at `20c03238f3` (product source `ef21edba` plus the test
and documentation commits). Treat the four-build gate
as complete for compile/link/static validation at those recorded revisions;
rebuild Linux GCC/win-llvm before claiming the EXECZ fix in them. The recorded
build caches have an empty LLVM PGO profile, so this evidence claims ThinLTO,
not PGO application.

| Build | Revision | LTO/PGO |
|---|---|---|
| Linux Clang | build `407ff7a97b`; product source `ef21edba` | ThinLTO on; PGO profile empty in the recorded cache |
| Linux GCC | `1b0b6e9` | GCC LTO on |
| win-llvm | `1b0b6e9` | ThinLTO on; PGO profile empty/off in the recorded cache |
| win-gcc | `20c03238f3`; product source `ef21edba` | non-LTO; Kyty GPU Clang subproject, stale PGO profile |

The `-dirty` strings in some revision headers come from the documented
`3rdparty/jxrlib`/`tracy` build patches, not the runtime sources.

## Linux Clang/LLD/libc++ (production, native)

- Build root: `$HOME/arch-work/noble-linux-pristine`
  (in-chroot `/work/linux-pristine`), Ubuntu 24.04, Clang 20.1.2, libc++, LLD.
- Full build: `ninja -j8` completed; final incremental at the revision above
  completed.
- Log: `/tmp/opencode/full-linux-clang-final4.log`.
- Artifacts / SHA-256:
  - `$HOME/arch-work/noble-linux-pristine/core/relinker/relinker`
    `8c9fbd2ab0f0d1f239eed7d6042bfbff3cf953be6493b99f17baba98022c8a04`
  - `.../core/libs/libs/unpatched/libkernel.prx`
    `5ab352d016c421bc58abc67f034fb93674c6894dd68e8a32fe852ba4cc02578f`
  - `.../core/libs/libs/unpatched/libc.prx`
    `5ff872c0b2657c91d408789ebc92a62d0190ca8cbbebc6ece5ecef117332d3a7`
  - `.../core/libs/libs/unpatched/libSceAgcDriver.prx`
    `faa9b75e4f078002ad56e62e04ff9b45a779eae72d7d90c1d646f13d054ac03e`
  - `.../core/libs/libs/unpatched/libSceVideoOut.prx`
    `efc4ea598b28964749d930ccd1da3557fd4bf9345f647401ad399341efe014f9`

## Linux GCC/GNU ld/libstdc++ (portability, native)

- Build root: `<data-disk>/anykyty-builds/linux-gcc` (GCC 16.2.1), Release/O3,
  `x86-64-v3`, generic tuning, full LTO for product libraries.
- Full build: `scripts/ci/matrix.sh build linux-gcc --jobs 8` completed
  (6116/6116; final incremental 3452/3452 at the revision above).
- Logs: `/tmp/opencode/full-linux-gcc8.log`,
  `/tmp/opencode/full-linux-gcc-final.log`.
- GCC full LTO required four retention fixes, not feature exclusions:
  - `Aps5ReturnSavesVectors` in `libkernel/System/src/Exception.cpp` is `used`;
  - `RegisterContext.cpp` and `StandardStreams.cpp` in `libc` are compiled with
    `-fno-lto`, because GCC's LTO plugin does not carry their global-asm
    register capture/aliases;
  - test executables are compiled with `-fno-lto` (link stays LTO) so global
    asm fixtures in tests link reliably; product libraries keep LTO.
- Artifacts / SHA-256:
  - `core/relinker/relinker`
    `a81074e066433b293f156818da9badfa3d4d648309525d0fcfb497f5145bd3fc`
  - `core/libs/libs/unpatched/libkernel.prx`
    `426b0a8cba0c98d06fd6f06453d692759fe2d0a0a9dd256406868e2e2c433d79`
  - `core/libs/libs/unpatched/libc.prx`
    `6f3454a2ad6c53838ee4ea4443c63b0c5d77df18183d8680c23b823a986e9247`
  - `core/libs/libs/unpatched/libSceAgcDriver.prx`
    `94a57ce6daa38cf3d411183779a27dbb61ae87b23c4ebfb2830a359c7c200ca4`
  - `core/libs/libs/unpatched/libSceVideoOut.prx`
    `6d1784247d773c4e2a4cfddf3418322c95b886c5a84fea8ba8e6a7cf98a0dfd4`
- `file` reports `with debug_info`; the producer strings name Fedora's static
  `libstdc++` archive (the executable links it statically). The project flags
  contain no `-g`; the DWARF is distribution runtime data.

## Windows LLVM-MinGW/LLD/libc++ (full build, compilation/static only)

- Build root: `<data-disk>/anykyty-builds/win-llvm` (LLVM-MinGW 20.1.2 UCRT).
- Commands: `scripts/ci/matrix.sh build win-llvm`; explicit
  `libSceAgcDriver`/`libSceVideoOut` targets (they are `EXCLUDE_FROM_ALL`).
- Full default build completed; final incremental at the revision above.
- `scripts/ci/matrix.sh static win-llvm`: 22 PE artifacts checked for COFF
  headers, imports, exports and unwind metadata. No execution.
- Logs: `/tmp/opencode/win-llvm-final4.log`,
  `/tmp/opencode/win-llvm-static-final4.log`.
- Artifacts / SHA-256:
  - `core/relinker/relinker.exe`
    `c14da5d31b74072eeb87b3c01b20b8e0a7d8430178dd6106c97310bde757ecf4`
  - `libkernel.prx`
    `ce9301d7052afcd9345ea987e4097b2181fc7d2e0b3d11099fd7aecbddaf5371`
  - `libc.prx`
    `9210ac6dc8443f9884992f36b664298776b3c949a4e0fab5371833f3948630dc`
  - `libSceAgcDriver.prx`
    `f6ebbb577619e1f5b70a04e9def0b116f9284b345f863a56851854f4626c466b`
  - `libSceVideoOut.prx`
    `65af70fb59dca0cf0f889b72685005072a03b8521fe78b200b29e66186d7d1db`
- `.debug_info` is present from MinGW CRT startup objects (`ucrtexe.c`); the
  project objects carry no project `-g`. Earlier “no debug info” wording was
  wrong.

## Windows GCC MinGW-w64/GNU ld/libstdc++ (full non-LTO build)

Status: **full guest build completed**; compilation/static only. See
[WIN_GCC_EVIDENCE.md](WIN_GCC_EVIDENCE.md) for the full command and artifact
manifest.

- Linux-hosted DWARF MinGW-w64 GCC 15.2.0, GNU ld/ar 2.46.0.20260210.
- Repo toolchain `cmake/toolchains/mingw-w64-x86_64-dwarf.cmake`;
  `MINGW_GCC_ROOT` exported for the whole build (ExternalProject included).
- `ANYPS5_LTO=OFF` for the GCC guest build; root build has no `-flto`.
  Both production LLVM toolchains keep ThinLTO; the recorded build caches have an empty PGO profile, so no PGO application is claimed here.
- Result: full default target exit 0; 413 patched/413 unpatched PRX, 2762 test
  executables, `relinker.exe`, `libkyty_gpu.a`.
- Static check: 415 artifacts checked (relinker, ABI executable, all unpatched
  PRX) with `llvm-readobj`/`llvm-objdump`, 0 failures. No execution.
- Key hashes (patched `core/libs/libs`):
  relinker `c655ffd7…`, libkernel `51669558…`, libc `07e3a6b0…`,
  libSceAgcDriver `7ffc5d08…`, libSceVideoOut `0a2e5774…`, ABI
  `8eb2e0e4…`.
- GCC LTO remains affected by GNU ld's PE export-symbol type check; this build
  does not use LTO. The earlier Fedora 16.2.1 full-configure failure is
  superseded by the DWARF toolchain.

## Windows ABI static gate

`scripts/ci/windows-abi-static.sh` compiles both ABI sources with each Windows
compiler, emits LLVM IR and GCC assembly, and checks COFF headers,
imports/exports, unwind metadata and SysV register capture. It never executes a
Windows binary. It probes the DWARF unwind model and adds
`-fno-asynchronous-unwind-tables` only when the compiler selects it.

Final revision `1b0b6e9`:

| Compiler | Flags | Executable SHA-256 |
|---|---|---|
| Fedora GCC MinGW 16.2.1 | SEH path | `d154a94dac53c8f65af9ae543e4a7e4beb05aae732d7c7ddaad6e83988a50e15` |
| LLVM-MinGW 20.1.2 | libc++ | `dfcd150da20b12c9df6c81015df20c75d003b87324141773f406eae4d3245952` |
| DWARF GCC 15.2.0 | `-fno-asynchronous-unwind-tables` | `e76f651993a36acca3e092dc754f4dc32a728f33d48481f2aeb4e45093fd8efe` |

PE hashes are build-time-specific because PE timestamps are not deterministic;
the source revision and build-info are recorded with them.

## Gaps

- Windows GCC is a complete non-LTO portability build, not a shipped Windows
  artifact. GCC LTO and Windows packaging remain out of scope.
- Separate debug symbols are produced by the packaging `--split-debug` step;
  the build trees here are not packaged.
- Windows runtime validation (SEH and generated wrappers) is deferred by
  design.


## Final one-revision builds — `fe0dfcc96e1b`

All four build trees were incrementally rebuilt from `fe0dfcc96e1b`:

| Build | Artifacts | Key hashes |
|---|---|---|
| Linux Clang | full 413 PRX, 2770 test binaries | relinker `1af2e574…`, libSceAgcDriver `72bb764d…`, libkernel `4a562fee…`, libc `71734987…`, libSceVideoOut `e0af040a…` |
| Linux GCC | full 413 PRX, 2770 test binaries | relinker `07f8a1ad…`, libSceAgcDriver `56e4609e…`, libkernel `2bc09bb3…`, libc `49276712…`, libSceVideoOut `42a923ee…` |
| win-llvm | DLL/host build with 18 PRX (5 PE static checked); **not** the 413 guest PRX set | relinker `445c389a…`, libkernel `b89898c5…`, libc `a20e6139…` |
| win-gcc non-LTO | full 413 PRX, 2763 tests; 415 targeted static pass | relinker `496be057…`, libSceAgcDriver `da88883b…`, libkernel `0e4786e2…`, libc `36d47c17…`, libSceVideoOut `01f20ba6…` |

The win-llvm tree is a DLL/host configuration and does not produce the 413
guest PRX set; treat the four-build gate as **three full guest builds plus the
win-llvm host/DLL build**, not four identical guest sets. The LLVM PGO profiles
are empty in these caches; no PGO application is claimed. Windows binaries were
not executed.
