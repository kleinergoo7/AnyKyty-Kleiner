# AGENTS.md

AnyPS5 relinks PS5 executables into native Linux or Windows programs that run against reimplemented system libraries; it is not an emulator. The rules are [CONTRIBUTING.md](CONTRIBUTING.md) and [CONVENTIONS](docs/dev/CONVENTIONS.md); these are the ones agents break.

On the `AnyKyty` branch, read [docs/dev/START_HERE.md](docs/dev/START_HERE.md) first: pull requests target `AnyKyty`, the conventions check runs with `--base origin/AnyKyty`, and a speed claim is an in-run `KYTY_AB` A/B read by `tools/kyty_ab_report.py`.

**Session start (binding, all branches of this fork):** read this file, then [docs/dev/NATIVE_BACKEND_PLAN.md](docs/dev/NATIVE_BACKEND_PLAN.md) (authoritative master plan), then [docs/dev/CURRENT_STATE.md](docs/dev/CURRENT_STATE.md) (concise live status), before changing anything. Procedures live in [docs/dev/DEVELOPMENT_WORKFLOW.md](docs/dev/DEVELOPMENT_WORKFLOW.md); dated decisions and rejected approaches live in [docs/dev/DECISIONS.md](docs/dev/DECISIONS.md). At every verified checkpoint, update `CURRENT_STATE.md` (and `DECISIONS.md` when a decision changes) with date, revision, evidence reference and the next actionable task, and commit the publication-safe documentation.

- No comments in code, except `#endif`, namespace ends, and the licence and copyright notice of code adapted from an upstream source (for example ICU or WebRTC). That notice stays verbatim at the top of the file, with a link to the pinned upstream commit. Attribution facts and known gaps still go in `docs/dev/debt/<library>.md`.
- An export you cannot implement calls `NotImplemented_nid_no_patch(__func__)`; never return a made-up success.
- Implement the function for every input. Never special-case a value, ID or path seen in one title's trace; if the general behaviour is unknown, throw and record it in `docs/dev/debt/<library>.md`.
- New third-party code is a submodule at `3rdparty/<name>`: add its `.gitmodules` entry (`git submodule add <url> 3rdparty/<name>`) and build it from source with CMake. Never `find_package` or copy sources in, except for the system packages `tools/check_conventions.py` allows: `Python3`, `Threads`, `Git` and `LLVM`.
- Known gaps go in `docs/dev/debt/<library>.md`, added, changed or removed through a fragment in `docs/dev/debt/changes/` ([format](docs/dev/TechnicalDebt.md#fragments)); notes, reports and logs go in the pull request. Add no other files.
- Commit subjects and PR titles are Conventional Commits.
- PR body: copy [the template](.github/pull_request_template.md), keep every line, tick every box, and fill `What`, `Tested`, `Depends on` (#N or none), `Fixes` (Fixes #N or none), `Unblocks` (title ID and discussion, or none), `GPUs tested` (AGC, shader recompiler, VideoOut; otherwise n/a) and `AI-assisted` (yes or no).
- Before starting a function run `python3 tools/pr_overlap.py --names <function>`; before pushing run `python3 tools/check_conventions.py`, which compares with `upstream/main` before `origin/main`; before opening run `python3 tools/pr_overlap.py --branch <branch>`.
- Build and test: [BUILD](docs/dev/BUILD.md); a relinker-only change builds with `-DANYPS5_RELINKER_ONLY=ON`.
- A speed claim shows `tools/trace_digest.py` summaries of `main` and of the change from the same machine and scene.
- AGC, shader recompiler and VideoOut changes: run the same focused tests on `main` and the change with `ANYPS5_REQUIRE_VULKAN=1`, `ANYPS5_NO_SHADER_CACHE=1`, `VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation` and `VK_LOADER_DEBUG=layer` using `ctest --test-dir build -R <pattern> -V` from the same machine and GPU. Confirm each log shows the loader inserting the layer (`Insert instance layer "VK_LAYER_KHRONOS_validation"`) and neither contains `was not found but was requested by env var VK_INSTANCE_LAYERS`, then compare the logs and confirm the change adds no new `VUID-` validation errors (`ctest` can report `Passed` when validation errors are logged). Use a validation layer at least as new as the `3rdparty/Vulkan-Headers` submodule (`VK_HEADER_VERSION` 335, i.e. layer 1.4.335 or newer); an older layer does not know the `pNext` structs the driver chains (for example `VK_KHR_shader_fma`) and logs a spurious `VUID-VkDeviceCreateInfo-pNext-pNext` that fails every GPU test.

## AnyKyty-Kleiner experimental branch — binding engineering rules

These rules govern work on `experimental/engine-native-backend` (the engine-native-backend workstream). Where they conflict with the upstream contribution rules above, the stricter correctness rule wins; upstream PR mechanics (template, conventions check, target branch) still apply to pull requests that target upstream branches.

### Architecture

- GTA VI is the sole compatibility target. Optimize for AMD RX 580 (Polaris10/GFX8) and Mesa RADV on Linux; keep new native code behind the same engine-level HLE (L3) and static relink-time replacement (L4) architecture in [NATIVE_BACKEND_PLAN.md](docs/dev/NATIVE_BACKEND_PLAN.md). Effort allocation: ~70% L3, ~20% L4, ~5% L2, ~5% L1/shared.
- The frozen original renderer is the correctness reference. L4 stays experimental, reversible and env-gated (default OFF). No L5/full-engine reconstruction.
- Classify by where the replacement happens: post-PM4 shader replacement inside the executor is **L2**, not genuine L3. Genuine L3 intercepts the enclosing engine routine *before* AGC/PM4 generation. L4 is relink-time static redirection (pre-PM4).
- Prioritize activating and integrating existing native modules (prefix scan, visibility, args generation, meshlet, render graph) over new standalone prototypes or new diagnostic infrastructure. Shared native implementations must serve both dynamic interception (L3) and static replacement (L4) where the semantics match.

### Language responsibilities (binding)

- **C++** is the primary language of the L1–L4 runtime: Vulkan renderer, shader recompiler, render graph, resource management, synchronization, scheduling, relinker and guest-ABI handling.
- **GLSL/SPIR-V** carries native GPU kernels and graphics passes, optimized for RX 580 Polaris/GFX8 Wave64 on Mesa RADV. GLSL is compiled offline and embedded as SPIR-V.
- **Assembly + generated C++ wrappers** implement L4 redirection, guest-ABI interoperability, trampolines, register preservation and variadic handling.
- **Rust** is preserved for the existing launcher, package tooling, shader catalog and offline analysis. Runtime adoption requires independently demonstrated benefits (current policy: no Rust in the runtime).
- **Python** covers reverse engineering, code generation, differential testing, automation and benchmarking.
- **Java** is used only for Ghidra-specific extensions where necessary.
- **TLA+/PlusCal** formally models resource generations, producer–consumer dependencies, deferred execution, synchronization and completion signalling; every counterexample becomes an executable production regression test.
- **JSON/YAML** carries typed, versioned engine-function contracts that generate ABI wrappers, registration records, resource declarations, shader bindings, activation records and validation fixtures. Reuse the existing RE database and production interfaces; never create parallel infrastructure.
- Do not introduce C#, Zig, Slang, ISPC or other runtimes/languages unless a concrete bottleneck and a comparative evaluation justify them.

### Correctness (never negotiable)

- Never skip essential operations, fabricate guest completion, weaken synchronization, or bypass required validation to make a run "pass". Sanity-skip with evidence instead of clamping; block/defer only where guest causality is preserved (see DEVELOPMENT_WORKFLOW.md, dependency contract).
- Never fabricate completion: no milestone, counter or FPS figure may be reported beyond what the evidence shows. Loading/presentation FPS is not gameplay FPS (master plan §0).
- Identity is version-aware (masked fingerprint + call-graph context), never bare return-address constants; stale constants silently make gates unsatisfiable.
- Preserve L1/shared correctness and desktop stability. Preserve licensing compliance, upstream attribution, direct FPKG streaming, and the privacy boundary: proprietary game bytes, dumps, RE databases and runtime evidence stay in private storage outside this repository.

### Debugging and validation

- Prefer isolated capture/replay, synchronized differential tests and minimal reproductions over repeated full-game runs. A reproducible defect gets an isolated regression fixture before another long game run, wherever technically possible.
- Full-game runs are for attribution and milestone verdicts, one hypothesis set per run, A/B-controlled where causality matters. Validate a replacement by focused differential/runtime tests independent of whole-renderer stability.
- Evidence gates stay honest: a gate the current build cannot reach must be diagnosed as such, never widened silently.

### Builds and deployment

- Use fast, dependency-precise incremental development builds for iteration (see DEVELOPMENT_WORKFLOW.md and docs/dev/BUILD_ACCEL.md); reserve comprehensive four-toolchain production validation (preserving ThinLTO/PGO and the Ubuntu/noble environment) for milestones.
- Deploy transactionally and verify exactly: source revision, deployed artifact hashes, runtime configuration and cache compatibility are checked before testing (tools/run_ledger.py, tools/deploy_transactional.py, docs/dev/RUN_LEDGER.md). A stale-artifact deployment invalidates evidence — treat it as a failed experiment, not a result.
- Serialized resources (build lock, the single GPU) are respected: never run simultaneous full-game GPU workloads, and never exceed available system resources.

### Parallelism and subagents

- Maximize productive subagent concurrency without model or provider restrictions. Every assignment has unique, disjoint file ownership; no two agents edit the same file or region concurrently. Reassign completed agents immediately; during serialized GPU tests, continue offline implementation, decompilation, fixture and regression work.
- Subagents do not commit or push unless explicitly tasked; the main agent integrates, reviews diffs, builds serially, and commits verified checkpoints.

### Efficiency and evidence

- Avoid redundant research, repeated failed experiments, unnecessary rebuilds and idle waiting. Measure build/prepare/run/analysis/implementation-cycle times (run ledger) and reuse them.
- One authoritative current-state document ([CURRENT_STATE.md](docs/dev/CURRENT_STATE.md)) and one master plan ([NATIVE_BACKEND_PLAN.md](docs/dev/NATIVE_BACKEND_PLAN.md)); do not append contradictory sections to superseded documents. Retire superseded diagnostics after replacements are validated; consolidate duplicate counters.
- Progress is measured only through actual native execution, eliminated translation work, correct advancing scene frames, input responsiveness and actual rendered FPS. Refactoring or language work never substitutes for gameplay progress, and prototypes, successful builds or loading-screen FPS never count as gameplay milestones.
- Windows validation stays offline (compile/static only); desktop stability, licensing compliance and the privacy boundary (proprietary evidence stays outside the public repository) are preserved by every change.
- Commit and push verified checkpoints with publication-safe code and docs only. Detailed runtime evidence and reverse-engineering artifacts remain in private persistent storage; this repository links to them by identifier (hashes, run stamps), never by content.
