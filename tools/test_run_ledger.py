#!/usr/bin/env python3
"""Self-contained tests for run_ledger.py + deploy_transactional.py (stdlib only).

Covers: ledger append/show round-trip, stale detection (tampered hash, via
both ledger verify and deploy --verify-only), transactional rollback on a
simulated failure, dry-run purity, stale-manifest refusal, and preflight
warning generation.  All artifacts are tiny fakes in a temp dir; no GPU,
game, or real deployment is touched.

Run:  python3 tools/test_run_ledger.py [-v]
"""

from __future__ import annotations

import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import deploy_transactional as deploy_mod  # noqa: E402
import run_ledger as ledger_mod  # noqa: E402


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def run_cli(script: str, *args: str, env_extra: dict | None = None) -> subprocess.CompletedProcess:
    import os
    env = dict(os.environ)
    env.pop("KYTY_LEDGER_FILE", None)
    if env_extra:
        env.update(env_extra)
    return subprocess.run(
        [sys.executable, str(HERE / script), *args],
        capture_output=True, text=True, timeout=60, env=env)


class LedgerRoundTripTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="ledger-test-")
        self.root = Path(self._tmp.name)
        self.bench = self.root / "bench-stamp1"
        (self.bench / "PipelineCache.run" / "linked-v1").mkdir(parents=True)
        (self.bench / "config.txt").write_text(
            "mode=seeded stamp=stamp1 duration=60 window=1280x720 output=1280x720\n"
            "date=2026-12-12T00:00:00+01:00 revision=abc123\n"
            "base=/seed/base-1\n"
            "cache=/x/PipelineCache.run\n"
            "forwarded_env_count=2\n"
            "forwarded_env KYTY_FOO=1\n"
            "forwarded_env KYTY_BAR=some value\n"
            "cache_files:\nignored listing line\n")
        (self.bench / "game.log").write_text(
            "[kyty-pm4-elim] native_disp=7 pm4_disp=42\n"
            "something validated=11 replaced=3\n"
            "[kyty-skip] summary: 2 draws, since start 2 draws, 5 dispatches not executed\n"
            "10 frames presenting\n")
        (self.bench / "result.txt").write_text(
            "rc=0 start=2026-12-12T00:00:00+01:00 end=2026-12-12T00:01:30+01:00\n")
        (self.bench / "PipelineCache.run" / "a.bin").write_bytes(b"a" * 5)
        (self.bench / "PipelineCache.run" / "linked-v1" / "b.bin").write_bytes(b"b" * 7)
        self.driver = self.root / "libSceAgcDriver.prx"; self.driver.write_bytes(b"driver-v1")
        self.relinker = self.root / "relinker"; self.relinker.write_bytes(b"relinker-v1")
        self.app_elf = self.root / "app.elf"; self.app_elf.write_bytes(b"appelf-v1")
        self.ledger = self.root / "ledger" / "runs.jsonl"

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _append(self) -> subprocess.CompletedProcess:
        return run_cli(
            "run_ledger.py", "append-from-bench", str(self.bench),
            "--stamp", "stamp1", "--verdict", "ok",
            "--ledger", str(self.ledger),
            "--driver", str(self.driver), "--relinker", str(self.relinker),
            "--app-elf", str(self.app_elf),
            "--phase-timing", "build=12.5", "--note", "test backfill")

    def test_append_show_round_trip(self) -> None:
        res = self._append()
        self.assertEqual(res.returncode, 0, res.stderr)
        record = json.loads(res.stdout)
        self.assertEqual(record["run_id"], "stamp1")
        self.assertEqual(record["git_revision"], "abc123")
        self.assertEqual(record["verdict"], "ok")
        self.assertEqual(record["env_forwarded"],
                         {"KYTY_FOO": "1", "KYTY_BAR": "some value"})
        self.assertEqual(record["artifacts"]["driver"]["sha256"], sha(b"driver-v1"))
        self.assertEqual(record["artifacts"]["relinker"]["sha256"], sha(b"relinker-v1"))
        self.assertEqual(record["artifacts"]["app_elf"]["sha256"], sha(b"appelf-v1"))
        c = record["counters"]
        self.assertEqual((c["native_disp"], c["validated"], c["replaced"],
                          c["skips"], c["frames_presenting"]), (7, 11, 3, 7, 10))
        fp = record["cache_fingerprint"]
        self.assertEqual(fp["seed_dir"], "/seed/base-1")
        self.assertEqual((fp["file_count"], fp["total_bytes"]), (2, 12))
        self.assertEqual(record["phase_timings"]["build"], 12.5)
        self.assertEqual(record["phase_timings"]["run"], 90.0)  # derived from result.txt
        self.assertTrue(record["game_log_present"])
        # Duplicate stamp is refused without --force.
        self.assertEqual(self._append().returncode, 2)
        # show --last 1 round-trips the stored JSONL.
        show = run_cli("run_ledger.py", "show", "--last", "1", "--ledger", str(self.ledger))
        self.assertEqual(show.returncode, 0, show.stderr)
        shown = json.loads(show.stdout.strip().splitlines()[-1])
        self.assertEqual(shown["run_id"], "stamp1")
        self.assertEqual(shown["counters"]["native_disp"], 7)

    def test_stale_detection_tampered_hash(self) -> None:
        self.assertEqual(self._append().returncode, 0)
        ok = run_cli("run_ledger.py", "verify", "--ledger", str(self.ledger))
        self.assertEqual(ok.returncode, 0, ok.stdout)
        self.driver.write_bytes(b"driver-TAMPERED")
        bad = run_cli("run_ledger.py", "verify", "--ledger", str(self.ledger))
        self.assertEqual(bad.returncode, 2)
        summary = json.loads(bad.stdout)
        self.assertEqual(len(summary["mismatches"]), 1)
        self.assertEqual(summary["mismatches"][0]["artifact"], "driver")
        self.assertEqual(summary["mismatches"][0]["expected"], sha(b"driver-v1"))


class TransactionalDeployTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="deploy-test-")
        self.root = Path(self._tmp.name)
        self.src_libs = self.root / "build" / "libs"; self.src_libs.mkdir(parents=True)
        self.src_relinker = self.root / "build" / "relinker"
        (self.src_libs / "libA.prx").write_bytes(b"A-new")
        (self.src_libs / "libB.prx").write_bytes(b"B-new")
        self.src_relinker.write_bytes(b"relinker-new")
        self.opt = self.root / "opt"; self.dest_libs = self.opt / "libs"
        self.dest_libs.mkdir(parents=True)
        (self.src_libs / "libA.prx").chmod(0o755)
        (self.dest_libs / "libA.prx").write_bytes(b"A-old")
        (self.dest_libs / "libB.prx").write_bytes(b"B-old")
        (self.opt / "relinker").write_bytes(b"relinker-old")
        (self.dest_libs / "keep.so").write_bytes(b"untouched")
        self.receipt = self.opt / "deploy-receipt.json"
        self.dest_relinker = self.opt / "relinker"

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _deploy_cli(self, *extra: str, fail_at: str | None = None) -> subprocess.CompletedProcess:
        args = ["--source-libs", str(self.src_libs),
                "--source-relinker", str(self.src_relinker),
                "--dest-libs", str(self.dest_libs),
                "--dest-relinker", str(self.dest_relinker),
                "--receipt", str(self.receipt), "--skip-running-check", *extra]
        if fail_at:
            args += ["--simulate-failure-at", fail_at]
        return run_cli("deploy_transactional.py", *args)

    def test_deploy_happy_path_and_verify_only(self) -> None:
        res = self._deploy_cli()
        self.assertEqual(res.returncode, 0, res.stderr)
        receipt = json.loads(res.stdout)
        self.assertFalse(receipt["rolled_back"])
        self.assertEqual(receipt["artifacts"]["libA.prx"], sha(b"A-new"))
        self.assertEqual(receipt["artifacts"]["relinker"], sha(b"relinker-new"))
        self.assertEqual((self.dest_libs / "libA.prx").read_bytes(), b"A-new")
        self.assertEqual(self.dest_relinker.read_bytes(), b"relinker-new")
        self.assertEqual((self.dest_libs / "keep.so").read_bytes(), b"untouched")
        self.assertTrue(self.receipt.is_file())
        ver = self._deploy_cli("--verify-only")
        self.assertEqual(ver.returncode, 0, ver.stdout + ver.stderr)
        # Tamper -> verify-only must fail (stale detection).
        (self.dest_libs / "libA.prx").write_bytes(b"A-stale")
        bad = self._deploy_cli("--verify-only")
        self.assertEqual(bad.returncode, 2)
        self.assertIn("libA.prx", bad.stderr)

    def test_dry_run_writes_nothing(self) -> None:
        res = self._deploy_cli("--dry-run")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertFalse(self.receipt.exists())
        self.assertEqual((self.dest_libs / "libA.prx").read_bytes(), b"A-old")

    def test_rollback_on_simulated_failure(self) -> None:
        res = self._deploy_cli(fail_at="libB.prx")
        self.assertNotEqual(res.returncode, 0)
        self.assertEqual((self.dest_libs / "libA.prx").read_bytes(), b"A-old")
        self.assertEqual((self.dest_libs / "libB.prx").read_bytes(), b"B-old")
        self.assertEqual(self.dest_relinker.read_bytes(), b"relinker-old")
        receipt = json.loads(self.receipt.read_text())
        self.assertTrue(receipt["rolled_back"])
        self.assertIn("libB.prx", receipt["error"])
        # No staging litter left in opt/.
        self.assertEqual([p.name for p in self.opt.iterdir()
                          if p.name.startswith(".deploy-stage-")], [])

    def test_stale_manifest_refused(self) -> None:
        manifest = deploy_mod.build_manifest(self.src_libs, self.src_relinker, None)
        manifest["revision"] = "deadbeef-not-the-build-revision"
        manifest_path = self.root / "manifest.json"
        manifest_path.write_text(json.dumps(manifest))
        res = self._deploy_cli("--manifest", str(manifest_path),
                               "--expected-revision", "current-revision")
        self.assertEqual(res.returncode, 2)
        self.assertEqual((self.dest_libs / "libA.prx").read_bytes(), b"A-old")
        # Hash-tampered source vs. genuine manifest is also refused.
        good = deploy_mod.build_manifest(self.src_libs, self.src_relinker, None)
        good_path = self.root / "manifest-good.json"
        good_path.write_text(json.dumps(good))
        (self.src_libs / "libA.prx").write_bytes(b"A-different-build")
        res2 = self._deploy_cli("--manifest", str(good_path))
        self.assertEqual(res2.returncode, 2)
        self.assertEqual((self.dest_libs / "libA.prx").read_bytes(), b"A-old")


class PreflightWarningsTest(unittest.TestCase):
    def test_only_unforwarded_uninherited_kyty_vars_warn(self) -> None:
        env = {
            "KYTY_FORWARDED": "1",        # allowlisted -> forwarded
            "KYTY_PIPELINE_CACHE_DIR": "/x",  # explicitly inherited (harness)
            "KYTY_SILENTLY_DROPPED": "1",  # neither -> WARNING
            "KYTY_REQUIRE_FRESH_DEPLOY": "1",  # harness-only inherited
            "KYTY_LABEL_TRACE": "1",      # inherited: direct-getenv consumer
            "HOME": "/home/x",            # not KYTY_* -> ignored
            "OTHER_KYTY_LIKE": "1",       # not a KYTY_ prefix var -> ignored
        }
        warns = ledger_mod.preflight_warnings(
            env, allowlist=("KYTY_FORWARDED",))
        self.assertEqual(len(warns), 1, warns)
        self.assertIn("KYTY_SILENTLY_DROPPED", warns[0])
        self.assertIn("WARNING", warns[0])
        self.assertIn("may NOT reach the guest", warns[0])

    def test_label_trace_in_default_inherited(self) -> None:
        # 6829: KYTY_LABEL_TRACE reached the guest via direct getenv
        # (49,399 trace lines) while preflight falsely warned. It is now
        # in DEFAULT_INHERITED, so no warning even without the allowlist.
        self.assertIn("KYTY_LABEL_TRACE", ledger_mod.DEFAULT_INHERITED)
        warns = ledger_mod.preflight_warnings({"KYTY_LABEL_TRACE": "1"})
        self.assertEqual(warns, [], warns)

    def test_preflight_env_cli(self) -> None:
        res = run_cli("run_ledger.py", "preflight-env",
                      "--allowlist", "KYTY_FORWARDED",
                      env_extra={"KYTY_FORWARDED": "1", "KYTY_DROPPED_CLI": "1",
                                 "KYTY_LABEL_TRACE": "1"})
        # Outer CI env may contain other KYTY_* vars; ours must be present.
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("KYTY_DROPPED_CLI", res.stdout)
        self.assertNotIn("KYTY_FORWARDED is set", res.stdout)
        # inherited by default (direct-getenv), so never warned.
        self.assertNotIn("KYTY_LABEL_TRACE is set", res.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
