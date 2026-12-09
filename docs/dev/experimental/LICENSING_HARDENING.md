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
