# Contributing to AnyKyty

AnyKyty is an experimental, GPL-2.0 project built on AnyPS5 and the Kyty
graphics core. Contributions are welcome, including code, tests, documentation,
hardware reports and reductions of rendering bugs. Because the project is young
and the evidence base is thin, a careful report can be as valuable as a patch.

This page describes the rules for this release. The upstream source tree keeps
longer maintainer notes under `docs/dev/`; the durable technical background is
condensed in [EMULATOR6_KNOWLEDGE.md](EMULATOR6_KNOWLEDGE.md).

## Before you start

- **Open an issue or discussion first** for anything larger than a typo, so two
  people do not solve the same problem in incompatible ways.
- **Never attach game data.** No FPKGs, decrypted executables, bundled modules,
  shader/pipeline caches, screenshots of copyrighted game content, keys,
  firmware or proprietary SDK files. A title ID, content version, log excerpt,
  GPU/driver name and a description of the scene are enough.
- **Do not commit built libraries.** `libpkgstream.so` is built from the
  vendored sources under `core/kyty/common/pkg/**` plus the in-tree shim; the
  git repository stays source-only. A release archive may include the built
  library, but a pull request should not.
- **Do not commit credentials, personal paths, host names or tokens.** Logs
  must be reviewed and redacted before they are attached.
- **Preserve attribution.** Code taken from AnyPS5, KytyPS5/Kyty or another
  project keeps its licence header and provenance note. AnyKyty is distributed
  under GPL-2.0; by contributing you agree that your contribution is licensed
  under the same terms.

## What to contribute

| You have | You can |
|---|---|
| A legally dumped title and a machine | Run it and report the result, working or not |
| A GPU or OS the maintainers do not have | Test a build and send the detected-hardware block and log |
| C++ or Python | Fix a system library, the relinker, the Kyty core, tools or tests |
| Shader or GPU knowledge | Improve translation, pipeline handling, ray tracing or performance |
| Writing | Improve these docs, error messages or the launcher UX |

Hardware coverage is the largest gap. Reports from AMD RADV/AMDVLK, NVIDIA,
Intel, Windows, and CPUs without a large L3 cache are especially useful. See
[COMPATIBILITY.md](COMPATIBILITY.md) for the current tiers and the evidence
behind them.

## Building and testing

Follow [BUILDING.md](BUILDING.md). In short:

```sh
git submodule update --init --recursive
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DCMAKE_C_COMPILER=gcc-14 -DCMAKE_CXX_COMPILER=g++-14
cmake --build build --target kyty_gpu libs relinker --parallel "$(nproc)"
```

- A change to the relinker should build and pass the relinker-only tests without
  a GPU.
- A change to a system library or the shim should build `libs` and the relevant
  host tests.
- A change to the Kyty core, shader recompiler or renderer needs the full build
  and, where possible, a GPU run. If you cannot run GPU tests, say so; do not
  mark them passed.
- GPU-backed tests require a real Vulkan device. They are not part of a CPU-only
  check. A skip is a skip, not a pass.

Before pushing:

```sh
python3 tools/check_conventions.py --base <base-branch>
python3 tools/check_kyty_settings.py
```

The first checks commit subjects, code comments, file types and Markdown links.
The second checks that every `KYTY_*` setting read by the code has a row in the
settings reference and a name in the shim's settings list.

## Code rules

- **One topic per change.** Split unrelated fixes.
- **Conventional Commits** for commit subjects and pull-request titles:
  `fix(kyty): ...`, `perf(kyty): ...`, `feat(kyty): ...`, `test(kyty): ...`,
  `docs: ...`, `ci: ...`.
- **No comments in code**, except licence notices for imported code. Put the
  explanation in the commit message or pull request. This is a project
  convention, not a suggestion.
- **Implement the general behaviour, not one title's need.** No title IDs,
  per-title branches, shader hashes or game-derived data in code or tests.
  Naming the title you tested in prose is fine.
- **Fail loudly.** A missing import or unsupported feature should produce a
  clear error, not a silent stub that keeps running. Silent stubs are allowed
  only for UI-only gaps and must be recorded in the technical-debt index.
- **Do not add replacements for modules a title ships itself.** The relinker
  converts and loads the title's own `sce_module`/`prx` modules; host libraries
  are for system libraries that reach the kernel or hardware.
- **Shader semantics need provenance.** Say whether a behaviour was measured on
  hardware, taken from an ISA document, or adapted from Mesa/LLVM/ACO. Cases the
  source does not settle should throw, not guess.
- **Keep shared code changes small.** Code shared with upstream AnyPS5 conflicts
  at every synchronisation; isolate Kyty-specific work under the existing
  guards and put glue in the shim.
- **Follow the surrounding style.** Naming, formatting and file layout should
  match the code you are editing.

The full coding conventions live in the source tree at
`docs/dev/CONVENTIONS.md`.

## Tests

- Add a test for a new behaviour or a fixed bug where a CPU-only test can
  express it.
- Keep each test under about 30 seconds on CI hardware, including a first run
  with no shader cache.
- Do not add tests that only assert a symbol is exported; a missing export
  already fails at startup.
- Tests that need a GPU must skip cleanly when no device is available, and must
  not be counted as passed in a CPU-only run.
- For sanitizer builds, follow the project's existing ASan/TSan configuration.
  A sanitizer finding is a bug unless it is a documented system-library
  limitation.

## Performance and rendering claims

- Measure on the same machine, scene, resolution, settings and cache state.
  Alternate baseline and change where possible. One run is an observation, not
  a reproduction.
- Keep **rendered FPS** and **presentation FPS** separate, and never present a
  presentation cadence as gameplay FPS. Definitions are in
  [STATUS.md](STATUS.md#rendered-fps-versus-presentation-fps).
- A first run and a warm-cache run are different results. Say which you
  measured.
- A rendering difference report should include: title ID and version (not the
  title name in a public attachment if you prefer), GPU/driver, OS, commit,
  settings, scene, expected vs actual, and a log. No game assets.

## Hardware and compatibility reports

A useful report contains:

1. AnyKyty commit or release version.
2. CPU, system RAM, GPU, driver version, OS and kernel, display refresh rate.
3. Whether the machine is a laptop on battery, a VM, a container or a remote
   session.
4. The launcher preset, every overridden advanced setting, and
   `KYTY_PIPELINE_CACHE_DIR` if the cache was relocated.
5. Whether caches were cold or warm, and the `ANYPS5_MARCH` value if the build
   is not the default `x86-64-v3`.
6. How far the title got: menu, loading, rendered scene, gameplay.
7. The exit code and the last part of the log, plus the launcher's
   detected-hardware block.
8. What you saw on screen, including whether frames were new or repeated.

Do not upgrade a configuration's tier on the basis of one launch. "Reached
rendering" is not "plays", and "plays for five minutes" is not "stable".

## AI-assisted work

AI-assisted contributions are accepted. Say so in the pull-request description.
You are responsible for every line: verify the behaviour, run the tests you can,
and do not submit invented measurements or unverified compatibility claims.

## Review and integration

A maintainer reviews the diff, the checks and the test results. Changes to
paths every title uses (presentation, memory, faults, the command processor) may
need a run on real hardware before merge. Because hardware access is limited,
some changes may stay experimental for a while; that is a statement about
evidence, not about the value of the change.

Be precise about what you verified. "Builds" and "passes CPU tests" are useful;
"works" is not, unless you say on what, how far, and for how long.

## Security

Do not open a public issue with exploit details for a security-sensitive bug.
Follow [SECURITY.md](SECURITY.md). Never include a game dump, key, firmware or
personal data in a report.
