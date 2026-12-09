# AnyKyty-Kleiner v0.1.0 release audit notes

Date: 2026-12-05
Status: **local sanitized repository, not pushed, not public.**

## Source and hashes

| Item | Value |
|---|---|
| Source repository | local `simnJS/AnyPS5` |
| Source branch | `release/v0.1.0` |
| Source commit | `0131a76014adbae567d84d4c92162fa04c993253` |
| Filtered public base | `33b7b4284f71a5f64b42413c10e39438b1447c71` |
| Public branch | `main` |
| Public HEAD | see `git rev-parse HEAD` and the release report outside this repository |
| Licence | GPL-2.0, unchanged |

Only `release/v0.1.0` ancestry was exported. Its ancestor `integrate/final` is
included. The unvalidated `infra/import-residency` branch is absent. No other
private branch or tag is present.

## Author normalization

Exactly six project-internal identities were mapped to
`kleinergoo7 <348551191+kleinergoo7@users.noreply.github.com>`:

| Identity | Approx. commits |
|---|---|
| `anykyty@local` | 1 |
| `box2@local` | 18 |
| `verification@localhost` | 9 |
| `review@localhost` | 3 |
| `anyps5@localhost` | 2 |
| `anyps5developer@localhost` | 1 |

Total rewritten: about 34 commits. Every other author is preserved. Gmail,
users.noreply.github.com, simnjs.fr, upstream maintainers and occasional
local-hostname contributors were deliberately left untouched to avoid
misattributing upstream work.

## Paths and material removed

No game package, game executable/module, capture directory, pipeline cache or
game-derived shader store existed in the exported history. The exclusion rules
are still applied so that a future sync cannot add them.

Internal/codename material removed:

- `core/kyty/common/pkg/kraken/REVIEW.md` (internal decoder log)
- `tools/titles.json` (real title/test manifest) and
  `tools/tests/test_title_run.py`, which reads it
- `packaging/evidence/`
- `RESULT.md`, `docs/RESULT.md`, `launcher/RESULT.md`,
  `launcher/TEST_OUTPUT.txt`

Renamed title loader helpers:

- the old title-specific loader headers are now
  `.../loader/game6Title.h` and `.../loader/game6PageFree.h`

With the title catalog removed, `tools/performance_bisect.py` now requires an
explicit `titles` path, and `docs/dev/PERFORMANCE_BISECT.md` and
`docs/dev/TRACING.md` no longer point at the removed file.

Title-specific SGD5 material removed:

- `docs/dev/SGD5_DISCOVERY.md`
- `tools/precache/sgd5.py`
- `tools/precache/sgd5_dump.py`
- `tools/tests/test_sgd5.py`
- the CMake registration for the removed `precache_sgd5` test

The general `tools/graphics-precache/` and generic SGD5 format support used by
arbitrary titles were kept; they contain no commercial title, title ID or
publisher name after redaction.

Excluded patterns are listed in `scripts/public-release/exclude-paths.txt`
and `exclude-globs.txt`.

## Redactions

File contents and commit/tag messages were filtered for the categories below.
The exact machine-readable rules are
`scripts/public-release/redactions.txt`; bracketed character classes keep the
rule file itself free of the terms it removes.

- private home directory, container home and private work directory paths
- GitHub token shapes
- the full commercial title, its initialisms and its standalone short name
- its title IDs
- its concatenated package prefix
- its publisher name
- the package-site filename suffix
- the game codename word (in vendored comments) -> `Game 6`
- generic `PPSA…` / `CUSA…` placeholders -> `GAME00000` (9 characters)
- another title's module names and a shareware example -> `Game 6` / `game6`

User-reported pre-filter counts: 232 full-title occurrences, several short
forms, 4 title-ID occurrences, 47 blobs with the private home path, and 32
blobs with PEM key headers. The post-filter verification reports zero for all
banned terms, the standalone short name, personal paths and token shapes.

`core/kyty/graphics/host_gpu/renderer/cache/guestMirror.cpp` previously had a
comment using the standalone short name; it now reads `Game 6`.


## Prebuilt binaries

No prebuilt binary is included in the tree or history: no `libpkgstream.so`,
`.so`, `.prx`, `.elf`, `.dll`, `.dylib`, `.a`, `.lib`, `.exe` or `.o`.

`libpkgstream.so` is built from source vendored under
`core/kyty/common/pkg/` and `core/kyty/common/archiveReader.*`, with a
`libpkgstream` CMake target. The sources derive from KytyPS5 (GPL-2.0-only); the
Kyty MIT notice and kraken provenance are preserved in
`core/kyty/common/pkg/README-LICENSE.md` and `krakenProvenance.md`.
`archiveReader.*` carries SPDX `GPL-2.0-only` identifiers. No prebuilt binary is
committed. `core/libs/prx/libc/src/pkgstream.cpp` is a reference shim source
file only.

## PEM private keys: classification

All PEM private-key headers in the history belong to unit-test fixtures:

| File | Classification |
|---|---|
| `core/libs/prx/libSceLibreSsl3/tests/PemKeys.cpp` | test-only |
| `core/libs/prx/libSceLibreSsl3/tests/X509Sign.cpp` | test-only |
| `core/libs/prx/libSceLibreSsl3/tests/X509StoreLoadLocations.cpp` | test-only |
| `core/libs/prx/libSceLibreSsl/tests/TlsEngine.cpp` | test-only |
| `core/libs/tests/GuestLibreSslPemPrivateKey.cpp` | test-only |
| `core/libs/tests/GuestLibreSslSslIo.cpp` | test-only |
| `core/libs/tests/GuestSandboxCertificates.cpp` | test-only |
| `core/libs/tests/SslCertificateFixture.hpp` | test-only |

They are generated keys used only to exercise PEM, X.509 and TLS parsing.
They are not runtime credentials. `SECURITY.md` states this explicitly. No
real key, token or credential was found. No file was excluded for this
reason.


## Release launcher and documentation

The public release commit also adds two source-only sets from the v0.1.0
staging tree:

- `launcher/` — the Tkinter launcher source, tests, README and integration
  note. `__pycache__`, `*.pyc`, the internal `RESULT.md` and the captured
  `TEST_OUTPUT.txt` are not committed. The full CPU-only suite was run during
  finalization: 64 tests, all passing.
- `docs/` release set — `README.md`, `QUICKSTART.md`, `BUILDING.md`,
  `CONTRIBUTING.md`, `CHANGELOG.md`, `COMPATIBILITY.md`, `KNOWN_ISSUES.md`,
  `TROUBLESHOOTING.md`, `SECURITY.md`, `STATUS.md` and
  `EMULATOR6_KNOWLEDGE.md`. The internal `docs/RESULT.md` is not committed.

Both sets were scanned for banned names, private paths and prebuilt binaries
before commit; none were found. The launcher and documentation are covered by
the repository's GPL-2.0 licence unless a file states otherwise.

## Verification evidence

Raw logs are outside this repository, in the v0.1.0 release report. The
public checkout is verified by:

```
scripts/public-release/verify-public.sh
```

That script runs:

```
git fsck --full
git grep -inE "$BANNED_RE" HEAD
git log --all --format='%H %s%n%b' | grep -inE "$BANNED_RE"
git log --all -i -S<term> --format='%H'          # each banned term
git grep -nE "$PERSONAL_RE" HEAD
git log --all --format='%H %s%n%b' | grep -nE "$PERSONAL_RE"
git log --all -S<term> --format='%H'             # each personal path/token
git grep -lE 'BEGIN .*PRIVATE[ ]KEY' HEAD
git ls-tree -r --name-only HEAD | grep -iE '<forbidden extensions>'
git log --all --format= --name-only | ...       # history paths
git count-objects -vH
```

Expected results:

- `git fsck --full`: clean.
- Banned terms in HEAD, commit messages and history: zero.
- Personal paths and token shapes in HEAD, messages and history: zero.
- Forbidden extensions in HEAD and history paths: zero.
- PEM headers: only the eight classified test fixtures above.

## Uncertainties and residual risk

1. **History-wide text scan limits.** `git log -S` finds commits whose diff
   changes the occurrence count. It is reliable for the named terms but is not
   a byte-for-byte scan of every historical blob. A raw blob scan is also run
   and recorded outside this repository.
2. **Test key fixtures.** The PEM fixtures look like generated test keys. They
   were not checked for reuse outside this repository. They are safe only as
   test data; never reuse them.
3. **Upstream commit messages.** Redacting commercial-title names rewrites some
   upstream commit messages. Authorship and dates are preserved, but the
   message text is not byte-identical to upstream.
4. **Dropped tags.** Upstream release tags and private checkpoint tags were
   dropped because they point at pre-sanitization objects. Commit history
   remains.
5. **Submodules.** `3rdparty/` submodules are not vendored in this history.
   Their licences and contents are fetched from upstream at build time.
6. **No runtime validation.** Per the release constraints this work is
   CPU-only: no GPU probes, no emulator run, no `app.elf`, no precache warm.
   Verification is repository-level only.

## Blockers and pending actions

- The repository has **not** been pushed anywhere.
- The GitHub repository `kleinergoo7/AnyKyty-Kleiner` has **not** been created.
- Visibility has **not** been changed. The private repositories were not
  touched.
- Publishing requires the owner's explicit approval and the steps in
  `PUBLICATION_CHECKLIST.md`.
