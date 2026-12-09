# Rust evaluation — stream H (living document)

**Status:** probe-measured 2026-12-09; decisions below are per component,
not a blanket adopt/reject. Plan authority: `NATIVE_BACKEND_BACKEND_PLAN.md`
§2 ("Rust only where measurable benefit is demonstrated"), §3.2, §6.
This document records each decision as required by §6.

**Bottom line:** no Rust in the Vulkan submission/hot path. One
conditional runtime adopt (lifetime policy), one offline-tool adopt
(capture annotator), one offline-only adopt (shader catalog indexer),
and two rejects (pass graph/scheduler runtime, command-template cache
runtime lookup). Every verdict is gated in §6; none is implemented in
this change (probe only, §5).

## 1. Existing Rust usage in this repo (verified)

| Item | State |
|---|---|
| `rust/anykyty-core` (v0.3.0) | Shared launcher-core library + `anykyty-tool` binary (PKG/ZAR parsing, CPU detect, staging). Deps: `anyhow`, `zstd`, `libloading`, `serde_json`. |
| `rust/anykyty` (v0.3.0) | Windows quickstart (`AnyKyty.exe`, `AnyKytyCheck.exe`), depends on `anykyty-core`; extra `rfd` on Windows. |
| Toolchain file | `rust/anykyty/rust-toolchain.toml`: floating `stable`, targets `x86_64-pc-windows-gnu`, `profile=minimal` (no version pin — see §4 risk). |
| Build integration | **No CMake/Corrosion integration.** Standalone cargo builds via `scripts/ci/build-rust-linux.sh` / `build-rust-windows.sh` (`--locked`, path-remap RUSTFLAGS, outputs copied to `build-rust/`). `scripts/ci/test.sh` runs `cargo test` for `anykyty-core` if cargo exists. |
| FFI precedent | One-way only: Rust calls *out* to C libraries via `libloading` (`pkg.rs` fn-pointer types). No Rust staticlib is linked into any C++ target today. |
| Tests | `anykyty-core`: 16 tests, **pass offline** (`cargo test --locked --offline --release`, this probe run). |
| SHIPPED artefacts | Prebuilt `build-rust/AnyKyty.exe` etc. exist and are PE32+; `THIRD_PARTY_NOTICES.md` lists the quickstart crates with licences. |
| Vendoring | **None.** Builds rely on the developer/CI `~/.cargo` registry cache (148 `.crate` files present on this machine) plus `--locked`. A cold, offline machine cannot rebuild today. |

So the repo proves: Rust *binaries* (Linux + Windows-gnu cross) build
and ship. It does **not** prove: Rust staticlib linked into the C++
runtime, four-toolchain matrix behaviour, or offline reproducibility
from a clean cache. The probe (§5) tests exactly those gaps.

## 2. Four-toolchain mapping

The four supported configurations (`docs/dev/TOOLCHAINS.md`) collapse
to **two Rust target triples**, because Rust ignores the C++ compiler
identity:

| Config | C++ side | Rust triple | Probe result (§5) |
|---|---|---|---|
| `linux-clang` | Clang/LLD/libc++ | `x86_64-unknown-linux-gnu` | PASS (link+run) |
| `linux-gcc` | GCC/GNU ld/libstdc++ | `x86_64-unknown-linux-gnu` (same artefact) | PASS (link+run) |
| `win-llvm` | LLVM-MinGW Clang/libc++ | `x86_64-pc-windows-gnu` | PASS link, static only |
| `win-gcc` | MinGW-w64 GCC (DWARF root) | `x86_64-pc-windows-gnu` (same artefact) | PASS link, static only |

Notes:

- One Rust build per OS, not per C++ compiler — build-matrix cost is
  lower than the C++ matrix. The saving is real but small (§4).
- `ANYPS5_MARCH=x86-64-v3` does **not** reach Rust by default. A
  production integration must pass `-C target-cpu=x86-64-v3` (via
  `RUSTFLAGS`) or explicitly accept the x86-64 baseline for Rust
  objects. Probe used the baseline; record this as an open integration
  item, not a silent mismatch.
- Windows binaries were **not executed** (policy: offline compilation /
  static validation only). "PASS" for Windows means: cargo built the
  staticlib, the C++ link succeeded, and `llvm-readobj`/`llvm-objdump`
  PE import checks were inspected.
- The Fedora SEH-only `win-gcc` fallback path in `matrix.sh`
  (relinker-only) was **not** tested with the probe. Gap, §7.

## 3. Per-component recommendations

Criteria per §6: safety invariants, testability, performance (measured
in §5 where applicable), build complexity, offline Windows static
validation. Scores: `++` strong, `+` favourable, `0` neutral,
`-` unfavourable, `--` blocking.

| Component | Safety | Testability | Perf (measured) | Build | Win static | Verdict |
|---|---|---|---|---|---|---|
| Pass graph / scheduler (runtime) | 0 | + | +/− (see text) | − | + | **REJECT (defer)** |
| Command-template cache (runtime lookup) | 0 | + | −− | − | + | **REJECT runtime; conditional offline parser only** |
| Shader catalog / discovery index | + (offline) | ++ | 0 (not hot) | 0 | + | **ADOPT offline tool only** |
| Capture annotator / offline analysis | ++ (isolated) | ++ | 0 (unmeasured, not hot) | + (precedent exists) | + | **ADOPT as standalone tool** |
| Resource-lifetime policy model | ++ | ++ | 0 (see text) | − | + | **CONDITIONAL ADOPT (runtime, behind broker)** |

### 3.1 Pass graph / scheduler — REJECT (defer, re-gate on Phase 1 data)

- Probe: Kahn topological sort with a deterministic `BTreeSet` ready
  queue, 1000-node chain: Rust median **9.7 µs** vs equivalent C++
  (`std::set` ready queue) **16.8 µs**. Rust was faster in this
  synthetic workload, but a 1000-node chain is not a measured RAGE
  pass graph — Phase 1 inventory (stream B/C) does not yet give real
  node/edge counts, per-frame vs per-template build frequency, or a
  C++ profile showing topo-sort matters at all.
- The scheduler cannot actually *submit* anything: ordering must
  interlock with `ResourceBroker` ownership (§3.3) and Vulkan queue
  submission, which stay in C++ (§6). Rust would own only the sort —
  the cheapest, least defect-prone part — while every dangerous
  decision (barriers, handoff, queue family) remains C++.
- Deterministic ordering (lexicographic Kahn) is equally available in
  C++ with unit tests. No safety invariant is gained.
- **Re-gate:** revisit only if Phase 1 shows (a) graphs large enough
  that C++ topo-sort is a measured frame-time line item, **and**
  (b) the graph is built per-frame (not once per pass template).
  Until then: implement the same deterministic Kahn algorithm in C++
  inside `native_backend/pass`, with cycle-detection tests mirroring the
  probe (`graph_orders_and_detects_cycle`).

### 3.2 Command-template cache — REJECT for the runtime cache

- Probe: 10 000-entry cache, hit-path lookup with 8-binding generation
  validation: Rust (std `HashMap`, SipHash) median **25–31 ns/op** vs
  C++ (`unordered_map`, custom integer hash) **9–11 ns/op**. Rust std
  hashing is DoS-resistant SipHash-1-3; template keys are internal
  hashes, not attacker-controlled, so paying for SipHash on every
  bind-time validation (§3.4: "validate **every** dynamic binding")
  buys nothing. A faster Rust hasher (`fxhash`/`ahash`) would erase
  the gap but adds a vendored dependency + licence inventory (§4) to
  reach parity with what C++ already does — no measured benefit.
- The genuinely safety-critical part is not the lookup but the
  *validation semantics*: stale generation ⇒ miss ⇒ rebuild, never
  replay. The probe demonstrates that logic is easy to test in Rust
  (`cache_rejects_stale_binding`), but it is equally testable in C++
  and the existing `PipelineCache` is already C++ with this shape.
  Rust does not protect against the C++ caller passing the wrong
  expected-generation array across FFI — the actual defect class in
  §8 blocker 2.
- **Conditional exception:** the *persistent* template store
  (load/validate/invalidate across sessions, §3.4) parses on-disk
  bytes. If/when that format exists, its parser/validator is a
  candidate for the offline-adopt pattern (§3.4 annotator): standalone
  tool or isolated loader, not the per-bind hot lookup. Adopt only
  with a measured cold-cache/malformed-store test suite.
- **Decision:** runtime template cache in C++
  (`native_backend/commandCache`), custom-hash `unordered_map` following
  the `PipelineCache` precedent; keep the probe's
  validate-before-lookup test cases as the C++ test list.

### 3.3 Shader catalog / discovery index — ADOPT (offline indexer only)

- The catalog's production work is offline: discovery from captures /
  manifests before a pass runs (§3.5), dedupe, scheduling against the
  existing FIFO compile policy, invalidation on stamp change. None of
  that is per-draw. The runtime side is a C++ lookup into
  `PipelineCache` by `ProgramKey` — already built, already measured
  by the project's own PGO profile.
- Stream E already prototyped the *shape* in Python
  (`tools/native-backend/shader_catalog.py`: canonical digests, states,
  gate accounting) and explicitly warns its digests are not
  wire-compatible with the C++ store. That warning is the main risk
  for any second implementation, Rust included: **the key must be the
  C++ identity** (`ManifestModuleIdentity` / pipeline key fields),
  with an emitted-field spec consumed by both sides and parity tests
  (same inputs ⇒ same digest) between the C++ store and the indexer.
- Why Rust for the indexer, honestly stated: it parses untrusted
  capture/manifest files at volume, maintains a versioned persistent
  index, and must never corrupt the authoritative normal cache
  (§3.5 seed contract). Checked parsing + `cargo test` + a fuzz-style
  corpus give that by construction; Python gives speed of iteration,
  which the E prototype already exploits. **Benefit over the Python
  prototype is plausible, not measured** (no large-corpus A/B run).
- **Decision:** adopt Rust for the *offline catalog indexer/discovery
  tool* when the catalog outgrows the Python prototype (binary
  manifest format adopted, corpus size makes Python startup/parse
  time a measured drag, or a second writer appears). Runtime lookup
  stays C++. Gate: digest-parity tests vs C++ identities must pass
  before any indexer output is trusted; until then the Python
  prototype remains the reference shape.

### 3.4 Capture annotator / offline analysis — ADOPT as standalone tool

- Strongest fit, weakest coupling: a separate process that reads
  capture/tap files (streams B/I produce JSONL and binary captures)
  and emits annotations. No FFI, no hot path, no submission risk —
  the exact shape of the already-shipped `anykyty-tool` precedent.
- Safety argument is real here: annotators parse attacker/title-
  controlled bytes (captures of a guest binary). In safe Rust,
  malformed input yields `Err`, not UB; the probe's randomized
  invariant test (§5) shows the testing pattern (deterministic
  xorshift corpus, no extra deps). `panic = "abort"` (existing repo
  profile) is acceptable in a standalone tool — a crash loses the
  annotation run, not the emulator session.
- Windows: standalone PE tools are the proven pattern
  (`build-rust-windows.sh`, static validation in the release
  pipeline). No new linking surface.
- Honest limit: **no annotator performance was measured in this
  probe** (Python tools already exist and work). Adoption is justified
  by isolation + parser safety + single-binary deployment, *not* by
  a measured speed claim. Do not rewrite working Python annotators
  (`agc_pass_inventory.py`, `rage_compare.py`) speculatively; write
  the Rust annotator when a new annotation need appears whose input
  is binary/untrusted or whose volume makes Python a measured drag.
- **Decision:** adopt Rust as the default language for *new*
  standalone capture-analysis tools under `tools/native-backend/`,
  subject to the §5 FFI-free rules (they don't apply — that's the
  point) and vendored-deps rule (§4).

### 3.5 Resource-lifetime policy model — CONDITIONAL ADOPT (runtime)

This is the one runtime component where the safety argument survives
scrutiny:

- The policy — ownership modes (`Native`/`Fallback`/`SharedRead`),
  generation-stamped tokens, stale release rejection, retire-only-
  when-free — is a pure state machine with sharp invariants, and it
  is exactly the defect class behind §3.3's Phase 0.5 gate and §8
  blockers 2–3 (descriptor staleness, recycled-image reads). Centralising
  it in one tested implementation, instead of re-deriving it in every
  C++ call site, is the benefit §6 asks for.
- Probe evidence: 7 unit tests including a 50 000-op deterministic
  randomized run asserting no double-ownership, double-release ⇒
  `ERR_STALE`, and stale-generation acquire ⇒ `ERR_STALE`. The same
  test list ports directly to the C++ broker tests whatever language
  wins.
- Perf, honestly: Rust probe acquire+release median **~6 ns/op**.
  The C++ probe number (0.4 ns/op) is **not equivalent** — it is a
  bare slot flag flip with no token table, epoch, or generation
  check. Do not quote it as "C++ is 15× faster". The honest statement
  is: Rust token-table policy costs single-digit ns per acquire,
  called at pass-setup/broker granularity (§3.2), against Vulkan
  submission costs in the µs range. That is affordable; a fair
  C++-equivalent benchmark is a pre-adoption gate (§6).
- Build cost is the real price: it drags a Rust staticlib into
  `kyty_gpu` on all four configurations (§2, §5.3 link findings),
  +17–23 MB archive size before `--gc-sections`, and a permanent
  cargo dependency in an otherwise hermetic CMake build.
- **Decision:** conditional adopt — implement the broker policy in
  Rust **only** behind the `ResourceBroker` interface (§3.2/§3.3),
  with C++ retaining all Vulkan handles and submission. Gates before
  merge (all required):
  1. C++ token-table-equivalent micro-benchmark shows the Rust policy
     within noise at broker call granularity (not per-draw).
  2. Token format fixed for production: u64 epoch (probe used u32
     record epochs with wrap-to-1 — acceptable for a probe, **not**
     for production; see §5.2).
  3. Threading discipline documented and tested: probe policies are
     `&mut`-confined (single-thread). Production policy object must
     be documented thread-confined with a C++ mutex at the broker
     boundary, or internally synchronised — choose one, test it.
  4. Vendored/offline cargo (§4) and the four-config link evidence
     (§5.3) reproduced in the real `kyty_gpu` link, including the
     Fedora-SEH `win-gcc` fallback path.
  If any gate fails, the fallback is the identical state machine in
  C++ with the probe's test list — the design work is not wasted.

## 4. Cross-cutting constraints

### 4.1 Licence boundaries (GPL-2.0-only project)

- The project ships under GPL-2.0-only (`LICENSE`,
  `THIRD_PARTY_NOTICES.md`). Rust stdlib and the existing quickstart
  crates are MIT OR Apache-2.0 dual-licensed; the notices file already
  records that choice and the actual crate list is `Cargo.lock`.
- **Apache-2.0 is not compatible with GPL-2.0** (it is compatible
  with GPL-3.0). For dual-licensed crates this is fine — elect the
  MIT/BSD/ISC side, as the current notices implicitly do. For any
  *new* dependency: prefer MIT/BSD-3/ISC/Zlib; treat Apache-2.0-only,
  MPL, and anything GPL-incompatible as blockers requiring a recorded
  decision like KI-21 (SPIRV-Tools) — do not drift into that state
  silently via cargo.
- The probe has **zero dependencies** (std only), so it adds no
  licence surface. That is deliberate and should stay the default:
  every crate added to a native-backend component needs a
  `THIRD_PARTY_NOTICES.md` row and a licence check before merge.
- Linking a Rust staticlib into the GPL binary is not a licence
  event by itself (the quickstart already ships statically linked
  Rust under the same notices), but each *crate* is.

### 4.2 Offline / vendoring

- Today: `--locked` + whatever is in `~/.cargo` (148 crates cached on
  this machine; `anykyty-core`'s 23 locked crates rebuild offline,
  proven §5). A clean machine cannot.
- Production rule for native-backend Rust: **zero-dep preferred; any
  dependency must be vendored** (`cargo vendor` into the repo or a
  pinned snapshot the CI image carries) and the build must pass
  `CARGO_NET_OFFLINE=true cargo build --locked --offline` from a
  cold cache. `scripts/ci/setup.sh` currently fetches rustup over
  the network — acceptable for the quickstart, not as the assumed
  mechanism for runtime components.

### 4.3 Toolchain pinning

- Existing crates float on `stable`. The probe recorded
  rustc/cargo **1.100.1** (2026-11-25, LLVM 23.1.5) on this machine.
- Floating stable means the four-config matrix can silently change
  codegen between runs. Production components should pin an exact
  patch version in `rust-toolchain.toml` and bump it deliberately
  with evidence (like the llvm-mingw pin). Clippy was **not**
  available in this environment (`cargo-clippy` component missing
  for this rustup home) — clippy-cleanliness is unproven here, §7.

### 4.4 LTO / PGO interaction

- CMake IPO (`ANYPS5_LTO`, ThinLTO) applies to C++ targets. Rust
  objects enter as an imported static archive: they are **not**
  recompiled by Clang/GCC LTO and not PGO-instrumented. That is
  acceptable (policy code is not the hot loop) but must be explicit:
  do not claim ThinLTO/PGO coverage for Rust code, and keep Rust
  `lto = true` inside cargo so its own codegen units optimise
  together. Final-link `--gc-sections` (already used for `kyty_gpu`)
  is what keeps the linked PE/ELF size sane (§5.3 sizes).

## 5. Probe evidence (measurable results)

Probe lives at `tools/native-backend/rust-probe/` (zero dependencies,
new files only; no C++ runtime touched). Machine: AMD Ryzen 7 5800X,
16 threads, Linux 7.3.7 (Fedora 45), cargo/rustc 1.100.1. All cargo
invocations used `--locked --offline` with `CARGO_NET_OFFLINE=true`;
no network was used.

### 5.1 What the probe implements

- `LifetimePolicy`: slots with generation + state
  (`Free`/`Exclusive(mode)`/`SharedRead(count)`), token table with
  per-record epoch and free-list reuse. `acquire`/`release`/`retire`
  reject stale generations, double release, and exclusive conflicts.
- `TemplateCache`: 4×u64 key → template id, with
  validate-bindings-before-lookup (generation array must match
  exactly, else miss).
- `ShaderCatalog`: guest-hash+variant → entry id index
  (representative of the catalog index shape; not the C++ identity).
- `PassGraph`: deterministic Kahn topo-sort (`BTreeSet` ready set),
  cycle ⇒ error.
- C ABI wrappers (§5.4) around all of the above, plus a C++
  equivalent-workload benchmark and a C++ link test. No comments in
  probe code, per `AGENTS.md`.

### 5.2 Correctness results

```
cargo test --locked --offline --release        # rust-probe
  7 passed; 0 failed
    lifetime_exclusive_and_stale, lifetime_shared_read_counts,
    lifetime_random_invariants (50,000 deterministic ops),
    cache_rejects_stale_binding,
    graph_orders_and_detects_cycle,
    catalog_distinguishes_variant, abi_version_is_stable

cargo test --locked --offline --release
  --manifest-path rust/anykyty-core/Cargo.toml  # existing repo suite
  16 passed; 0 failed
```

Known probe limitation (documented, not hidden): token record epochs
are u32 with wrap-to-1 on reuse. After ~4×10⁹ reuses of one record a
stale token could alias. Production gate §3.5(2) requires u64 epochs.
The probe's randomized test exercises logic, not wrap behaviour.

### 5.3 Performance and build/link results

Benchmarks: median of 5 runs, 200 000 iterations (topo: 2 000),
release builds. Workloads are synthetic and deliberately labelled;
micro-benchmarks do not predict frame time.

| Workload | Rust (ns/op) | C++ (ns/op) | Comparable? |
|---|---|---|---|
| template-cache get, 10k entries, 8 bindings validated | 25.0 / 30.6 (2 runs) | 9.2 / 11.3 | Yes — same key/data. Rust std SipHash vs C++ custom hash. |
| shader-catalog get, 10k entries | 11.0 / 11.3 | 3.4 / 4.1 | Yes — same shape. Same hasher story. |
| lifetime acquire+release | 5.9 / 6.1 | 0.4 | **No** — C++ is a bare slot flip; Rust does token-table + epoch + generation. Do not quote as a ratio. |
| pass-graph topo, 1000-node chain | 9 745 / 9 800 ns per sort | 16 855 / 16 597 | Mostly — both Kahn + ordered ready set; allocation details differ. Synthetic graph, see §3.1. |

Build/link evidence (probe `CMakeLists.txt` driving cargo):

| Config | Result | Artefact |
|---|---|---|
| `linux-clang` (probe CMake, clang++) | link_test runs: `LINK_TEST_PASS` | — |
| `linux-gcc` (probe CMake, g++) | link_test runs: `LINK_TEST_PASS` | staticlib 23 MB; linked test exe 5.2 MB |
| `win-llvm` (llvm-mingw toolchain) | link OK, **static only** | PE imports: `KERNEL32`, `ntdll`, `bcryptprimitives`, `USERENV`, `WS2_32`, `api-ms-win-*`, `libunwind` (from the C++ side). No extra non-system DLLs from Rust. Test exe 4.9 MB. |
| `win-gcc` (DWARF MinGW GCC 15.2 root) | link OK, **static only** | PE32+; imports as above plus `libgcc_s_seh-1` (C++ side). |

Windows findings worth recording (both were real failures before
fixes, found by the probe, exactly what it was for):

1. **Cargo *bin* linking with the llvm-mingw clang driver as the
   cargo linker fails**: `ld.lld: error: unable to find library
   -lgcc_eh / -lgcc` (compiler-rt/libunwind world has no libgcc_eh).
   The existing quickstart avoids this by using the system MinGW GCC
   as cargo's linker (`scripts/ci/build-rust-windows.sh`). For a
   `--lib` staticlib build cargo performs no final link, so this
   does not block the component pattern — but any future Rust *bin*
   built under `win-llvm` must not inherit that linker env.
2. **Linking the windows-gnu staticlib into a MinGW C++ PE needs
   extra system libs** beyond the usual set: `ntdll` (std's `Nt*`
   calls) and `synchronization` (`WaitOnAddress` — present in
   llvm-mingw's `libsynchronization.a` — absent from its
   `libkernel32.a`), plus `ws2_32`, `bcrypt`, `userenv`. With those
   on the interface link line (`rn_probe` target in the probe
   CMakeLists) both Windows configs link. `synchronization` is
   already on the `kyty_gpu` Windows link line, so this is
   consistent with the existing build, not a new burden.

Cold cargo build of the probe staticlib: ~2.2–2.6 s per target on
this machine (zero deps). That number says nothing about a
dependency-bearing component; budget accordingly.

### 5.4 C ABI / FFI design (as probed, recommended shape)

Implemented in `src/lib.rs` + `include/rn_probe.h`; the link test
exercises every entry point from C++.

Rules demonstrated by the probe:

- **Opaque handles**: `Box::into_raw` pointers (`void*` in C);
  create/free pairs (`rn_lifetime_new/free`, `rn_cache_new/free`).
  Freeing `NULL` is a no-op. No Rust type crosses the boundary.
- **Version word first**: `rn_abi_version()` returns `(major<<16)|minor`;
  the C++ side must check it before any other call. Layout changes
  bump major and break loudly.
- **Status codes, never exceptions/panics across the boundary**:
  `0` ok, `1` invalid arg, `2` stale, `3` conflict, `4` cycle,
  `5` not found, `6` panic-contained. Every `extern "C"` entry wraps
  its body in `catch_unwind` (requires the default
  `panic = "unwind"` profile — **not** the quickstart's
  `panic = "abort"`, which is fine for standalone tools (§3.4) and
  unacceptable in-process, where abort kills the host).
- **Plain data only**: `u32/u64/u8`, caller-owned buffers with
  explicit counts (`expected`/`generations` arrays,
  `out_order`/`out_len` — `out_len` is written even when
  `out_order == NULL` for size queries). No `String`, no slices of
  Rust structs, no callbacks in the probe design. Null + nonzero
  count ⇒ `ERR_INVALID`, checked before any deref.
- **Checked conversions**: counts arrive as `u32`, converted with
  `as usize` only after bounds validation; packed IDs
  (`generation<<32 | index`) are decoded, never cast to pointers.
- **Threading**: policy objects are `&mut`-confined; the FFI contract
  must state "single-threaded handle; synchronise in the host" (or
  wrap in a host mutex at the broker). Do not silently claim
  thread-safety from `catch_unwind` — it doesn't provide any.

What the probe deliberately does **not** solve: host-side misuse
(wrong handle, use-after-free from C++) is UB no matter what Rust
does. The boundary shrinks the trusted surface; it does not remove
the need for C++-side discipline and sanitizer tests.

### 5.5 Reproduction

```sh
export PATH="$HOME/.cargo/bin:$PATH" CARGO_NET_OFFLINE=true
cd tools/native-backend/rust-probe
cargo test   --locked --offline --release
cargo build  --locked --offline --release --bin bench
./target/release/bench 200000

cmake -S . -B /tmp/opencode/rn-gcc -G Ninja -DCMAKE_CXX_COMPILER=g++ -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/opencode/rn-gcc && /tmp/opencode/rn-gcc/rn_probe_link_test
/tmp/opencode/rn-gcc/rn_probe_cpp_bench 200000

cmake -S . -B /tmp/opencode/rn-winllvm -G Ninja \
  --toolchain cmake/toolchains/llvm-mingw-x86_64.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/opencode/rn-winllvm   # link only; do NOT execute .exe
llvm-readobj --file-headers --coff-imports /tmp/opencode/rn-winllvm/rn_probe_link_test.exe
```

## 6. Cargo + CMake integration sketch (production, not applied)

The probe `tools/native-backend/rust-probe/CMakeLists.txt` is the
working sketch. Productionising it into the main build means:

1. **Option, default OFF**: `ANYPS5_NATIVE_BACKEND_RUST` (like
   `ANYPS5_KYTY_DLL`), so the four-toolchain matrix stays green with
   Rust absent until a component passes its §3 gates.
2. **Custom command, not Corrosion**: follow the existing
   `ExternalProject_Add(kyty_gpu)` precedent's *shape* but simpler —
   `add_custom_command` running
   `cargo build --release --locked --offline --lib --target <triple>
   --target-dir ${CMAKE_BINARY_DIR}/native-backend-rust`, `DEPENDS` on
   the crate sources + `Cargo.lock`, output declared as the
   `lib<name>.a` byproduct, then an `IMPORTED` static target
   (`native_backend_policy`) that dependents link. No `FetchContent`,
   no network, no corrosion submodule to vendor.
3. **Triple from `CMAKE_SYSTEM_NAME`** only (`x86_64-unknown-linux-gnu`
   / `x86_64-pc-windows-gnu`); pass `CC_/AR_/CARGO_TARGET_*_LINKER`
   for windows-gnu from the *system* MinGW GCC, never the llvm-mingw
   clang driver (§5.3 finding 1). Set `-C target-cpu=` from
   `ANYPS5_MARCH` when non-empty (§2).
4. **Interface link libs per OS**: Linux `pthread dl m`; Windows
   `ws2_32 bcrypt userenv ntdll synchronization` (§5.3 finding 2).
5. **`.cargo/config.toml`**: windows-gnu `+crt-static` rustflags
   (as in `rust/anykyty/.cargo/config.toml`) so the archive does not
   drag a private CRT into `kyty_gpu.prx`.
6. **Profiles differ by component kind**: in-process components use
   `panic = "unwind"` + `catch_unwind` (§5.4); standalone tools may
   keep the repo's existing `panic = "abort"`, `opt-level = "z"`.
7. **Tests**: `cargo test` registered as one CTest entry per crate
   (Linux only for execution; Windows crates get
   compile + `llvm-readobj` static checks via `matrix.sh static`
   coverage of the final PE). The C++ link test pattern
   (`rn_probe_link_test`) should be adopted as the broker's
   integration test.

Explicitly **not** sketched as production-ready: the probe CMake
finds cargo via `find_program` and fails configure if absent when
the option is ON — correct for an opt-in component; the default OFF
path must not require cargo at all.

## 7. Open gaps / what would change these verdicts

- **No real-world workloads yet.** Pass-graph sizes (§3.1), template
  counts/rates (§3.2), and capture volumes (§3.4) await Phases 1–2
  data. All perf numbers here are synthetic micro-benchmarks on one
  machine; none is a frame-time claim.
- **No C++-equivalent lifetime benchmark** (fair token-table version)
  — gate §3.5(1).
- **Clippy not run** (component unavailable offline here). A
  production adoption needs `cargo clippy --offline` clean (or
  recorded waivers) in CI.
- **Fedora SEH `win-gcc` fallback** and **native Windows execution**
  untested — the latter by policy, until deferred manual Windows
  validation exists (`TOOLCHAINS.md`).
- **LTO/PGO at scale**: probe links are tiny. Whether ThinLTO final
  links of `kyty_gpu.prx` stay happy with a 20 MB Rust archive in the
  link (link time, section GC behaviour) is unmeasured.
- **Catalogue/indexer vs Python**: no corpus A/B (§3.3). If the
  Python prototype proves sufficient at production corpus sizes,
  §3.3's adopt shrinks to "revisit if…".
- **Pinned rustc**: verdicts were measured on 1.100.1 floating
  stable. Pinning (§4.3) may shift codegen numbers; re-run §5.3
  after any pin.

## 8. Decision log

| Component | Decision | Key evidence |
|---|---|---|
| Pass graph / scheduler (runtime) | **Reject (defer)** | Synthetic topo win (9.7 vs 16.8 µs) but no real graph data; submission stays C++ regardless. Re-gate §3.1. |
| Command-template cache (runtime) | **Reject** | Measured lookup 2.7× slower than C++ (25–31 vs 9–11 ns); validation logic portability ≠ Rust benefit. Offline store parser may re-apply (§3.2). |
| Shader catalog / index | **Adopt offline only** | Not hot-path; parsed untrusted inputs; C++ runtime lookup already exists. Gate: digest parity with C++ identities. |
| Capture annotator | **Adopt (standalone tool)** | Process isolation; parser safety by construction; shipped precedent (`anykyty-tool`). No perf claim made. |
| Lifetime policy | **Conditional adopt (runtime)** | Sharp invariants in the exact §3.3/§8 defect class; 50k-op randomized tests pass; ~6 ns/op at broker granularity. Four gates §3.5. |

*Probe artefact: `tools/native-backend/rust-probe/` (this workstream,
new files only). No existing C++ runtime file was modified. No
network was used; no commit was made.*
