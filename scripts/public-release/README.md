# Public export rules

These files are the single source of truth for `scripts/sync-public.sh`.
Changing them changes the sanitized export.

## `exclude-paths.txt`

Directories and exact paths removed from the public tree and history:
runtime/precompile capture directories, pipeline caches, and the
title-specific SGD5 tooling and its discovery note.

## `exclude-globs.txt`

File patterns removed from the public tree and history: game packages,
executables and modules, game-derived shader/pipeline stores, credentials,
archives, and the remaining `sgd5*.py` tooling.

## `redactions.txt`

Applied to file contents with `--replace-text` and to commit/tag messages
with `--replace-message`. It covers personal paths, GitHub token shapes, the
commercial title, its title IDs, its publisher and the FPKG source filename.

## `mailmap.txt`

Maps only these project-internal identities to
`kleinergoo7 <348551191+kleinergoo7@users.noreply.github.com>`:

- `anykyty@local`
- `box2@local`
- `verification@localhost`
- `review@localhost`
- `anyps5@localhost`
- `anyps5developer@localhost`

All other authors, including gmail.com, users.noreply.github.com, simnjs.fr
and the other upstream contributors, are preserved unchanged.

## `post_filter.py`

Removes the CMake test registration for the excluded SGD5 unit test. It is
idempotent.

## `verify-public.sh`

Read-only verification: `git fsck`, banned-term checks in HEAD, commit
messages and history, personal-path and token checks, PEM classification,
forbidden-extension scan, and a size report. Exits non-zero on failure.

PEM private-key headers are allowed only in the classified test fixtures
under `core/libs/prx/libSceLibreSsl*/tests/` and `core/libs/tests/`; see
`SECURITY.md` at the repository root.
