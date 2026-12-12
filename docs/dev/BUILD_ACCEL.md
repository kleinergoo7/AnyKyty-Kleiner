# Build acceleration: dependency-precise PRX incremental builds

Status: implemented (CMake + `scripts/build_fast.sh`), **not yet measured on
the noble build tree** — see "Measurement barrier" below. No production
target semantics change for clean builds; the escape hatch is
`-DANYPS5_PRX_LINK_DEPENDS_NO_SHARED=OFF`.

## Root cause (evidence)

Wave builds rebuilt every guest PRX although only a handful of translation
units changed. `wave26-build36.log`
(`/mnt/hdd/anykyty-test/phase8-20261208/integration/wave26-build36.log`),
verified by counting:

| Wave36 (`libs`, 844 planned edges) | Count |
|---|---|
| `Building CXX` | 9 |
| `Linking CXX shared library core/libs/libs/unpatched/*.prx` | 413 |
| `Patching NIDs` | 413 |

Ninja graph inspection in `/home/reng/arch-work/noble-linux-pristine`
(bind-mounted as `/work/linux-pristine` in noble) shows three mechanisms,
in decreasing impact:

### 1. Every PRX link edge implicitly depends on `libc.prx` and `libkernel.prx`

Every module in `core/libs/CMakeLists.txt` links
`PRIVATE libkernel PUBLIC libc` (libkernel: `PUBLIC libc`). CMake therefore
puts both unpatched libraries on **every** link edge as implicit (`|`)
inputs. From `ninja -t query core/libs/libs/unpatched/libAacs.prx` (inside
noble; representative of all 413):

```
core/libs/libs/unpatched/libAacs.prx:
  input: CXX_SHARED_LIBRARY_LINKER__libAacs_Release
    core/libs/CMakeFiles/libAacs.dir/prx/libAacs/Export.cpp.o
    | core/libs/libs/unpatched/libkernel.prx
    | core/libs/libs/unpatched/libc.prx
    || core/libs/libs/unpatched/libc.prx
    || core/libs/libs/unpatched/libkernel.prx
```

So when a wave touches libc/libkernel sources — or the
`RunReportRevision.hpp` header they include (wave36 rebuilt
`RunReport.cpp.o` and libkernel's `AppMetadata.cpp.o`; both list
`run_report_generated/RunReportRevision.hpp` in `ninja -t deps`) — both
base libraries relink, and the implicit inputs dirty **all 413** ThinLTO
link edges, even for modules whose objects are unchanged. Each relinked
unpatched PRX then dirties its patch edge. This cascade, not an
always-dirty file, is the root cause.

### 2. `libc.exports` was rewritten unconditionally (secondary fan-out)

The export-list custom command ran `nid_patcher --write-export-list`
directly on `libc.exports`. `nid_patcher` writes via a `.patching` temp
file and `rename` unconditionally (`core/libs/nid/src/main.cpp`,
`_writeFile`), so even a byte-identical export list got a fresh mtime.
Every patched-PRX edge lists `libc.exports` as an explicit input
(`ninja -t query core/libs/libs/libAacs.prx` inputs include
`core/libs/libc.exports`), so all 413 patch edges were dirty for this
reason too whenever libc relinked.

### 3. Candidates tested and rejected

* **Always-dirty glob check.** `ninja -d explain -n libs_libAacs` (noble)
  prints only:
  `ninja explain: output /work/linux-pristine/CMakeFiles/VerifyGlobs.cmake_force of phony edge with no inputs doesn't exist`.
  This re-checks globs and stops at a phantom CMake-regeneration edge in
  dry-run; it does not dirty any link edge when the globs are unchanged.
* **Revision stamps.** `run_report_revision` and `agc_trace_revision` are
  always-run `add_custom_target`s, but their scripts use
  `copy_if_different`, so included objects rebuild only when the
  commit/dirty content actually flips. `kytyHostGpuStamp.h` is likewise
  content-guarded (`shader_store_stamp.cmake` compares previous content)
  and its fan-out is confined to the `kyty_gpu` external project.
* **Custom-command `DEPENDS` on target names.** These collapse to
  file-level inputs (see the patched-PRX query above: `nid_patcher`,
  the module's own unpatched PRX, `libc.exports` — no phony inputs), and
  the edges already carry `restat = 1` in `build.ninja`. They were not
  forcing rebuilds by themselves; mechanism 2 was their weak point.

## Fix

All changes are in `core/libs/CMakeLists.txt`,
`cmake/PatchedRuntimeTargets.cmake`, and the two new files
(`scripts/build_fast.sh`, this document).

1. **`LINK_DEPENDS_NO_SHARED` on every guest PRX target** (including
   `libc`), gated by the new option `ANYPS5_PRX_LINK_DEPENDS_NO_SHARED`
   (default `ON`). CMake keeps the logical target-level dependency — the
   base libraries are still brought up to date before a dependent links —
   but drops the file-level implicit link inputs shown above. Guest PRXs
   bind libc/libkernel imports dynamically at load time, so a base relink
   alone no longer requires re-linking dependents. Verified on a host
   fixture replicating this graph (see Measurement): with the property,
   `ninja -t query libmod.so` shows the dependency demoted from
   `| libbase.so` to order-only `|| libbase.so`.
2. **`libc.exports` via temp file + `copy_if_different`.** The custom
   command now writes `libc.exports.tmp`, copies only if different, and
   removes the temp file. Combined with the existing `restat = 1`, a
   relinked-but-ABI-identical libc no longer dirties any patch edge;
   when the export *content* changes, all patch edges still rerun,
   preserving the previous correctness behaviour.
3. **`libs_fast` dev subset + `scripts/build_fast.sh`.**
   `add_patched_runtime_fast_target()` in `PatchedRuntimeTargets.cmake`
   builds an aggregate over existing per-module `libs_<module>` aliases
   (themselves pre-existing). `libs_fast` = `libs_libc`, `libs_libkernel`,
   `libs_libSceAgcDriver`, `libs_libSceVideoOut` (warn-and-skip if an
   alias is absent). `build_fast.sh` builds `kyty_gpu_bundle` plus
   `libs_fast` (or `libs_<module>` for each module named on the command
   line), prints dry-run and real edge counts, refuses to run while a
   `/run/app.elf` game process is active (checked before and after
   acquiring the lock), serializes under
   `/mnt/hdd/anykyty-test/phase8-20261208/build.lock` via `flock`, and
   caps parallelism at 4. Example: after editing
   `core/kyty/graphics/host_gpu/renderer/renderCompute.cpp`, run
   `scripts/build_fast.sh libSceAgcDriver` — expected work is the
   `kyty_gpu` rebuild + prelink, then `libSceAgcDriver` relink/patch
   only (it links `libkyty_gpu.a` by path; that static archive remains a
   genuine file-level link input, unaffected by
   `LINK_DEPENDS_NO_SHARED`, which only demotes *shared* dependencies).

## Production safety

* **Clean builds:** identical link commands and outputs. The property
  changes dependency metadata only, not flags, inputs on the link line,
  ThinLTO, the PGO option, or any toolchain file; all four production
  toolchains (Ubuntu/noble, Windows/MinGW, macOS, cross) use the same
  CMake property. (`libs` keeps its exact previous output set.)
* **Incremental production builds:** the only behavioural change is that
  a module is not re-linked merely because libc/libkernel relinked.
  Worst case is a stale import table if a base library's exported symbol
  set changes — loud at load time (undefined symbol), not silent wrong
  behaviour — and the export-list patch fan-out (fix 2) still fires
  whenever the export content changes. Set
  `-DANYPS5_PRX_LINK_DEPENDS_NO_SHARED=OFF` to restore the exact
  previous incremental semantics in any tree.
* **Not covered (by design/residual):** targets created inside
  `prx/*/CMakeLists.txt` subdirectories (e.g. `libkernel_sys`) do not get
  the property from this change; host test executables linking PRXs still
  relink on base changes. Both are bounded and outside the 413-module
  cascade.

## Shared `kyty_gpu` vs static (evaluation only, not implemented)

`ANYPS5_KYTY_DLL` already provides a shared `kyty_gpu.prx` arrangement,
but it is **Windows-only** (root `CMakeLists.txt` raises `FATAL_ERROR`
for `ANYPS5_KYTY_DLL` on non-Windows, default ON only for WIN32+Clang) and
routes through the Windows DLL shim (`DllHost.cpp`). On Linux/noble,
`libSceAgcDriver` statically links the whole-archive-prelinked
`libkyty_gpu.a` (`core/kyty/CMakeLists.txt`: `kyty_gpu_prelinked`;
`libSceAgcDriver/CMakeLists.txt`). A dev-only shared `kyty_gpu.so` on
Linux would require new ABI-boundary/loader work in `core/kyty` and
`libSceAgcDriver` (outside this change's ownership) and is not low-risk.
It is also unnecessary for the reported problem: with fix 1, a
`renderCompute.cpp` change rebuilds `kyty_gpu` + prelink +
`libSceAgcDriver` only, which is already the dependency-precise answer.

## Measurement

### Before (measured)

* Wave36 real build: 844 planned edges — 9 `Building CXX`, 413 PRX links,
  413 NID patches (counts above). The log carries no timestamps, so no
  wall-clock time is claimed for it.
* Noble dry-run on the current (post-wave36, clean) tree:
  `ninja -n libs` prints only `[0/2] Re-checking globbed directories...`
  and `[1/2] Re-running CMake...` with 0 linking edges — the tree is
  clean; the phantom regeneration edge stops dry-run counting.

### After (mechanism measured on a host fixture; noble measurement blocked)

A fixture replicating the graph (base shared lib, dependent module,
export-list + patch custom commands, in `/tmp/opencode/cascade_fixture`)
was built with the property on vs off, then only the base source was
touched:

| | Real build edges after touching only base source |
|---|---|
| `LINK_DEPENDS_NO_SHARED=OFF` (old) | 5: compile base, link base, **link module**, list exports, patch module |
| `LINK_DEPENDS_NO_SHARED=ON` (new) | 3: compile base, link base, list exports (module link **and** patch skipped via `restat` + `copy_if_different`) |

Note: `ninja -n` (dry-run) with the property ON lists 4 edges (it still
shows the patch edge) because dry-run cannot apply `restat`; dry-run
counts for this fix are an upper bound. Existing contract tests pass
unchanged: `test_patch_dependencies.py --mode helper`, `--mode aliases`,
and `--mode graph` (against the noble tree, read-only). `build_fast.sh`
was verified to refuse (exit 1) while game PIDs 278677/278679 were active.

### Measurement barrier + exact commands for main

A game run (PIDs 278677/278679, `/run/app.elf`) was active throughout, so
no reconfigure/build was run in the noble tree (per instructions, and
`ninja -n` there stops at the regeneration phantom until a real build
reconfigures). Expected noble-tree result of a libc-only touch under the
full `libs` target: base compile(s) + libc/libkernel links + export
listing, **0** dependent PRX links, and 0 patches unless the export
content changed — vs 413 + 413 before. To measure times on the idle tree:

```sh
export NOBLE_BINDS="/home/reng/arch-work/AnyKyty-Kleiner:/work/src /home/reng/arch-work/noble-linux-pristine:/work/linux-pristine /home/reng/arch-work/noble-ccache:/ccache"
# 1) Full production-shape build (first run reconfigures automatically):
flock /mnt/hdd/anykyty-test/phase8-20261208/build.lock /home/reng/arch-work/noble-run.sh sh -c 'cd /work/linux-pristine && time cmake --build . --target libs --parallel 4'
# 2) Touch only a libc source and rebuild `libs`; expect Linking/Patching counts near 0:
touch /home/reng/arch-work/AnyKyty-Kleiner/core/libs/prx/libc/src/RunReport.cpp
flock /mnt/hdd/anykyty-test/phase8-20261208/build.lock /home/reng/arch-work/noble-run.sh sh -c 'cd /work/linux-pristine && time cmake --build . --target libs --parallel 4'
# 3) Dev-fast path after a kyty_gpu-only change:
scripts/build_fast.sh libSceAgcDriver
```

## Risks / open items

* Stale-import risk above is mitigated but not eliminated for
  incremental (non-clean) production builds; clean/release builds are
  unaffected. Reviewers who want belt-and-braces can flip the option
  default to `OFF` and keep only fixes 2–3 with no loss of the dev path.
* `libs_fast` is a convenience subset, never a production-complete set —
  release/test workflows must keep building `libs`.
* Subdirectory-created targets (e.g. `libkernel_sys`) still use old
  semantics; extend the property there only with their owners' review.
