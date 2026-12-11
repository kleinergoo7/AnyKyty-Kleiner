# Seed merge automation (`scripts/seed_merge.py`)

Formalizes and hardens the manual merge that produced `seed-base-9`:
kpm line-union across `bench-*/PipelineCache.run` manifests, `.use` from the
largest source, compute-v1/linked-v1 file union, `.bin`/`.code` unchanged
(identical). The tool is config-gated (fingerprint refusal), validated
before anything is written, and publishes the output atomically. Inputs are
read-only; it never writes into a base/source seed dir.

```text
seed_merge.py BASE_SEED OUT_SEED SOURCE1 [SOURCE2...] [--dry-run]
              [--skip-incomplete-sources]
              [--file-conflict-policy refuse|first-wins|majority-wins]
```

`OUT_SEED` must not exist. Work is done in a sibling temp dir
`OUT_SEED.tmp.<pid>` on the same filesystem; every file and directory is
fsynced, then `os.rename` publishes the result and the parent dir is
fsynced. A failed run removes the temp dir and leaves any existing seed
untouched. Test merges must run on copies under `/tmp/opencode/...` —
never experiment in place on `seed-base-8`/`seed-base-9`.

## Exit codes

| code | meaning |
|---|---|
| 0 | success (with `--skip-incomplete-sources`, skipped sources are reported on stderr and in the summary) |
| 2 | fingerprint refusal — identity mismatch across base/sources; nothing written |
| 3 | validation failure — unparseable/truncated/incomplete input, unresolved references, corrupt linked-v1, same-name differing files; nothing written |
| 4 | I/O error — missing path, output exists, disk/rename failure |
| 5 | usage error |

## Seed layout (discovered, not hard-coded)

A seed dir (or a bench `PipelineCache.run` dir, which carries the same seed
names plus `.shaders`/`.shaders.unclean`/`nv-glcache` extras that are not
merged) contains, for title stem `T` and version stem `S` (e.g.
`PPSA38500` / `PPSA38500_01.002.001`):

- `S.kpm` — pipeline manifest (required)
- `S.code` — `KTYCODE1` shader code store (required, exactly one `*.code`)
- `S.use` — shader use order (required)
- `T.bin` — driver (Vulkan pipeline) cache (required, exactly one `*.bin`)
- `T.renderer.bin` — renderer cache (required)
- `S.compute-v1/` — per-pipeline driver binary files (optional dir)
- `T.linked-v1/` — linked compute cache files (optional dir)

Discovery fails validation if the `.code`/`.bin` anchor is missing or
ambiguous, or a required companion file is absent. That is exactly how a
partial/crashed run dir (e.g. `bench-0x70726f6742-input/PipelineCache.run`,
no `.kpm`) is detected: it is reported incomplete, never silently merged.

## Fingerprint (config gate, exit 2)

All merged inputs must share the base seed's fingerprint; any mismatch
aborts before merging with a per-field diagnostic:

- **kpm format version**: first line `# kyty pipeline manifest v<N>`; must
  match across inputs and equal the supported `ManifestFormat` (v1,
  `pipelineManifest.h`).
- **`.code` store sanity**: magic must be `KTYCODE1` and size must equal
  the base's. (Full record-chain tiling is a validation step, below.)
- **driver-cache `.bin` identity**: file size + SHA-256 of the first
  64 header bytes (`KytyPC2:<build>:<dev>:<drv>:<sig…>`).
- **`.renderer.bin` identity**: same size + header-64 definition.
- **stem/title identity** and **`.use` header** (`# kyty shader use order v1`).

On top of the fingerprint, `.bin`, `.code`, and `.renderer.bin` must be
**byte-identical (full SHA-256) to the base's** in every merged source;
the output copies them from the base. A source whose code store legitimately
grew cannot be merged by this tool — that is a deliberate refuse, matching
the manual merge's "`.bin`/`.code` unchanged (identical)" invariant.

## Merge semantics

Order of sources: base first, then CLI order. "Added" counts in the report
are relative to the accumulated union in that order.

### kpm manifest — line union with per-kind keys

The loader (`LoadManifest`, `pipelineManifestFormat.cpp`) dedupes `M`
lines by module id with `emplace` (**first wins**, later duplicates are
counted skipped), keeps every distinct `P` pipeline, and `SaveManifest`
re-emits sorted, unique lines. The merge mirrors that:

- **`M` key = module id** (token 2, 12-hex hash of the module text).
  First wins. Identical repeats dedupe. *Same id with differing text is a
  validation failure*, not a silent drop: ids are 48-bit truncated hashes,
  so a conflict means corruption or collision, and the loader's first-wins
  drop would hide it.
- **`P` key = the whole line.** There is no smaller key: pipelines sharing
  `v=`/`p=`/float-modes differ legitimately in rendering state or the
  `plain` flag (seed-base-9 itself contains 748 such same-`v`/`p` differing
  lines; deduping by prefix would lose real pipelines). Identical lines
  dedupe; differing lines both survive — exactly the manual line-union.
- **`T` key = layout key** (token 2). First wins; differing text conflicts
  fail validation (mirrors `SaveManifest`'s unique-by-key).

Output order is deterministic and matches `SaveManifest` grouping (and
seed-base-9): header, `M` lines sorted lexicographically (by id), `P`
lines sorted, `T` lines by key.

Validation of every input kpm (stricter than the loader, by design —
truncation must not pass silently):

- file must end with `\n` (the loader counts a final unterminated line as
  bad; here it fails the source), no blank lines, no CR, ASCII only;
- header must match `# kyty pipeline manifest v<N>`;
- `M` lines: 12-hex id, known stage (`vs|ps|cs|mesh|ls|hs|tes`),
  `code=<16hex>` required, no duplicate keys within a line;
- `P` lines: no duplicate keys, stage refs (`v/h/d/p=`) are 12-hex ids;
- `T` lines: 16-hex key;
- unknown line kinds fail (the loader ignores/drops them; for a merge
  tool that is corruption until proven otherwise);
- per-source integrity: every `P` stage ref resolves to an `M` id **in the
  same source**, and every `M code=` hash occurs in that source's `.code`
  store (record-chain index, below). Post-merge both checks are repeated
  against the union / base `.code`.

### `.code` store validation

Mirrors `IndexCachedShaderCode` (`RtProbeCache.cpp`): `KTYCODE1` magic,
then records `(u64 hash, u32 words, u32 compressedBytes)` + payload must
exactly tile the file (zero-size or overrunning records = truncation
failure). The hash set is indexed by seeking over payloads (no
decompression); `hash=0` metadata records are tiled but not indexed.

### compute-v1 / linked-v1 — file union, no overwrite

Names must match `<16hex>-<16hex>.bin` (compute) / `<16hex>.bin` (linked);
zero-length files fail. Every file is internally validated first:

- **compute-v1** (`RestorePipelineBinary` format in `shaders.cpp`):
  `KYTYCB1\0` magic, header/record keys well-sized, header device/pipeline
  keys hash (XXH3-64) to the filename halves, records block + blobs tile
  the file exactly, per-record XXH3-64(blob) equals the stored checksum.
- **linked-v1**: see below.

Only then are same-name files compared (SHA-256). Byte-identical files
dedupe. A differing same-name file is a **conflict** and the tool never
silently overwrites or picks a winner:

- `--file-conflict-policy refuse` (default): validation failure (exit 3),
  listing every conflicting variant (source, size, SHA-256 prefix).
- `first-wins`: keep the earliest source's (base, then CLI order) variant.
- `majority-wins`: keep the most-replicated variant, tie → earliest source.

The opt-in policies exist because driver-captured compute binaries are
not byte-deterministic across runs: benches `6741`–`6745` contain exactly
two such names (`…-23ebd5b38758a56e.bin`, `…-c0fd613b630d0816.bin`, same
sizes, both variants internally valid) while linked-v1 has none. Either
variant passes the runtime's own key/checksum validation and a refused
binary simply recompiles, so keeping one validated variant is safe — but
it is always reported (stderr `FILE CONFLICT … kept variant from …` plus
per-source dropped counts), and choosing the policy is an explicit
operator decision recorded in the command line.

Linked-v1 files must satisfy the format's own integrity:
8-byte little-endian XXH3-64 checksum of the remainder (as in
`ReadLinkedComputeCache`) and `8 < size ≤ 64 MiB`. XXH3 is computed via
the system `libxxhash.so.0` when present; if it is unavailable the report
says so explicitly and checksum verification is skipped (SHA-256 conflict
detection still applies). Manifests do not literally name these files —
they are content/key-addressed lookups at runtime — so "referenced files
exist" is enforced as: post-merge manifest references resolve (above),
every union file is well-formed, and orphans are harmless (counted in the
report, never invented).

### `.use` — from the source with max total

The output `.use` is copied verbatim from the merged input (base included)
with the **largest total entry count** (non-marker lines after the header;
tie-break: larger file size, then base-first order). Rationale: `.use` is
an ordered use-history, not a unionable set — interleaving two histories
would fabricate an order neither run had — so the manual merge's "use from
largest" is kept, with "largest" made precise as entry count. `.use`
inputs are validated (header, LF-terminated, entries are 16-hex or
single-letter section markers `S`/`T`/`W`/…).

### `.bin` / `.renderer.bin` / `.code`

Copied byte-identically from the **base** seed (identity verified above).

### Unclean markers

A `<stem>.shaders.unclean` file in a source (created at session start,
removed on clean save — `pipelineWarmup.cpp`) is reported per source but
does not by itself disqualify the seed components: it marks the *`.shaders`
store*, which this tool does not merge. The seed files themselves are
accepted only if they pass the parse/reference/checksum validation above.
Missing/truncated components (no `.kpm`, unterminated last line, `.code`
chain not tiling, …) fail the source regardless of markers.

### Incomplete sources

By default an incomplete/invalid source fails the whole merge (exit 3).
`--skip-incomplete-sources` merges the complete sources only and reports
each skip on stderr and in the summary (`SKIPPED: …`) — use it to build a
candidate from the surviving runs, then decide promotion manually. Skips
are whole-source for structural incompleteness; since SEEDMERGE2 a source
missing only its `.kpm` (fatal-exit runs never flush the manifest) still
contributes its validated compute-v1/linked-v1 file union and `.use`, but
zero M/P/T lines — its unflushed manifest lines are unknowable and refused
loudly per source. Validated files are self-checksummed, so file-union
membership does not depend on manifest coherence.

## Testing performed (2026-12-10, copies only)

All runs used the originals read-only as inputs and wrote outputs only
under `/tmp/opencode/seedtest/`. Synthetic mini-seeds verified every exit
code (0/2/3/4/5), first-wins/majority-wins vs refuse on planted conflicts,
and atomic no-overwrite behavior. Real runs:

- strict (default): exit 3 at `bench-0x70726f6742-input/PipelineCache.run`
  (missing `.kpm`) — nothing written;
- `--skip-incomplete-sources` + refuse: exit 3 listing the 2 compute-v1
  conflicts (above) with all variants — nothing written;
- candidate build `--skip-incomplete-sources
  --file-conflict-policy majority-wins` → `/tmp/opencode/seedtest/seed-base-10`
  (exit 0, atomically renamed). Independently re-verified after the build:
  output `.bin`/`.code`/`.renderer.bin` SHA-256-equal to seed-base-9,
  `.use` byte-equal to bench-6744's, output kpm exactly the line-union of
  seed-base-9 + benches 6741/6744/6745, both conflicted files hold the
  majority variant, no `.shaders*` files copied. Promotion to a real seed
  dir is a manual, separate step (main-session decision).
