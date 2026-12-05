# Publication checklist

Status: **prepared locally, not pushed, not public.**

The repository is a local sanitized export. Nothing in this checklist has
been performed on GitHub.

## Before creating the remote

- [ ] Owner has read `RELEASE_AUDIT_NOTES.md` and the independent review
      reports under `release-v0.1.0/reports/`.
- [ ] `scripts/public-release/verify-public.sh` passes in
      `$HOME/arch-work/AnyKyty-Public`.
- [ ] `git fsck --full` is clean.
- [ ] The public history contains only `release/v0.1.0` ancestry, with no
      `infra/import-residency` commit.
- [ ] The tree contains no game package, game executable/module, game data,
      `runtime/` or `precompile/` capture, proprietary SDK material, real
      credential, personal path, banned commercial-title term or prebuilt
      binary (`.so`, `.prx`, `.elf`, `.dll`, `.a`, `.lib`, `.exe`).
- [ ] PEM private-key headers are only the classified test fixtures covered
      by `SECURITY.md`.
- [ ] `tools/public-scan.sh` reports no banned terms and no generic
      `PPSA…`/`CUSA…` placeholders in HEAD or history.
- [ ] `tools/titles.json`, `tools/tests/test_title_run.py` and
      `packaging/evidence/` are absent; the performance bisector requires an
      explicit catalog and the docs point to `--titles`.
- [ ] `libpkgstream.so` is absent from git; its vendored sources and CMake
      target are present, and no prebuilt binary is committed.

## Release additions

- [ ] `launcher/` is present without `__pycache__`, `*.pyc`, `RESULT.md` or
      `TEST_OUTPUT.txt`.
- [ ] The 11-file v0.1.0 `docs/` set is present without `docs/RESULT.md`.
- [ ] The launcher CPU-only suite passes (64 tests).

## Create the private remote

- [ ] Create **`kleinergoo7/AnyKyty-Public` as a private repository**. Do not
      reuse or rename `kleinergoo7/AnyKyty` or
      the private development backup repository; both stay private and intact.
- [ ] Add the new repository as a remote and push `main`.
- [ ] Confirm GitHub secret scanning finds no credentials.
- [ ] Review the rendered README, licence and notices on GitHub.

## Before changing visibility

- [ ] Owner explicitly approves making the repository public.
- [ ] A second person or an independent review has checked the pushed tree
      and history, not only the local export.
- [ ] The release notes state that the build is experimental, that the commercial test title has
      not demonstrated sustained player-controlled gameplay, and that
      presentation cadence is not gameplay FPS.

## Only after approval

- [ ] Change visibility to public.
- [ ] Tag `v0.1.0` on the reviewed commit.
- [ ] Publish release artifacts separately, after a fresh asset scan.

Never force-push, rewrite, delete or change the visibility of the private
repositories.
