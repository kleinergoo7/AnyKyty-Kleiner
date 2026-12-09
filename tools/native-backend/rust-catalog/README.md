# rage-catalog (standalone, default-OFF)

Offline Rust implementation of the AOT shader-catalog prototype in
`tools/native-backend/shader_catalog.py` (workstream E / stream L6), adopted for
offline-only use by `docs/dev/experimental/RUST_EVALUATION.md` §3.3. It is a
standalone binary: no C++ runtime, CMake build, `PipelineCache`, recompiler,
Vulkan, or cache file is touched, and no output of this tool may be fed to
`PipelineCache`. Production wire digests must still come from calling the
C++ `ManifestModuleIdentity` functions on real manifest records; the XXH3
mode below gives **serialization-level parity** for the fields a catalog
entry carries (see "XXH3 digest parity" below) — it does not decode a
catalog entry into a real `ManifestModule`/`GraphicsPipelineKey`.

## Build and test (offline, zero dependencies)

```sh
export PATH="$HOME/.cargo/bin:$PATH" CARGO_NET_OFFLINE=true
cd tools/native-backend/rust-catalog
cargo test  --locked --offline --release
cargo build --locked --offline --release
./target/release/rage-catalog --help
```

Zero crates.io dependencies (std only, own SHA-256 + canonical-JSON), so
`--offline --locked` works from a cold cargo cache. This follows the
zero-dependency precedent of `tools/native-backend/rust-probe/` and the
"zero-dep preferred" rule in `RUST_EVALUATION.md` §4.2. The local cargo cache
on the development machine contains no `sha2` and no `xxhash-rust` crate
(checked 2026-12-09; `serde`/`serde_json` are present but unused), so nothing
was fetched and no new dependency was introduced. Toolchain file floats on
`stable` like the probe; pinning an exact patch version is a follow-up
(`RUST_EVALUATION.md` §4.3) — `1.100.1` is not installed as a named toolchain
on this machine, so an exact pin cannot build offline here today.

## Usage

```
rage-catalog check <input.jsonl> [--digest xxh3|sha256]
rage-catalog normalize <input.jsonl> <output.jsonl|-> [--digest xxh3|sha256]
rage-catalog keys <input.jsonl> [--digest xxh3|sha256]
rage-catalog schedule <input.jsonl> [--max-modules N] [--max-code-words N] [--digest xxh3|sha256]
rage-catalog gate <input.jsonl> [--events <events.jsonl>] [--covered pass-a,pass-b] [--digest xxh3|sha256]
rage-catalog parity <vectors.json>
```

`--digest` selects the key digest mode (`xxh3` default, `sha256` legacy)
and re-keys the loaded catalog; checksummed input loaded without the flag
keeps its stored mode (inferred from stored key length: 16 = xxh3,
64 = sha256). The file header (`format`/`count`/`sha256`-over-body) is
unchanged in both modes.

Input may be either raw entry JSONL (one `CatalogEntry` object per line,
fields/defaults exactly as `shader_catalog.py`, blank lines skipped) or the
checksummed catalog format (header line `{"count":N,"format":1,"sha256":…}`
followed by canonical rows sorted by `catalog_key`, each carrying its
`catalog_key`). Auto-detection: a first line with `format`+`sha256`+`count`
and no `guest_hash` selects checksummed mode, which is fail-closed — format,
SHA-256-over-body, row count, and every row's recomputed `catalog_key` must
match, mirroring `Catalog.loads`.

Exit codes: `0` ok / gate pass, `1` gate failure (`gate` only), `2`
usage/IO/parse/validation/conflict error (message on stderr).

Subcommands:

- `check` — parse + validate + dedupe/conflict-check; prints entry count.
- `normalize` — parse, dedupe (identical payload), reject same-key
  different-payload conflicts, emit checksummed JSONL byte-identical to
  Python `Catalog.dumps()` for the same entry set.
- `keys` — one compact JSON line per entry, sorted by `catalog_key`:
  `{"catalog_key":…,"guest_hash":…,"stage":…}`.
- `schedule` — AOT order mirroring `schedule_aot` (`SelectLateModules` order
  plus the large-compute FIFO split at `spirv_words > 50_000`):
  `{"graphics_queue":[…],"large_compute_fifo":[…]}` of the same summaries.
  Defaults `--max-modules 2048`, `--max-code-words 0` (unlimited).
- `gate` — evaluates the offline-computable parts of gates **G-E1…G-E7**
  (`SHADER_CATALOG_DESIGN.md` §8) and prints one canonical JSON report:
  - G-E1 key correctness: sensitivity self-checks on a catalog entry
    (variant/back-hash/pipeline-state change exactly the intended keys).
    Full G-E1 still requires parity vs the C++ identities — not done here.
  - G-E2 discovery coverage: `reported` only (entry/state counts, large-count).
    100%-of-covered-pass verification needs a manifest inventory input, which
    this tool does not consume.
  - G-E3 zero late compiles / G-E4 foreground large compute: computed from
    `--events` exactly as Python `evaluate_gate` (late events on uncovered
    passes are reported, never passed). Without `--events`: `not_evaluated`.
  - G-E5 persistence: checksum/count/key verification on load plus a
    dumps→loads round-trip equality check.
  - G-E6 startup cost: `reported`, with the CLI wall-clock `elapsed_ms`
    inserted by the `gate` driver; no threshold is asserted offline.
  - G-E7 no correctness/I/O regression: `not_evaluated` — requires pixel
    comparison against a reference run; not computable by this tool.
  Overall `ok` requires G-E1 (or empty catalog), G-E3, G-E4, G-E5 to not fail.
- `parity <vectors.json>` — verify computed module/pipeline/catalog keys and
  the byte-exact catalog text against Python-generated vectors.

## Digest modes

Default (`xxh3`): 16-hex XXH3-64 keys mirroring the C++ identities (below).
Legacy (`sha256`): 64-hex keys from the original Python prototype —
canonical JSON + SHA-256 over `DOMAIN` + u64-LE length-framed parts,
including the prototype's `mods` quirk (`[module_key]` when
`pipeline == ""`). Both modes are implemented in Rust and Python and are
selected per-entry (`module_key("sha256")` / `module_key_with(Sha256)`),
per-catalog (`Catalog(digest=…)` / `Catalog::with_digest_mode`), or via
CLI `--digest`. `Catalog.loads`/`Catalog::loads` infers the mode from the
stored key length.

Parity with `shader_catalog.py` is exact in both modes and tested:

- Canonical serialization replicates Python `json.dumps(obj, sort_keys=True,
  separators=(",", ":"))` with default `ensure_ascii=True`: sorted keys,
  no spaces, `"`/`\` and `\n \r \t \b \f` escapes, every other character
  outside `0x20..=0x7e` as lowercase `\uXXXX` (astral characters as UTF-16
  surrogate pairs), duplicate object keys last-wins.
- `_digest` replicates `hashlib.sha256` over
  `b"kyty-native-backend-shader-catalog-v1\x00"` followed by each part prefixed
  with its length as little-endian `u64`; sha256 module/pipeline/catalog key
  field selection is reproduced field-for-field.
- Shared test vectors live in `tests/vectors.json` (12 entries incl.
  back-hash, variant/pipeline changes, bare module, large/small compute,
  mesh-as-compute, verified/binary-saved states, plain/prlib flags, and a
  non-ASCII/escape-heavy entry), plus schedule, gate, and invalidation cases.
  Regenerate them from the Python prototype with:

  ```sh
  python3 tools/native-backend/rust-catalog/tools/gen_vectors.py
  ```

  `cargo test` then checks digests, byte-for-byte `Catalog.dumps()` text,
  scheduling, gate accounting, invalidation reasons, and the CLI
  (`normalize`/`check`/`keys`/`gate` exit codes, corruption rejection).

Intentional divergences from the Python prototype (all fail-closed, none
affect digests for schema-valid inputs):

- Integers are `i64`; non-integer numbers (floats/exponents) parse as generic
  JSON but are rejected in typed entry/event fields. Python would accept a
  float and re-serialize it; the catalog schema is integer-only.
- Typed fields are strictly typed (string/int/bool only, unknown entry fields
  rejected); Python's dataclass constructor would coerce/raise differently.
- Rust strings cannot hold lone UTF-16 surrogates; `\ud800`-style escapes
  without a valid pair are parse errors. Python can represent them but cannot
  encode them to UTF-8 for hashing/dump.
- Duplicate JSON keys keep the last value (matching Python `json.loads` into
  a dict); error message wording for malformed headers/keys differs in a few
  corners where Python raises `KeyError`/`TypeError`.

## XXH3 digest parity (exact serialization)

XXH3-64 is implemented std-only in Rust (`src/xxh3.rs`) and Python
(`shader_catalog.py: xxh3_64`), ported from the in-tree spec
`3rdparty/xxHash/doc/xxhash_spec.md` (xxHash v0.8.3; the local cargo
registry cache contains no `xxhash-rust` crate, and nothing was fetched).
Only the unseeded `XXH3_64bits` form is used — the C++ identity call sites
pass no seed/secret. Known vectors for every length class
(0, 1–3, 4–8, 9–16, 17–128, 129–240, >240 incl. multi-block) are asserted
in both test suites; they were generated by compiling the in-tree
`XXH3_64bits`. Note: in-tree v0.8.3 yields `XXH3_64bits("") =
0x2d06800538d394c2` (the spec formula agrees); the sometimes-quoted
`...94c4` value does not match this tree.

C++ identities (`pipelineManifestFormat.cpp:1191-1240`, `IR::Writer`/`Io`
in `recompiler/ir/Serialize.h:23-168` — `Io` writes arithmetic/enum
values as raw host bytes, vectors as `u32 count` + raw elements):

```
ManifestModuleIdentity(module, static_state):
  IoAll(u8 stage, u64 code_hash, u64 back_hash, u32 user_data_count,
        u32 push_data_cursor, ResourceSpecialization)
  [u8 modes iff (runtime_samplers | runtime_buffers<<1 | generic_graphics<<2) != 0]
  Raw(static_state.data(), size_bytes)
  [u64 XXH3_64bits(function_code words) iff function_code non-empty]
  -> XXH3_64bits(all bytes)

ManifestPipelineIdentity(pipeline):   // key copy with stage_ids zeroed
  IoAll(array<u32,4> stages, bool plain_pixel)
  Raw(&key, sizeof(key))
  [Raw("prlib", 5) iff pre_rasterization_library]
  -> XXH3_64bits(all bytes)
```
`GraphicsPipelineKeyHash` (`pipelineState.cpp:37`) is plain
`XXH3_64bits(&key, sizeof(key))` over the packed `GraphicsPipelineKey`
(`#pragma pack(1)`: `stage_ids[4]` (32 B) + rendering (44 B) +
vertex-input (322 B) + static params (130 B, 134 B under
`ANYPS5_KYTY`); sizes asserted in `pipelineManifestFormat.cpp:46-52`).

Catalog (`xxh3` mode) byte layouts — same order/encodings, with the
documented adaptations for fields a catalog entry does not carry:

- module: `u8 ShaderType ordinal` (`unknown` 0, `vs` 1, `ps` 2, `cs` 3,
  `ms` 4, `gs` 5 = GCN local/`ShaderType::Local`, `hs` 6, `ts` 7),
  `u64 guest_hash`, `u64 guest_back_hash` (0 if empty),
  `u32 user_data_count`, `u32 push_data_cursor`,
  `u32 0, u32 0, u32 0` (empty `ResourceSpecialization` vectors),
  raw `variant` bytes (stands in for `static_state`; modes/linked
  suffixes omitted — no catalog fields; key switches are assumed already
  encoded in the variant blob, as C++ encodes them into `static_state`).
- pipeline: `u32 stages[4]` presence encoding (own graphics slot
  vs/hs/gs/ps = 0/1/2/3 → `0`, others `NoStage` = `UINT32_MAX`; C++
  stores manifest module indices, which a catalog row does not know),
  `u8 plain_pixel`, raw `pipeline` bytes (stands in for the zeroed
  `GraphicsPipelineKey` bytes), `prlib` (5 B) iff
  `pre_rasterization_library`. Float modes are **not** in the C++
  pipeline identity (they ride alongside in `ManifestPipeline`).
- catalog (no C++ counterpart): XXH3 over `DOMAIN` + u64-LE
  length-framed parts `[scope_title, float_modes, device_digest,
  compiler_stamp, module_key_hex, pipeline_key_hex, stage]` — the
  usability stamps the C++ identities exclude (design §2.3) invalidate
  the catalog row without creating a new guest variant.

Verification (three-way): `gen_xxh3_vectors.py` emits
`tools/native-backend/xxh3_entry_vectors.tsv` from the shared
`tests/vectors.json` entries; `tools/xxh3_parity_vectors.cpp` (host
`clang++` + in-tree `xxhash.c`, no production code linked) independently
rebuilds the layouts above and prints the identity keys;
`gen_xxh3_vectors.py --check` diffs them against the Python values, and
`cargo test` diffs Rust against the same vectors. All 12 entries match.

Residual (honest): parity is exact for the mapped subset above. It is
not a literal call into `ManifestModuleIdentity` on a real
`ManifestModule` — no catalog field decodes to `ResourceSpecialization`,
a `#pragma pack(1)` `GraphicsPipelineKey`, `function_code`, or manifest
stage indices. Feeding these keys to `PipelineCache` remains out of
scope until production integration constructs real manifest records.

## Layout

```
Cargo.toml            zero-dependency crate (lib + rage-catalog bin)
rust-toolchain.toml   floating stable, like rust-probe (pin is a follow-up)
src/xxh3.rs           XXH3-64 (seed 0, default secret), all length classes
src/sha256.rs         SHA-256 + domain-separated digest (legacy mode)
src/json.rs           JSON parser + Python-compatible canonical serializer
src/catalog.rs        CatalogEntry, DigestMode, identity bytes, dumps/loads
src/gates.rs          invalidation, schedule_aot, evaluate_gate, G-E* report
src/main.rs           CLI (check/normalize/keys/schedule/gate/parity, --digest)
tests/vectors.json    Python-generated parity vectors (do not hand-edit)
tests/parity.rs       parity + CLI integration tests
tools/gen_vectors.py  regenerates tests/vectors.json from shader_catalog.py
tools/xxh3_parity_vectors.cpp  C++ XXH3 identity probe (in-tree xxhash.c)
../gen_xxh3_vectors.py         TSV generator + C++ output checker
../xxh3_entry_vectors.tsv      generated C++ probe input (12 entries)
```

Integration status: **not wired into CMake or the C++ build** (default-OFF,
standalone). The module boundary and the conditional CMake `IMPORTED`
wiring sketch for the integrator are in
`docs/dev/experimental/RUST_CATALOG_INTEGRATION.md`.
