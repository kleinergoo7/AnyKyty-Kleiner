# Licensing hardening — SPIRV-Tools excision (KI-21)

Status: implemented arrangement summary for the KI-21 resolution recorded in
`THIRD_PARTY_NOTICES.md` (§KI-21) and `docs/KNOWN_ISSUES.md` (KI-21). This
document records *how* the excision is kept honest at runtime and in CI so a
future change cannot silently re-link Apache-2.0 SPIRV-Tools code into a
shipped binary. It does not change the linkage arrangement itself (that is
owned by the CMake integrator).

## Arrangement summary

- SPIRV-Tools v2025.5 (Apache-2.0) is **not linked into shipped binaries**
  (`kyty_gpu`, `kyty_gpu.prx`, `libSceAgcDriver.prx`). The project is
  GPL-2.0-only; combined distribution with Apache-2.0 code is the problem
  KI-21 resolved by excision.
- SPIRV-Tools remains in-tree as a submodule for **test/tool builds only**,
  gated behind `KYTY_TESTS_IN_PRX` (default OFF) in
  `core/kyty/CMakeLists.txt`. Only with that option ON do
  `SPIRV-Tools-opt`/`SPIRV-Tools-static` enter the `kyty_gpu` link
  (`KYTY_SPIRV_LINK_LIBS`) and the ThinLTO pre-link file list.
- The shipped build still *configures and compiles* the SPIRV-Tools archives
  (the `kyty_gpu_bundle` target depends on them so test/tool targets can use
  them), but they are not linked into the shipped pre-linked object.
  Compiling an unlinked archive into the build directory is not
  distribution; shipping it would be (see below).
- At configure time `core/kyty/cmake/PatchSpirvTools.cmake` writes patched
  copies of four SPIRV-Tools sources into the build directory
  (`redundancy_elimination.cpp`, `local_redundancy_elimination.cpp`,
  `val/validate_id.cpp`, `binary.cpp`). This is the Apache-2.0 §4(b)
  modified-files record, kept in `THIRD_PARTY_NOTICES.md`. The in-tree
  submodule sources under `3rdparty/SPIRV-Tools/` are unmodified.
  SPIRV-Tools ships no NOTICE file, so §4(d) is not triggered.
- glslang is built with `ALLOW_EXTERNAL_SPIRV_TOOLS=OFF`; it does not link
  the in-tree SPIRV-Tools into shipped binaries either (its optimizer hook
  is disabled with a configure-time note).

## Runtime validation without linking (no fake success)

`ValidateShaderSpirv` (`pipelineShaderDiagnostics.cpp`) previously called the
linked SPIRV-Tools validator and, after excision, was a no-op that logged
unavailability. It now preserves real offline validation through an
**external executable**, so shipped binaries contain no Apache-2.0 code while
debug validation remains actually available:

- Active only when `Config::ShaderValidationEnabled()` is true.
- Resolution (once per process): `$ANYKYTY_SPIRV_VAL` if set (a path, or a
  bare name searched on `$PATH`), else `spirv-val` on `$PATH`. The candidate
  must be a regular executable file.
- The SPIR-V module is written to a generated temp file under the emulator
  shader-log folder (`<shader_log_folder>/spirv-val-tmp/`, name = shader
  hash + pid + counter) and removed after the run.
- Invocation uses `posix_spawn` with a **fixed argv** — no shell anywhere, so
  no part of the input can inject commands:
  `spirv-val --target-env vulkan1.3 --uniform-buffer-standard-layout
  [--allow-offset-texture-operand] <tempfile>`, mirroring the pre-excision
  validator options (`SPV_ENV_VULKAN_1_3`, standard layout, maintenance8
  offset-texture allowance). Stdout/stderr are captured on a pipe.
- Exit code 0 → validation passed (the only path that means "validated").
- Non-zero/signal → fatal `EXIT` with the captured spirv-val diagnostics,
  exactly as the linked validator failure was fatal before excision.
- **No spirv-val found → honest one-time log and skip:**
  `SPIR-V validation unavailable (spirv-val not found; set
  ANYKYTY_SPIRV_VAL)` (plus a distinct one-time message when the env var is
  set but not executable, and when the temp dir/spawn itself fails; on
  non-POSIX platforms a one-time "unsupported on this platform" message).
  The API is `void`, so the log line is the honesty mechanism: absence of the
  line plus validation enabled means the external validator really ran.
  Unavailability is never reported as a validation pass.
- Known trade-offs vs. the linked validator: no in-process disassembly dump
  on failure (spirv-val's own diagnostics are logged instead), target env is
  fixed to Vulkan 1.3, and each validation is a subprocess call (validation
  is a debug feature; it is off by default).

Canonicalizer fallback reporting (`SpirvCanonical.cpp`): the in-tree fast
parser is the only parser in shipped binaries. When it cannot parse a
module, canonicalization is skipped for that module and a one-time log says
so plainly ("fast parser only, SPIRV-Tools fallback not linked into shipped
binaries … later failures not reported"). The previous message printed
`module.failure`, which the fast parser never sets (always empty) — removed
so the log never implies a cause it does not have.

## Regression check: `scripts/ci/check-shipped-spirv.sh`

Audits built binaries for SPIRV-Tools contamination. Exit 0 clean, 1
contamination, 2 usage error. Needs only binutils (`nm`, `objdump`,
`strings`); runs on the host and inside the noble chroot.

```sh
scripts/ci/check-shipped-spirv.sh <binary> [<binary> ...]
scripts/ci/check-shipped-spirv.sh --link-txt core/kyty/CMakeFiles/kyty_gpu.dir/link.txt <binary> ...
```

What it matches (narrowly, to avoid false positives from the emulator's own
SPIR-V vocabulary such as `*_SPV` shader blobs, the `Spirv` canonicalizer
namespace, or log prose mentioning SPIRV-Tools):

- symbol tables (defined **and** undefined): `nm`, `nm -D` (dynamic table of
  stripped binaries), `nm -C` (demangled `spvtools::…`) matching
  `spvtools`, `spvBinaryParse`, `spvBinaryToText`, `spvValidator[A-Z]`,
  `spvOptimizer`, `spvContext(Create|Destroy)`, `SpirvTools`;
- `DT_NEEDED` entries (`objdump -p`) naming a SPIRV-Tools library;
- embedded library/object file names (`strings`): `libSPIRV-Tools`,
  `SPIRV-Tools-(opt|static|link|diff|reduce|fuzz)` — stripped-binary
  fallback;
- optional `--link-txt <file>` audit of a CMake link line for the same
  patterns before linking ever happens.

### Proposed CI wiring (integrator-owned; not edited here)

Add one step to the existing build/publish pipeline, after the shipped
artifacts are built and before packaging, e.g. in the noble Linux build job:

```sh
scripts/ci/check-shipped-spirv.sh \
  --link-txt core/kyty/CMakeFiles/kyty_gpu.dir/link.txt \
  core/libs/libs/libSceAgcDriver.prx \
  core/kyty/libkyty_gpu.a
```

and the equivalent artifact paths in the Windows/package jobs. A failure
(exit 1) must block publication of that artifact set. Suggested secondary
guard: assert `KYTY_TESTS_IN_PRX=OFF` in the shipped build's CMake cache
next to the same step (the cache check catches the *intent*; the symbol
audit catches the *result* regardless of intent).

## Test-build distribution audit

Binaries that contain SPIRV-Tools (Apache-2.0) code today:

| Artifact | Contains SPIRV-Tools? | Why |
|---|---|---|
| Shipped `libSceAgcDriver.prx`, `kyty_gpu.prx`, `libkyty_gpu.a` (`KYTY_TESTS_IN_PRX=OFF`) | **No** — verified by symbol audit (see Verification) | Excision; validator is external-optional, canonicalizer is fast-parser-only |
| Test/tool builds with `-DKYTY_TESTS_IN_PRX=ON` (`kyty_gpu` link + pre-link include `SPIRV-Tools-opt`, `SPIRV-Tools-static`) | **Yes** | Explicit opt-in for in-PRX tests |
| `libSPIRV-Tools.a` / `libSPIRV-Tools-opt.a` in the build tree | Yes (they *are* SPIRV-Tools) | Built because `kyty_gpu_bundle` depends on them for test/tool targets; unlinked in shipped builds |
| Standalone `spirv-val`/`spirv-dis`/… built from `3rdparty/SPIRV-Tools` (scratch/tool builds) | Yes | Upstream tools; used only as local dev executables (e.g. the external validator above) |

Why test builds are acceptable unshipped: they are developer artifacts kept
in the build tree, never packaged. The excision's guarantee is about
*distribution*: GPL-2.0-only distribution must not convey Apache-2.0 code
without its licence terms, and this project elects not to combine them.

**Must never ship:**

- any binary built with `KYTY_TESTS_IN_PRX=ON` (including a
  `libSceAgcDriver.prx` produced by such a build — same file name, different
  contents; the symbol audit, not the name, decides);
- `libSPIRV-Tools*.a` archives or upstream `spirv-*` tool binaries built
  from the in-tree submodule, in any release/package artifact;
- any artifact for which `check-shipped-spirv.sh` exits 1.

If a test build ever needed distribution, it would have to ship with the
full Apache-2.0 licence text, the §4(b) modified-files notice, and a fresh
compatibility decision — i.e. a new KI-21-style review, not a flag flip.

## Verification (2026-12-09, this change)

- `kyty_gpu_bundle` rebuilt in the noble chroot under flock
  (`noble-linux-pristine`, sub-build `core/kyty`): compiles clean.
- `check-shipped-spirv.sh` PASS (exit 0) on the freshly built
  `libkyty_gpu.a` and on the shipped
  `noble-linux-pristine/core/libs/libs/libSceAgcDriver.prx`; also run
  inside noble with the same result.
- FAIL detection (exit 1) verified against (a) a test executable linked
  against the in-tree `libSPIRV-Tools.a` calling `spvContextCreate`
  (matches `spvContextCreate`, mangled `_ZN8spvtools…`, demangled
  `spvtools::…`, strings), (b) `libSPIRV-Tools.a` itself, and (c) a fake
  link line via `--link-txt`.
- External-validator runtime verified end-to-end with a stub harness around
  the real `ValidateShaderSpirv` and a real `spirv-val` built from the
  in-tree sources (scratch build, not shipped): valid module passes via
  `$ANYKYTY_SPIRV_VAL` and via `$PATH` lookup with the exact argv above
  (including `--allow-offset-texture-operand` when maintenance8 is on);
  bogus module → fatal `EXIT` carrying spirv-val diagnostics; spirv-val
  absent/invalid-env → one-time honest log, no failure; validation disabled
  → complete no-op; temp files cleaned up in all paths.

## CI wiring and test-build distribution audit (2026-12-10)

This section supersedes the "Proposed CI wiring" proposal above: the check
is now wired into CI, and the test-build distribution audit below was
re-derived from the build files and packaging code at
`109b39f4ba4fd1bd7483f3d2c6a3223fdddf5281`.

### What runs in CI now

| Workflow | Step | Runs when | Position |
|---|---|---|---|
| `.github/workflows/manual-linux.yml` (line 159) | `Audit shipped binaries for SPIRV-Tools (KI-21)` | `mode == 'full' && !dry_run` | After `Build`, before pkgstream configure/build, `Package compiled builds` and upload |
| `.github/workflows/release.yml` (line 107) | `Audit shipped binaries for SPIRV-Tools (KI-21)` | Linux matrix leg only | After `Build patched libraries (Linux)`, before `Package release files`, upload-artifact and the `publish` job (which `needs` the build job) |

Both steps are insertions only (triggers, permissions and all other steps
unchanged; verified by YAML-parse of every workflow plus diff inspection).
Each step, in order:

1. **Intent guard** — fails the job if either `build/CMakeCache.txt` or
   `build/core/kyty/CMakeCache.txt` contains `KYTY_TESTS_IN_PRX=ON` (any of
   `ON|TRUE|YES|1`). Catches the *intent* even before artifacts are looked at.
2. **Result audit** — requires the three shipped artifacts to exist
   (missing file = `::error::` + exit 1, fail-closed), then runs
   `scripts/ci/check-shipped-spirv.sh` on them; its exit 1 (contamination)
   or 2 (usage error) fails the job. No `continue-on-error` anywhere:
   ```sh
   ./scripts/ci/check-shipped-spirv.sh \
     build/core/libs/libs/libSceAgcDriver.prx \
     build/core/libs/libs/unpatched/libSceAgcDriver.prx \
     build/core/kyty/libkyty_gpu.a
   ```
   The patched PRX is what bundle packaging ships; the unpatched copy is
   the primary link output (`core/libs/CMakeLists.txt:168,254`) shipped by
   the non-bundle `*-unpatched-*` release archives; `libkyty_gpu.a` is the
   nested Kyty bundle the PRX links (`core/kyty/cmake/KytyBackend.cmake:95-102`).

Deliberately not used in CI: `--link-txt`. With the Ninja generator the
link lines live in `build.ninja`, which legitimately contains rules to
*build* the (unlinked, in shipped builds) SPIRV-Tools archives, so a text
grep there false-positives; the symbol/`DT_NEEDED`/`strings` audit on the
finished artifacts is the authoritative check. `--link-txt` remains
available for Makefile-style/local builds.

Cost: three linear binutils scans (`nm`/`nm -D`/`nm -C`, `objdump -p`,
`strings`), no build, no network — expected seconds, well under the
1-minute budget. Locally verified on test ELFs (clean `/bin/ls`-class
files pass in ~0.1–0.2 s; a synthetic object with an undefined
`spvContextCreate` reference and a strings-fake both fail with exit 1);
`check-shipped-spirv.sh` itself needed no bugfix and is unchanged.

`offline-checks.yml` was intentionally left alone: its lavapipe build is a
test build (`BUILD_TESTING=ON`), never packaged, and no workflow anywhere
sets `KYTY_TESTS_IN_PRX` (grep over `.github/workflows/` finds only the
new guard). The shipped-artifact gate belongs on the workflows that
package and publish.

### Which artifacts contain SPIRV-Tools when `KYTY_TESTS_IN_PRX=ON`

Mechanism: the nested Kyty build links `SPIRV-Tools-opt` +
`SPIRV-Tools-static` into `kyty_gpu` (`core/kyty/CMakeLists.txt:344-353`),
puts them in the ThinLTO pre-link file list (`:426,462`), and the Windows
DLL variant links them explicitly (`:501`, `kyty_gpu_dll` →
`kyty_gpu.prx`). The outer build forwards the flag to the nested configure
(`core/kyty/cmake/KytyBackend.cmake:134`, `KytyDll.cmake:71`) and declares
its own option (`core/libs/prx/libSceAgcDriver/CMakeLists.txt:156`).

| Artifact (build-tree paths) | Contains SPIRV-Tools with `ON`? | Why |
|---|---|---|
| `build/core/kyty/libkyty_gpu.a` (ThinLTO: wraps `kyty_gpu_prelinked.o`; non-ThinLTO: the `kyty_gpu` static archive) | Link-line yes; pulled objects where referenced (test TUs reference `spvtools::` APIs) | `:347-349,426,458-466` above |
| `build/core/kyty/kyty_gpu_prelinked.o` | Same content as the archive above (intermediate) | `:456-467` |
| `build/core/libs/libs/libSceAgcDriver.prx` **and** `.../libs/unpatched/libSceAgcDriver.prx` (same link, patched copy made from it) | Yes | ThinLTO: via contaminated `libkyty_gpu.a`. Non-ThinLTO: explicit by-path links (`libSceAgcDriver/CMakeLists.txt:86-90`). Plus test TUs compiled into the PRX: `KytyShim/tools/ComputePipelineReplayDriver.cpp` (`:318-321`) and, on Linux non-DLL, many `KytyShim/tests/*.cpp` via `target_sources(libSceAgcDriver …)` in `KytyShim/tests/CMakeLists.txt` |
| `build/core/kyty/kyty_gpu.prx` → `build/core/libs/libs/kyty_gpu.prx` (Windows DLL layout only) | Yes | `kyty_gpu_dll` links `${KYTY_SPIRV_LINK_LIBS}` (`core/kyty/CMakeLists.txt:501`) |
| Test executables defined in `core/libs/prx/libSceAgcDriver/KytyShim/tests/CMakeLists.txt` (added only when `BUILD_TESTING && KYTY_TESTS_IN_PRX`, `libSceAgcDriver/CMakeLists.txt:233-235`; ~180 `add_test_executable` call sites, incl. WIN32/Linux alternative branches) | Link-line yes — directory-level `link_libraries(libSPIRV-Tools-opt.a, libSPIRV-Tools.a)` (`KytyShim/tests/CMakeLists.txt:5-7`) applies to every target defined there; symbol containment follows the references each test actually makes | e.g. `kyty_shim_pm4_shader_registers_tests`, `kyty_shim_half_fallback_tests`, `kyty_shim_thin_execute_tests`, `kyty_shim_frame_profile_tests`, `kyty_shim_cfg_dominance_tests`, `kyty_shim_cross_queue_label_order_tests`, … |
| Other tools/executables linking `Kyty::gpu` (archives above) or the PRX, when built in the same tree: `kyty_rt_probe`, `kyty_variant_bench`, `kyty_shim_system_content_tests`, `kyty_shim_memory_tests`, `kyty_compute_pipeline_replay`, `agc_frame_replay` (EXCLUDE_FROM_ALL tools, `libSceAgcDriver/CMakeLists.txt:121,178,322,348`) | Inherit whatever the archives/PRX they link carry | Same-tree inheritance; per-binary verdict is `check-shipped-spirv.sh` |
| `build/core/kyty/3rdparty/SPIRV-Tools/source/libSPIRV-Tools.a`, `.../source/opt/libSPIRV-Tools-opt.a` | Yes — they *are* SPIRV-Tools (built in every configure, incl. shipped ones, as `kyty_gpu_bundle` dependencies; unlinked when `OFF`) | Paths as linked at `libSceAgcDriver/CMakeLists.txt:88-89` |
| Upstream `spirv-val`/`spirv-dis`/… tools | **Not built by this build tree** (`SPIRV_SKIP_EXECUTABLES=ON`, `core/kyty/CMakeLists.txt:72`); only scratch/third-party builds produce them | — |
| glslang's own `SPIRV` library / `glslangValidator` | Not SPIRV-Tools (`ALLOW_EXTERNAL_SPIRV_TOOLS=OFF`, `:85`); intentionally not matched by the audit pattern | — |

For any individual `ON`-build binary, "contains" is decided by running
`check-shipped-spirv.sh` on it (exit 1 = contaminated), not by name or by
link-line alone, because static-archive members are pulled only when
referenced.

### Packaging/release audit (grep evidence, 2026-12-10)

Reproduce with:
`grep -E 'SPIRV|KYTY_TESTS_IN_PRX|check-shipped' tools/package_release.py scripts/ci/package*.sh scripts/ci/validate-artifacts.sh .github/workflows/release.yml .github/workflows/manual-*.yml`
(before this change: no matches except the informational, `|| true`
build.ninja grep at `manual-linux.yml:129`).

- **`tools/package_release.py`** — zero SPIRV/test/check references. What
  it ships is a *name-based allowlist*: patched PRXs are
  `(build/core/libs/libs).glob("*.prx")` filtered to the expected names
  derived from `core/libs/prx/*` (`:280-286`), the unpatched set uses the
  same expected names from `libs/unpatched/` (`:336`), plus runtimes
  (mimalloc/Tracy/Windows+Linux C++ runtimes, `:315-335,388-389`),
  `relinker` (`:353`), bundle-only `pkgstream` + Rust helper + launcher/
  docs (`:366-389`), and the Windows-bundle `kyty_gpu.prx`
  (`build/core/libs/libs/kyty_gpu.prx`, `:372-374`). The only `.a` files
  ever included are Windows **import** libraries from the
  `release-implibs.txt` manifest under `libs/implib/` (`:338-352`) —
  never `libkyty_gpu.a`, never a `libSPIRV-Tools*.a`, never a test
  executable. **Caveat that motivates the CI step:** the allowlist is by
  filename, so a contaminated same-named `libSceAgcDriver.prx` /
  `kyty_gpu.prx` produced by an `ON` build *would* be packaged. The
  packager has no content guard; the CI symbol audit in front of it is
  the enforcement.
- **`scripts/ci/package.sh`** — thin wrapper: Rust helper build, then
  `package_release.py --bundle` for Linux. No SPIRV/test references.
- **`scripts/ci/package-windows.sh`** — local quickstart assembler, not
  used by any workflow (workflows call `package_release.py` directly).
  It copies `$NATIVE_DIR/libs` recursively (`cp -a`, `:52`), so it
  conveys whatever PRX/`.a` files an operator's native dir contains; no
  SPIRV/test name is referenced, but there is likewise no content check.
  Operator responsibility (see residual gaps).
- **`scripts/ci/validate-artifacts.sh`** — post-packaging checksum and
  archive-contents check (relinker/PRX count/pkgstream/launcher/docs).
  No symbol audit; not enforcement.
- **`release.yml` publish job** — verifies the exact expected asset
  *names* and draft provenance only. Content enforcement therefore has
  to (and now does) happen in the build job, before packaging/upload.

Conclusion: no packaging or release script references any SPIRV-Tools
archive, test executable, or `KYTY_TESTS_IN_PRX=ON` artifact by name; the
only path by which SPIRV-Tools code could reach a release was a
same-named shipped PRX from a misconfigured build, which the new CI steps
now block on Linux before packaging.

### Must never ship (consolidated)

- Any artifact from a build tree configured with `KYTY_TESTS_IN_PRX=ON`:
  `libkyty_gpu.a` / `kyty_gpu_prelinked.o`, patched **and** unpatched
  `libSceAgcDriver.prx`, Windows `kyty_gpu.prx`, and every
  `KytyShim/tests` executable / inheriting tool listed above — including
  the same-named shipped files; the symbol audit, not the name, decides.
- `libSPIRV-Tools.a` / `libSPIRV-Tools-opt.a` (and `libSPIRV-Tools-shared`
  if ever built), the patched-source copies under
  `build/core/kyty/3rdparty/SPIRV-Tools/patched/`, and upstream `spirv-*`
  tool binaries from scratch builds, in any release/package artifact.
- Any artifact for which `scripts/ci/check-shipped-spirv.sh` exits 1.
- Test executables from an `ON` tree even where no SPIRV-Tools symbol
  happens to be pulled: they are link-line contaminated and test-only
  by construction.

### Enforcement chain and residual gaps

Enforced on Linux shipped artifacts: configure-intent guard (both CMake
caches) + result audit (symbols/`DT_NEEDED`/strings on patched PRX,
unpatched PRX and `libkyty_gpu.a`), fail-closed on missing artifacts,
placed before packaging/upload in `manual-linux.yml` and before
packaging/upload/publish in `release.yml`. A contamination or a stray
`-DKYTY_TESTS_IN_PRX=ON` in a shipped configure fails the job and no
artifact is published from that run.

Residual gaps, explicitly not covered by this wiring:

- **Windows:** the `release.yml` Windows leg, `manual-windows.yml` and
  `kyty_gpu.prx` in the Windows bundle get no symbol audit — the check
  script is ELF-oriented (`nm`/`objdump -p` `DT_NEEDED`) and was not
  validated on MinGW PE/COFF (stripped PE symbol tables make the
  `strings` fallback the only signal). Windows currently relies on the
  default-OFF configure that no workflow overrides (intent only, no
  result audit). Follow-up: validate a PE-appropriate audit (GNU
  `nm`/`objdump` on PE, or audit pre-strip intermediates) and wire it
  into the Windows packaging jobs the same way.
- **Local packaging scripts** (`package.sh`, `package-windows.sh`,
  `local-ci.sh package`) bypass the CI steps. Before using artifacts
  from any local build for distribution, run the same
  `check-shipped-spirv.sh` command as in the CI steps above.
