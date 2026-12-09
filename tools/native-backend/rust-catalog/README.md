# rage-catalog (standalone, default-OFF)

Offline Rust implementation of the AOT shader-catalog prototype in
`tools/native-backend/shader_catalog.py` (workstream E / stream L6), adopted for
offline-only use by `docs/dev/experimental/RUST_EVALUATION.md` §3.3. It is a
standalone binary: no C++ runtime, CMake build, `PipelineCache`, recompiler,
Vulkan, or cache file is touched, and no output of this tool may be fed to
`PipelineCache`. See `SHADER_CATALOG_DESIGN.md` §2.3: production wire digests
must come from the C++ `ManifestModuleIdentity` / `GraphicsPipelineKeyHash`
(XXH3-64) identities — that parity is **not** claimed here (see "Digest
parity" below).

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
rage-catalog check <input.jsonl>
rage-catalog normalize <input.jsonl> <output.jsonl|->
rage-catalog keys <input.jsonl>
rage-catalog schedule <input.jsonl> [--max-modules N] [--max-code-words N]
rage-catalog gate <input.jsonl> [--events <events.jsonl>] [--covered pass-a,pass-b]
rage-catalog parity <vectors.json>
```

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

## Digest parity (vs the Python prototype) — achieved; vs C++ XXH3 — follow-up

Parity with `shader_catalog.py` is exact and tested:

- Canonical serialization replicates Python `json.dumps(obj, sort_keys=True,
  separators=(",", ":"))` with default `ensure_ascii=True`: sorted keys,
  no spaces, `"`/`\` and `\n \r \t \b \f` escapes, every other character
  outside `0x20..=0x7e` as lowercase `\uXXXX` (astral characters as UTF-16
  surrogate pairs), duplicate object keys last-wins.
- `_digest` replicates `hashlib.sha256` over
  `b"kyty-native-backend-shader-catalog-v1\x00"` followed by each part prefixed
  with its length as little-endian `u64`; module/pipeline/catalog key field
  selection (including the prototype's `mods` quirk: `[module_key]` when
  `pipeline == ""`, else `[]`) is reproduced field-for-field.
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

**XXH3 wire parity is a named follow-up, not implemented.** The local cargo
cache has no `xxhash-rust` crate and network fetching is out of scope for
this workstream, so — like the Python prototype — digests here are SHA-256
placeholders that must not feed `PipelineCache`. Closing G-E1 against the C++
store requires the emitted-field spec consumed by both sides and parity
tests vs `ManifestModuleIdentity`/`GraphicsPipelineKeyHash`, per
`RUST_EVALUATION.md` §3.3. Do not "fix" this by vendoring a hasher speculatively;
record the decision like the probe gates did.

## Layout

```
Cargo.toml            zero-dependency crate (lib + rage-catalog bin)
rust-toolchain.toml   floating stable, like rust-probe (pin is a follow-up)
src/sha256.rs         SHA-256 + domain-separated digest (Python _digest shape)
src/json.rs           JSON parser + Python-compatible canonical serializer
src/catalog.rs        CatalogEntry, keys, validation, Catalog dumps/loads
src/gates.rs          invalidation, schedule_aot, evaluate_gate, G-E* report
src/main.rs           CLI (check/normalize/keys/schedule/gate/parity)
tests/vectors.json    Python-generated parity vectors (do not hand-edit)
tests/parity.rs       parity + CLI integration tests
tools/gen_vectors.py  regenerates tests/vectors.json from shader_catalog.py
```

Integration status: **not wired into CMake or the C++ build** (default-OFF,
standalone). The module boundary and the conditional CMake `IMPORTED`
wiring sketch for the integrator are in
`docs/dev/experimental/RUST_CATALOG_INTEGRATION.md`.
