# Provenance

## Source

| Item | Value |
|---|---|
| Private development repository | local `simnJS/AnyPS5` repository |
| Source branch | `release/v0.1.0` |
| Source commit | `0131a76014adbae567d84d4c92162fa04c993253` ("release: complete licence coverage for the vendored package reader") |
| Public history base (after filtering) | `33b7b4284f71a5f64b42413c10e39438b1447c71` |
| Public release commit (this tree) | the commit that introduces this file; see `git log -1` |
| Public branch | `main` (v0.2.x Windows test tags live on `m2-capture-replay`) |
| Licence | GPL-2.0 (`LICENSE`, unchanged) |

Only `release/v0.1.0` was exported. Its ancestor `integrate/final` is included;
the unvalidated `infra/import-residency` branch is not part of this repository. No other private branch or tag is
included. Upstream release tags and private `checkpoint/*` tags were dropped
because they refer to pre-sanitization objects and would confuse this
repository's own versioning.

## Upstream

AnyKyty is built on AnyPS5 and the Kyty graphics core:

- AnyPS5: <https://github.com/simnJS/AnyPS5>, <https://github.com/boykopovar/AnyPS5>
- KytyPS5: <https://github.com/KytyPS5/KytyPS5>

**Upstream attribution is preserved.** Commit authors, author dates, commit
messages (apart from the redactions listed below), copyright headers and
licence files are retained. The filter did not squash, reorder or drop
upstream commits.

## Method

The public history was produced with `git filter-repo` from a fresh
`--no-local --single-branch` clone of the source branch:

1. Delete all tags.
2. Remove build/runtime capture directories and game material with
   `--invert-paths` (see the list below).
3. Apply path, token and commercial-title redactions to file contents with
   `--replace-text`, and to commit/tag messages with `--replace-message`.
4. Normalize only project-internal identities with `--mailmap`.
5. Rebuild the repository, add the public-release files, and commit them as
   the release commit.

The same rules are encoded in `scripts/sync-public.sh` and
`scripts/public-release/`, so the export is reproducible.


## Release launcher and documentation

The vendored package sources include `core/kyty/common/pkg/README-LICENSE.md`
(GPL-2.0-only, Kyty MIT notice, SharpEmu attribution). `archiveReader.*` carries
SPDX `GPL-2.0-only` identifiers.

The release commit adds `launcher/` and the v0.1.0 `docs/` set from the release
staging tree. They are source-only: no `__pycache__`, `*.pyc`, test logs,
internal result reports or prebuilt binaries are committed. The launcher's
64-test CPU-only suite was run during finalization.

## Rust Windows quickstart

`rust/anykyty/` replaces the shipped Python/PowerShell quickstart with the
self-contained `AnyKyty.exe`. It uses these crates, pinned by
`rust/anykyty/Cargo.lock`:

- `anyhow` (MIT OR Apache-2.0)
- `libloading` (ISC)
- `zstd` and `zstd-sys` (MIT; zstd itself is BSD-3-Clause)
- `rfd` (MIT) and its `windows-sys` dependency (MIT OR Apache-2.0)

The generated `AnyKyty.exe` is statically linked and does not ship these as
separate DLLs. The developer/test Python under `tools/` and `launcher/tests/`
is not part of the Windows quickstart.

## Excluded paths and extensions

Directories:

- `runtime/`, `precompile/`, `captures/`, `capture/`, `.cache/`
- `_PipelineCache/`, `compute-v1/`
- `core/kyty/common/pkg/kraken/REVIEW.md` (internal decoder log)
- `tools/titles.json` (real title/test manifest)
- `tools/tests/test_title_run.py` (reads the removed title catalog)
- `packaging/evidence/`
- `RESULT.md`, `docs/RESULT.md`, `launcher/RESULT.md`,
  `launcher/TEST_OUTPUT.txt` (internal reports and logs)
- `docs/dev/SGD5_DISCOVERY.md`
- `tools/precache/sgd5.py`, `tools/precache/sgd5_dump.py`,
  `tools/tests/test_sgd5.py` and `tools/precache/sgd5*.py`

File patterns:

- Game packages, executables and modules: `*.fpkg`, `*.pkg`, `*.elf`,
  `*.prx`, `*.sprx`, `*.self`, `*.kbl`
- Game data and shader/pipeline stores: `*.kpm`, `*.shaders`, `*.sdat`,
  `*.pfs`, `*.bin`, `*.spv`, `*e4f5*`, `*acab*`
- Credentials: `*.pem`, `*.key`, `*.p12`, `*.pfx`, `*.env`, `id_rsa*`,
  `id_ed25519*`, `cookies.txt`
- Archives: `*.zip`, `*.tar.gz`, `*.7z`

None of these patterns matched a file that remains in the public tree. The
history scan before filtering found no FPKG, game executable/module, `runtime/`
or `precompile/` path, so no ordinary source file was removed.

## Renamed files

The title-specific loader helpers were renamed to neutral names, with includes
and symbols updated:

- the old title-specific loader headers are now
  `.../loader/game6Title.h` and `.../loader/game6PageFree.h`

## Redactions

File contents and commit/tag messages:

| Category | Replacement |
|---|---|
| Private home directory and descendants | `$HOME` / `AnyKyty` |
| Container-home path | removed |
| Private work directory path | `AnyKyty` |
| Full commercial title and its initialisms | `Game 6` / `Game 5` |
| Commercial title IDs | `Game 6` / `Game 5` |
| Game codename word | `Game 6` |
| Generic title/savedata placeholders (`PPSA…`, `CUSA…`) | `GAME00000` (same 9-character width) |
| Another title's module names and a shareware example | `Game 6` / `game6` |
| Concatenated title prefix | `GAME6` |
| Publisher name | `the publisher` |
| GitHub token shapes | `[REDACTED_*]` |

The exact machine-readable rules are in
`scripts/public-release/redactions.txt`. That file uses bracketed character
classes so the rule file itself does not contain the terms it removes.

## Author normalization

Only these project-internal identities were mapped to
`kleinergoo7 <348551191+kleinergoo7@users.noreply.github.com>`:

| Original identity | Replacement |
|---|---|
| `anykyty@local` | `kleinergoo7 <348551191+kleinergoo7@users.noreply.github.com>` |
| `box2@local` | `kleinergoo7 <348551191+kleinergoo7@users.noreply.github.com>` |
| `verification@localhost` | `kleinergoo7 <348551191+kleinergoo7@users.noreply.github.com>` |
| `review@localhost` | `kleinergoo7 <348551191+kleinergoo7@users.noreply.github.com>` |
| `anyps5@localhost` | `kleinergoo7 <348551191+kleinergoo7@users.noreply.github.com>` |
| `anyps5developer@localhost` | `kleinergoo7 <348551191+kleinergoo7@users.noreply.github.com>` |

No gmail.com, users.noreply.github.com, simnjs.fr or other recognized
upstream contributor identity was rewritten. The exact mailmap is
`scripts/public-release/mailmap.txt`.

## Test-only key material

PEM private-key headers in the tree are test fixtures under
`core/libs/prx/libSceLibreSsl*/tests/` and `core/libs/tests/`. They are
generated keys used to test PEM/X.509/TLS parsing, are not used at runtime,
and are not credentials. See `SECURITY.md`. No real key, token or credential
was found.
