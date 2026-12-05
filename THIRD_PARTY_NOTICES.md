# Third-party notices — PS5 package-streaming sources (`release/pkgstream-source`)

This branch vendors the PS5 package-streaming implementation from
**KytyPS5** (`src/common/pkg/**`, `src/common/archiveReader.h/.cpp`) into
`core/kyty/common/pkg/` and `core/kyty/common/`, and builds it as the
standalone CPU-only shared library `libpkgstream.so` (see
`pkgstream/CMakeLists.txt`). The files are copied **verbatim, comments and
license headers included** (unlike the comment-stripped Kyty core import
described in `docs/dev/THIRD_PARTY_KYTY.md`).

## KytyPS5 — GPL-2.0-only

- Upstream: [KytyPS5](https://github.com/KytyPS5/KytyPS5) (a translation layer
  based on a heavily modified [Kyty](https://github.com/InoriRus/Kyty)).
- License: **GNU General Public License version 2 only (`GPL-2.0-only`)** —
  see `LICENSE` and the "License" section of the KytyPS5 `README.md`.
- The vendored container parsing (outer PFS, FIH, CNT, NAPS, inner PFS image,
  block cache, node tree, overlay readers) was adapted upstream from
  **SharpEmu** `src/SharpEmu.HLE/FileSystem/Pkg/*`
  (**GPL-2.0-only**, Copyright (C) 2026 SharpEmu Emulator Project); the
  per-file attribution comments are preserved in the vendored headers/sources.
- Provenance records shipped with the sources:
  - `core/kyty/common/pkg/krakenProvenance.md` — Kraken research provenance
    and license boundary (citation only; see below).
  - `core/kyty/common/pkg/kraken/REVIEW.md` — decoder review notes.
  - Upstream design docs (not vendored, for reference):
    KytyPS5 `docs/pkg-streaming-provenance.md` and
    `docs/pkg-kraken-format.md`.

## Kyty — MIT

- The original Kyty code by InoriRus was published under the **MIT License**,
  preserved in `core/kyty/LICENSES/Kyty-MIT.txt`
  (Copyright (c) 2021 InoriRus). KytyPS5 keeps that notice in
  `LICENSES/Kyty-MIT.txt`; this branch keeps AnyKyty's copy where it is.

## Kraken decoder — independently written, GPL-3.0-free

- The Kraken entropy decoder (`core/kyty/common/pkg/kraken/*`,
  `core/kyty/common/pkg/krakenDecoder.h`) is an **independent implementation**:
  no code was copied, translated, or mechanically ported from `ooz`,
  SharpEmu `Kraken.cs`, `pkg-to-anyps5`, PS5PCEM, LibProsperoPKG, or any other
  GPL-3.0 implementation. `krakenProvenance.md` records the format references
  as **prose/citation only**.
- No GPL-3.0 code is included anywhere in this branch's additions.

## Public-naming scrub status

- The vendored sources were scanned for game-specific references
  (game-specific titles, studios, publishers and title identifiers).
- Result: the only matches are **generic Sony content-ID format placeholders**
  (four letters plus five digits, the generic content-id shape) in
  `core/kyty/common/pkg/ps5Package.cpp` (comments) and
  `core/kyty/common/pkg/ps5Package.h` (comment) — the same placeholders
  container tooling universally uses. No real title, codename, studio, or
  publisher name appears in the vendored sources, headers, or comments.
- The public export applies additional redactions to game names and identifiers; private semantics are left untouched.
