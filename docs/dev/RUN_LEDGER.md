# Run ledger, transactional deploy, and bench preflight (ACCEL-DEPLOY)

Three stdlib-only Python tools replace the manual `cp -a *.prx opt/libs`
deployment (stale deployments have silently invalidated evidence before)
and give every bench run a machine-readable ledger record.

| Tool | Purpose |
|---|---|
| `tools/deploy_transactional.py` | Manifest-verified, staged, per-file-atomic deploy of PRXs + relinker, with backup/rollback and a JSON receipt. |
| `tools/run_ledger.py` | Append-only JSONL run ledger at `/mnt/hdd/anykyty-test/phase8-20261208/ledger/runs.jsonl` (override: `--ledger` or `KYTY_LEDGER_FILE`). |
| `tools/test_run_ledger.py` | Self-contained fake-tree tests for both (ledger round-trip, stale detection, rollback, preflight warnings). |

## Deploy

Defaults: source = `/home/reng/arch-work/noble-linux-pristine/core/libs/libs`
(all `*.prx`) + `.../core/relinker/relinker`; destination =
`/home/reng/arch-work/anykyty-runs/2026-12-06-gta6/opt/{libs,relinker}`;
receipt = `opt/deploy-receipt.json`. All paths are flags
(`--source-libs`, `--source-relinker`, `--dest-libs`, `--dest-relinker`,
`--repo`, `--receipt`).

```bash
cd /home/reng/arch-work/AnyKyty-Kleiner

# 1. After a build, freeze what was built (git HEAD detectable from the
#    build tree + per-file sha256):
python3 tools/deploy_transactional.py --write-manifest /path/to/build-manifest.json

# 2. Deploy transactionally (refuses while /run/app.elf is running;
#    stages on the destination filesystem, verifies, swaps atomically
#    per file, rolls back on any failure):
python3 tools/deploy_transactional.py --manifest /path/to/build-manifest.json

#    ...or without a pre-written manifest (generated from the source tree):
python3 tools/deploy_transactional.py

# 3. Verify what is currently deployed against the receipt:
python3 tools/deploy_transactional.py --verify-only
#    exit 0 = match, exit 2 = missing/mismatched (stale), exit 3 = deploy
#    failed and was rolled back.

# Planning only (writes nothing, no receipt file):
python3 tools/deploy_transactional.py --dry-run
```

Behavior notes:

- **Stale refusal**: with `--manifest`, the manifest revision must match
  `--expected-revision` (if given) and the git revision detectable from
  the source tree; every source artifact must be present, no extras, and
  every hash must match the manifest. Any mismatch exits 2 *before* any
  destination file is touched.
- **Receipt** (stdout, and file for real deploys/rollbacks):
  `{revision, artifacts:{name:sha256}, deployed_at, rolled_back, mode,
  destinations}`. A rollback receipt has `rolled_back: true` and `error`.
- Only `*.prx` files plus the relinker are deployed; other files already
  in `opt/libs` (`.so` runtime libs, historical backups) are left alone.
- `--simulate-failure-at NAME` and `--skip-running-check` exist for tests;
  do not use them for real deployments.

## Run ledger

```bash
# After a bench run finishes (benchdir = the bench-… output directory):
python3 tools/run_ledger.py append-from-bench \
  /mnt/hdd/anykyty-test/phase8-20261208/pipeline-reliability/bench-<stamp> \
  --stamp <stamp> --verdict <ok|failed|...> \
  --phase-timing build=123.4 --phase-timing prep=5 --phase-timing analysis=20

python3 tools/run_ledger.py show --last 5
python3 tools/run_ledger.py verify   # exit 2 if any recorded hash no longer matches
```

Record schema (one JSON object per line; see `tools/run_ledger.py`):
`schema_version, run_id, stamp, recorded_at, bench_dir, mode,
git_revision` (from `config.txt`), `artifacts:{driver,relinker,app_elf}`
each `{path, sha256, size}` (defaults: `opt/libs/libSceAgcDriver.prx`,
`opt/relinker`, and the profile `run/app.elf`; override with
`--driver/--relinker/--app-elf`), `artifact_hash_timing`, `env_forwarded`
(parsed `forwarded_env KEY=VALUE` lines from `config.txt`),
`cache_fingerprint` (`seed_dir` from `config.txt base=`, cache dir,
`file_count`, `total_bytes`, top-level entries — file contents are *not*
hashed), `counters`, `game_log_present`, `verdict`, `phase_timings`
(build/prep/run/analysis; run duration is derived from `result.txt`
start/end when not supplied), `result_rc`, `notes`.

Counters are extracted from `game.log` (last cumulative value wins):
`native_disp` (`native_disp=N`), `validated`/`replaced` (`validated=N`,
`replaced=N`), `skips` (`since start X draws, Y dispatches`, summed),
`frames_presenting` (`N frames presenting`); diagnostics `pm4_disp`,
`validated_sites_lines`, and — falling back to `frame-profile.txt` —
`flips`, `frames_profile_total`. Missing patterns stay `null` rather than
being fabricated.

`append-from-bench` refuses a duplicate `run_id` (exit 2) unless
`--force`. **Backfilled records**: artifact hashes are taken from the
*current* files at append time, so a backfilled historical run's hashes
may differ from its run-time artifacts; say so with `--note` (the
2026-12-12 backfill of stamps `0x70726f6826`/`0x70726f6827` does).
`verify` therefore reports historical backfills as mismatches once the
deployment has moved on — that is the stale-detection working as intended.

## Preflight in `run_bench_cache.sh`

Pipeline-reliability's `run_bench_cache.sh` now, after writing
`config.txt` and **before** launching the session:

1. If `opt/deploy-receipt.json` exists, runs
   `deploy_transactional.py --verify-only` against the deployed tree and
   appends the result to `config.txt`. A mismatch prints a `WARNING
   preflight:` line; it aborts the bench (exit 2) only when
   `KYTY_REQUIRE_FRESH_DEPLOY=1`. No receipt ⇒ no check (legacy trees keep
   working).
2. Runs `run_ledger.py preflight-env --allowlist <FORWARD_ALLOWLIST>` and
   appends one `WARNING preflight: KYTY_… may NOT reach the guest` line
   per outer-environment `KYTY_*` variable that is neither allowlisted
   (forwarded via `--env`) nor explicitly inherited (the harness's own
   vars, listed as `DEFAULT_INHERITED` in `run_ledger.py`). This is
   non-fatal: the run continues, but the dropped variable is now visible
   in `config.txt` instead of silently changing (or not changing) a run.

Tool paths are overridable via `KYTY_DEPLOY_TOOL` / `KYTY_LEDGER_TOOL`.

## Tests

```bash
python3 tools/test_run_ledger.py   # 8 tests, fake trees in /tmp, stdlib only
```

Covers ledger append/show round-trip, tampered-hash stale detection
(ledger `verify` and deploy `--verify-only`), transactional rollback on a
simulated mid-swap failure, dry-run purity, stale-manifest refusal, and
preflight warning generation.

## Risks / limitations

- Deploy is atomic *per file*, not across the whole set: a crash between
  swaps can leave a mixed tree until the next deploy/rollback (the swap
  loop itself rolls back on handled failures; SIGKILL/power loss mid-loop
  cannot). Backups live only in the staging dir, which is removed after
  the swap — the receipt is the durable record.
- The game-running check scans `/proc/*/exe` for `/run/app.elf` plus a
  `pgrep -f '/run/app[.]elf$'` fallback; a game started via a differently
  pathed symlink could evade it. `run_bench_cache.sh` additionally refuses
  to *launch* over a running game.
- `verify` (ledger) compares against current files; it cannot reconstruct
  run-time artifacts for backfilled runs.
- Cache fingerprint counts/sizes only — two different caches with the
  same sizes collide. Deliberate: hashing ~200 MB seed caches per run was
  not worth it.
- The preflight's "explicitly inherited" list is a judgement call
  (`DEFAULT_INHERITED` in `run_ledger.py`); if `run_session.py`/
  `launch_game.py` env handling changes, update that list and its test.
