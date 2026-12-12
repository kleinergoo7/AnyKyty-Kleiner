#!/usr/bin/env python3
"""Append-only run ledger for bench evidence (JSONL).

One JSON object per line in the ledger (default
``/mnt/hdd/anykyty-test/phase8-20261208/ledger/runs.jsonl``).  Each record
carries: run_id/stamp, git revision, sha256 of driver+relinker+app.elf
(configurable paths), env forwarded (parsed from a bench ``config.txt``),
a cache fingerprint (seed dir + file count/sizes), counters extracted from
``game.log`` when present (validated/replaced/native_disp/skips/frames
presenting), a verdict, and phase timings (build/prep/run/analysis when
provided; the run duration is also derived from ``result.txt`` when present).

Artifact hashes are taken from the *current* files at append time.  For
backfilled historical runs those may differ from the run-time artifacts;
pass ``--note`` to say so (backfill records do).

Subcommands::

    append-from-bench <benchdir> --stamp X --verdict Y [--ledger P]
                       [--driver P] [--relinker P] [--app-elf P]
                       [--phase-timing build=12.3]... [--note T]...
    show [--last N] [--ledger P]
    verify [--ledger P] [--driver P] [--relinker P] [--app-elf P]
    preflight-env [--allowlist CSV | --allowlist-file ...] [--inherited CSV]

``preflight-env`` is the single source of truth for the run_bench_cache.sh
preflight hook: it prints one ``WARNING ...`` line per ``KYTY_*`` variable
set in the environment that is neither allowlisted (explicitly forwarded
to the guest) nor explicitly inherited, i.e. variables that may silently
never reach the guest.  Stdlib only.  See docs/dev/RUN_LEDGER.md.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
from datetime import datetime, timezone
from pathlib import Path

SCHEMA_VERSION = 1
DEFAULT_LEDGER = "/mnt/hdd/anykyty-test/phase8-20261208/ledger/runs.jsonl"
RUN_ROOT = "/home/reng/arch-work/anykyty-runs/2026-12-06-gta6"
PROFILE_KEY = "PPSA38500-01.002.001-974ea4e5be4cbcfa"
DEFAULT_DRIVER = f"{RUN_ROOT}/opt/libs/libSceAgcDriver.prx"
DEFAULT_RELINKER = f"{RUN_ROOT}/opt/relinker"
DEFAULT_APP_ELF = (
    f"{RUN_ROOT}/distrobox-data/profiles/{PROFILE_KEY}/run/app.elf"
)
DEFAULT_REPO = "/home/reng/arch-work/AnyKyty-Kleiner"

# Explicitly-inherited KYTY_* vars understood by pipeline-reliability /
# run_session.py (set/exported by the harness itself, passed via --env or
# exported into the session).  Kept here so preflight and tests agree.
DEFAULT_INHERITED = (
    "KYTY_REQUIRE_FRESH_DEPLOY",      # harness-only, consumed by the preflight
    "KYTY_PIPELINE_CACHE_DIR",        # exported by run_bench_cache.sh into the session
    "KYTY_PIPELINE_MANIFEST_SEED",    # seeded mode, exported by the harness
    "KYTY_PIPELINE_BINARY_SEED_DIR",  # seeded mode, exported by the harness
    "KYTY_ASYNC_PIPELINES",           # always passed explicitly as --env
    "KYTY_SHADER_CACHE_STAMP",        # always passed explicitly as --env
    "KYTY_PIPELINE_CACHE_ALLOW_GROWTH",  # always passed explicitly as --env
    "KYTY_GUARD_PIXEL_LOOPS",         # harness guard: non-empty aborts the bench
    # Direct-getenv consumers in the guest reach this via the inherited
    # environment (graphicsRun.cpp LabelTraceEnabled reads std::getenv).
    # Run 6829 emitted 49,399 [kyty-label-trace] lines while preflight
    # falsely warned it "may NOT reach the guest"; treating it as inherited
    # (in addition to the explicit --env forwarding in run_bench_cache.sh
    # FORWARD_ALLOWLIST) keeps preflight honest for the direct path.
    "KYTY_LABEL_TRACE",
)


def sha256_file(path: Path) -> str | None:
    if not path.is_file():
        return None
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="seconds").replace("+00:00", "Z")


def artifact_entry(path_str: str) -> dict:
    p = Path(path_str)
    entry: dict = {"path": str(p), "sha256": None, "size": None}
    if p.is_file():
        entry["size"] = p.stat().st_size
        entry["sha256"] = sha256_file(p)
    return entry


def parse_config_txt(benchdir: Path) -> dict:
    """Parse bench config.txt: first lines, forwarded_env lines, cache listing ignored."""
    cfg: dict = {"forwarded_env": {}, "raw_lines": {}}
    path = benchdir / "config.txt"
    if not path.is_file():
        return cfg
    for line in path.read_text(errors="replace").splitlines():
        line = line.strip()
        if line.startswith("forwarded_env "):
            item = line[len("forwarded_env "):].strip()
            if "=" in item:
                k, v = item.split("=", 1)
                cfg["forwarded_env"][k.strip()] = v
            continue
        if "=" in line and line.split("=", 1)[0].replace("_", "").isalnum():
            k, v = line.split("=", 1)
            # First line is space-separated k=v pairs (mode=.. stamp=..).
            for token in line.split():
                if "=" in token:
                    tk, tv = token.split("=", 1)
                    cfg["raw_lines"].setdefault(tk, tv)
            cfg["raw_lines"].setdefault(k.strip(), v.strip())
    return cfg


_RE_NATIVE_DISP = re.compile(r"\bnative_disp=(\d+)")
_RE_PM4_DISP = re.compile(r"\bpm4_disp=(\d+)")
_RE_VALIDATED_EQ = re.compile(r"\bvalidated[=:\s]+(\d+)")
_RE_REPLACED_EQ = re.compile(r"\breplaced[=:\s]+(\d+)")
_RE_SKIPS_SINCE = re.compile(r"since start (\d+) draws, (\d+) dispatches")
_RE_SKIPPED_EQ = re.compile(r"\bskipped[=:\s]+(\d+)")
_RE_FRAMES_PRESENTING = re.compile(r"(\d+)\s+frames presenting", re.I)
_RE_PRESENTED = re.compile(r"\bpresent(?:ed|ing)(?:[:=]\s*|\s+)(\d+)\s*frames", re.I)
_RE_FLIPS = re.compile(r"\b(\d+)\s+flips\b")
_RE_VALIDATED_SITES = re.compile(r"validated sites", re.I)


def extract_counters(game_log: Path | None, frame_profile_txt: Path | None = None) -> dict:
    """Counters from game.log (last cumulative value wins); frame-profile fallback.

    Keys: validated, replaced, native_disp, skips, frames_presenting (null
    when no pattern matched), plus diagnostic extras (pm4_disp,
    validated_sites_lines, flips, frames_profile_total).
    """
    counters: dict = {
        "validated": None, "replaced": None, "native_disp": None,
        "skips": None, "frames_presenting": None,
        "pm4_disp": None, "validated_sites_lines": 0,
        "flips": None, "frames_profile_total": None,
    }
    if game_log is not None and game_log.is_file():
        with game_log.open(errors="replace") as f:
            for line in f:
                m = _RE_NATIVE_DISP.search(line)
                if m:
                    counters["native_disp"] = int(m.group(1))
                m = _RE_PM4_DISP.search(line)
                if m:
                    counters["pm4_disp"] = int(m.group(1))
                m = _RE_VALIDATED_EQ.search(line)
                if m:
                    counters["validated"] = int(m.group(1))
                m = _RE_REPLACED_EQ.search(line)
                if m:
                    counters["replaced"] = int(m.group(1))
                m = _RE_SKIPS_SINCE.search(line)
                if m:
                    counters["skips"] = int(m.group(1)) + int(m.group(2))
                m = _RE_FRAMES_PRESENTING.search(line) or _RE_PRESENTED.search(line)
                if m:
                    counters["frames_presenting"] = int(m.group(1))
                if _RE_VALIDATED_SITES.search(line):
                    counters["validated_sites_lines"] += 1
        if counters["frames_presenting"] is None:
            # Generic fallback: last "[..] summary of the last ..s, N frames"
            # is a window, not cumulative presenting; only used via flips below.
            pass
    if frame_profile_txt is not None and frame_profile_txt.is_file():
        text = frame_profile_txt.read_text(errors="replace")
        m = re.search(r"FrameProfile:\s*(\d+) frames in [\d.]+ s", text) or \
            re.search(r"^(\d+) frames in [\d.]+ s", text, re.M)
        if m:
            counters["frames_profile_total"] = int(m.group(1))
        m = re.search(r"game: \d+ submits, (\d+) flips", text)
        if m:
            counters["flips"] = int(m.group(1))
            if counters["frames_presenting"] is None:
                counters["frames_presenting"] = int(m.group(1))
        if counters["skips"] is None:
            m = re.search(r"\bskipped (\d+)\b", text)
            if m:
                counters["skips"] = int(m.group(1))
    return counters


def cache_fingerprint(benchdir: Path, cfg: dict) -> dict:
    seed_dir = cfg.get("raw_lines", {}).get("base")
    cache_dir: Path | None = None
    for name in ("PipelineCache.run", "PipelineCache"):
        cand = benchdir / name
        if cand.is_dir():
            cache_dir = cand
            break
    fp: dict = {
        "seed_dir": seed_dir,
        "cache_dir": str(cache_dir) if cache_dir else None,
        "cache_from_config": cfg.get("raw_lines", {}).get("cache"),
        "file_count": 0,
        "total_bytes": 0,
        "top_level": [],
    }
    if cache_dir is None:
        return fp
    for root, _dirs, files in os.walk(cache_dir):
        for fn in files:
            try:
                fp["total_bytes"] += (Path(root) / fn).stat().st_size
                fp["file_count"] += 1
            except OSError:
                continue
    try:
        for entry in sorted(cache_dir.iterdir(), key=lambda p: p.name):
            info: dict = {"name": entry.name, "is_dir": entry.is_dir()}
            if entry.is_file():
                info["size"] = entry.stat().st_size
            fp["top_level"].append(info)
    except OSError:
        pass
    return fp


def parse_result_txt(benchdir: Path) -> dict:
    out: dict = {}
    path = benchdir / "result.txt"
    if path.is_file():
        for token in path.read_text(errors="replace").split():
            if "=" in token:
                k, v = token.split("=", 1)
                out[k] = v
        if out.get("start") and out.get("end"):
            try:
                fmt = "%Y-%m-%dT%H:%M:%S%z"
                # date -Iseconds may include a colon in tz; %z handles +01:00 in py3.7+.
                s = datetime.strptime(out["start"], fmt)
                e = datetime.strptime(out["end"], fmt)
                out["run_duration_s"] = round((e - s).total_seconds(), 3)
            except ValueError:
                try:
                    s = datetime.fromisoformat(out["start"])
                    e = datetime.fromisoformat(out["end"])
                    out["run_duration_s"] = round((e - s).total_seconds(), 3)
                except ValueError:
                    pass
    return out


def read_records(ledger: Path) -> tuple[list[dict], list[str]]:
    records: list[dict] = []
    errors: list[str] = []
    if not ledger.is_file():
        return records, errors
    for i, line in enumerate(ledger.read_text(errors="replace").splitlines(), 1):
        line = line.strip()
        if not line:
            continue
        try:
            records.append(json.loads(line))
        except ValueError as e:
            errors.append(f"line {i}: invalid JSON: {e}")
    return records, errors


def append_record(ledger: Path, record: dict, force: bool = False) -> bool:
    """Append one JSONL record. Returns False if the run_id already exists."""
    existing, _ = read_records(ledger)
    run_id = record.get("run_id") or record.get("stamp")
    if not force and run_id and any(
            (r.get("run_id") == run_id or r.get("stamp") == run_id) for r in existing):
        return False
    ledger.parent.mkdir(parents=True, exist_ok=True)
    line = json.dumps(record, sort_keys=True)
    with ledger.open("a") as f:
        f.write(line + "\n")
        f.flush()
        os.fsync(f.fileno())
    return True


def build_record(benchdir: Path, stamp: str | None, verdict: str,
                 driver: str, relinker: str, app_elf: str,
                 phase_timings: dict, notes: list[str]) -> dict:
    cfg = parse_config_txt(benchdir)
    raw = cfg.get("raw_lines", {})
    game_log = benchdir / "game.log"
    frame_profile = benchdir / "frame-profile.txt"
    result = parse_result_txt(benchdir)
    timings: dict = {"build": None, "prep": None, "run": None, "analysis": None}
    for k, v in phase_timings.items():
        timings[k] = v
    if timings.get("run") is None and result.get("run_duration_s") is not None:
        timings["run"] = result["run_duration_s"]
    run_stamp = stamp or raw.get("stamp") or benchdir.name
    record: dict = {
        "schema_version": SCHEMA_VERSION,
        "run_id": run_stamp,
        "stamp": run_stamp,
        "recorded_at": utc_now(),
        "bench_dir": str(benchdir),
        "mode": raw.get("mode"),
        "git_revision": raw.get("revision"),
        "config_date": raw.get("date"),
        "artifacts": {
            "driver": artifact_entry(driver),
            "relinker": artifact_entry(relinker),
            "app_elf": artifact_entry(app_elf),
        },
        "artifact_hash_timing": "append_time_current_files",
        "env_forwarded": cfg.get("forwarded_env", {}),
        "cache_fingerprint": cache_fingerprint(benchdir, cfg),
        "counters": extract_counters(
            game_log if game_log.is_file() else None,
            frame_profile if frame_profile.is_file() else None),
        "game_log_present": game_log.is_file(),
        "verdict": verdict,
        "phase_timings": timings,
        "result_rc": result.get("rc"),
        "notes": notes,
    }
    return record


def preflight_warnings(env: dict | os._Environ[str] | None = None,
                       allowlist: tuple[str, ...] = (),
                       inherited: tuple[str, ...] = DEFAULT_INHERITED) -> list[str]:
    """WARNING lines for KYTY_* vars set but neither forwarded nor inherited."""
    env = os.environ if env is None else env  # type: ignore[assignment]
    allowed = set(allowlist) | set(inherited)
    warnings: list[str] = []
    for name in sorted(env):
        if not name.startswith("KYTY_"):
            continue
        if name in allowed:
            continue
        warnings.append(
            f"WARNING preflight: {name} is set in the outer environment but is "
            "not in the forward allowlist and not explicitly inherited; "
            "it may NOT reach the guest (not forwarded via --env)"
        )
    return warnings


def _csv_tuple(values: list[str] | None) -> tuple[str, ...]:
    if not values:
        return ()
    out: list[str] = []
    for v in values:
        out.extend(x.strip() for x in v.split(",") if x.strip())
    return tuple(out)


def cmd_append_from_bench(args: argparse.Namespace) -> int:
    benchdir = Path(args.benchdir)
    if not benchdir.is_dir():
        print(f"bench dir missing: {benchdir}", file=sys.stderr)
        return 2
    timings: dict[str, float] = {}
    for item in args.phase_timing or []:
        if "=" not in item:
            print(f"bad --phase-timing {item!r} (want name=seconds)", file=sys.stderr)
            return 2
        k, v = item.split("=", 1)
        try:
            timings[k.strip()] = float(v)
        except ValueError:
            print(f"bad --phase-timing value {item!r}", file=sys.stderr)
            return 2
    record = build_record(benchdir, args.stamp, args.verdict,
                          args.driver, args.relinker, args.app_elf,
                          timings, list(args.note or []))
    ledger = Path(args.ledger)
    if not append_record(ledger, record, force=args.force):
        print(f"run_id {record['run_id']} already in ledger {ledger}; "
              "use --force to append anyway", file=sys.stderr)
        return 2
    print(json.dumps(record, sort_keys=True))
    return 0


def cmd_show(args: argparse.Namespace) -> int:
    ledger = Path(args.ledger)
    records, errors = read_records(ledger)
    for e in errors:
        print(f"ledger error: {e}", file=sys.stderr)
    if args.last is not None:
        records = records[-args.last:] if args.last > 0 else []
    for r in records:
        print(json.dumps(r, sort_keys=True))
    return 0


def cmd_verify(args: argparse.Namespace) -> int:
    ledger = Path(args.ledger)
    records, errors = read_records(ledger)
    overrides = {"driver": args.driver, "relinker": args.relinker, "app_elf": args.app_elf}
    mismatches: list[dict] = [
        {"run_id": None, "artifact": None, "error": e} for e in errors]
    checked = 0
    for r in records:
        run_id = r.get("run_id") or r.get("stamp")
        artifacts = r.get("artifacts") or {}
        for kind in ("driver", "relinker", "app_elf"):
            entry = artifacts.get(kind) or {}
            want = entry.get("sha256")
            if not want:
                continue
            checked += 1
            path = Path(overrides[kind] or entry.get("path") or "")
            actual = sha256_file(path) if str(path) else None
            if actual is None:
                mismatches.append({"run_id": run_id, "artifact": kind,
                                   "path": str(path), "expected": want, "actual": None,
                                   "error": "file missing"})
            elif actual != want:
                mismatches.append({"run_id": run_id, "artifact": kind,
                                   "path": str(path), "expected": want, "actual": actual})
    summary = {"ledger": str(ledger), "records": len(records),
               "hashes_checked": checked, "mismatches": mismatches}
    print(json.dumps(summary, indent=2, sort_keys=True))
    return 2 if mismatches else 0


def cmd_preflight_env(args: argparse.Namespace) -> int:
    allowlist: tuple[str, ...] = ()
    if args.allowlist_file:
        text = Path(args.allowlist_file).read_text()
        allowlist = tuple(sorted(set(re.findall(r"[A-Za-z_][A-Za-z0-9_]*", text))))
    else:
        allowlist = _csv_tuple(args.allowlist)
    inherited = _csv_tuple(args.inherited) or DEFAULT_INHERITED
    if args.extra_inherited:
        inherited = inherited + _csv_tuple(args.extra_inherited)
    for line in preflight_warnings(os.environ, allowlist, inherited):
        print(line)
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("append-from-bench")
    p.add_argument("benchdir")
    p.add_argument("--stamp", default=None)
    p.add_argument("--verdict", default="unknown")
    p.add_argument("--ledger", default=os.environ.get("KYTY_LEDGER_FILE", DEFAULT_LEDGER))
    p.add_argument("--driver", default=DEFAULT_DRIVER)
    p.add_argument("--relinker", default=DEFAULT_RELINKER)
    p.add_argument("--app-elf", default=DEFAULT_APP_ELF)
    p.add_argument("--phase-timing", action="append", default=None,
                   help="name=seconds, repeatable (build/prep/run/analysis)")
    p.add_argument("--note", action="append", default=None)
    p.add_argument("--force", action="store_true",
                   help="append even if this run_id is already in the ledger")
    p.set_defaults(func=cmd_append_from_bench)

    p = sub.add_parser("show")
    p.add_argument("--last", type=int, default=None)
    p.add_argument("--ledger", default=os.environ.get("KYTY_LEDGER_FILE", DEFAULT_LEDGER))
    p.set_defaults(func=cmd_show)

    p = sub.add_parser("verify")
    p.add_argument("--ledger", default=os.environ.get("KYTY_LEDGER_FILE", DEFAULT_LEDGER))
    p.add_argument("--driver", default=None)
    p.add_argument("--relinker", default=None)
    p.add_argument("--app-elf", default=None)
    p.set_defaults(func=cmd_verify)

    p = sub.add_parser("preflight-env")
    p.add_argument("--allowlist", action="append", default=None,
                   help="comma-separated KYTY_* names forwarded via --env (repeatable)")
    p.add_argument("--allowlist-file", default=None,
                   help="file whose identifiers are taken as the allowlist")
    p.add_argument("--inherited", action="append", default=None,
                   help="comma-separated explicitly-inherited names (replaces default set)")
    p.add_argument("--extra-inherited", action="append", default=None)
    p.set_defaults(func=cmd_preflight_env)

    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
