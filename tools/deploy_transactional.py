#!/usr/bin/env python3
"""Transactional deployment of PRXs + relinker into a runtime ``opt/`` tree.

Replaces the manual ``cp -a *.prx opt/libs`` which has silently deployed
stale artifacts before.  Deployment is:

1. manifest-verified  -- every artifact is hashed and checked against a
   build manifest (generated from the source dir, git HEAD and per-file
   sha256, or supplied with ``--manifest``).  A manifest whose revision
   differs from the detectable build-tree revision is refused, as are
   missing / hash-mismatched source artifacts.
2. staged on the same filesystem as the destination, then verified again.
3. swapped per-file with ``os.replace`` (atomic per file), with backups of
   the previous destinations taken first.  Any failure mid-swap rolls every
   already-swapped file back (or removes files that did not exist before).
4. refused while a game is running (``/run/app.elf`` in /proc, pgrep fallback).

A JSON receipt ``{revision, artifacts:{name:sha256}, deployed_at,
rolled_back}`` (plus diagnostic extras) is printed to stdout and, for real
deploys/rollbacks, written atomically to the receipt file.

Stdlib only.  See docs/dev/RUN_LEDGER.md.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from datetime import datetime, timezone
from pathlib import Path

SCHEMA_VERSION = 1

DEFAULT_SOURCE_LIBS = "/home/reng/arch-work/noble-linux-pristine/core/libs/libs"
DEFAULT_SOURCE_RELINKER = "/home/reng/arch-work/noble-linux-pristine/core/relinker/relinker"
DEFAULT_DEST_LIBS = "/home/reng/arch-work/anykyty-runs/2026-12-06-gta6/opt/libs"
DEFAULT_DEST_RELINKER = "/home/reng/arch-work/anykyty-runs/2026-12-06-gta6/opt/relinker"
DEFAULT_REPO = "/home/reng/arch-work/AnyKyty-Kleiner"


class DeployError(RuntimeError):
    """Refusal detected before any destination file was touched."""


class RollbackError(RuntimeError):
    """Failure during swap; destinations were rolled back best-effort."""


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="seconds").replace("+00:00", "Z")


def git_head(start: Path) -> str | None:
    """HEAD of the git repo containing ``start`` (walking up past .git), else None."""
    cur = start.resolve()
    candidates = [cur, *cur.parents]
    for cand in candidates:
        if (cand / ".git").exists():
            try:
                out = subprocess.run(
                    ["git", "-C", str(cand), "rev-parse", "HEAD"],
                    capture_output=True, text=True, timeout=20,
                )
                if out.returncode == 0 and out.stdout.strip():
                    return out.stdout.strip()
            except (OSError, subprocess.SubprocessError):
                return None
            return None
    return None


def is_game_running(extra_markers: tuple[str, ...] = ("/run/app.elf",)) -> bool:
    """True if a game ``app.elf`` process is running (/proc scan, pgrep fallback)."""
    proc = Path("/proc")
    if proc.is_dir():
        for entry in proc.iterdir():
            if not entry.name.isdigit():
                continue
            try:
                exe = os.readlink(entry / "exe")
            except OSError:
                continue
            if any(exe.endswith(m) for m in extra_markers):
                return True
    try:
        out = subprocess.run(
            ["pgrep", "-f", r"/run/app[.]elf$"],
            capture_output=True, text=True, timeout=10,
        )
        if out.returncode == 0 and out.stdout.strip():
            return True
    except (OSError, subprocess.SubprocessError):
        pass
    return False


def collect_artifacts(source_libs: Path, source_relinker: Path | None) -> list[dict]:
    """Artifact descriptors: every ``*.prx`` in source_libs plus the relinker."""
    artifacts: list[dict] = []
    if not source_libs.is_dir():
        raise DeployError(f"source libs dir missing: {source_libs}")
    for p in sorted(source_libs.glob("*.prx")):
        if p.is_file():
            artifacts.append({"name": p.name, "kind": "prx", "source": p})
    if source_relinker is not None:
        if not source_relinker.is_file():
            raise DeployError(f"source relinker missing: {source_relinker}")
        artifacts.append(
            {"name": source_relinker.name, "kind": "relinker", "source": source_relinker}
        )
    if not artifacts:
        raise DeployError(f"no artifacts found under {source_libs}")
    return artifacts


def build_manifest(source_libs: Path, source_relinker: Path | None,
                   repo: Path | None = None) -> dict:
    """Generate a manifest from the source tree + detectable git revision."""
    artifacts = collect_artifacts(source_libs, source_relinker)
    revision = git_head(source_libs) or (git_head(repo) if repo else None) or "unknown"
    entries = {}
    for a in artifacts:
        entries[a["name"]] = {
            "kind": a["kind"],
            "sha256": sha256_file(a["source"]),
            "size": a["source"].stat().st_size,
        }
    return {
        "schema_version": SCHEMA_VERSION,
        "revision": revision,
        "generated_at": utc_now(),
        "source_libs": str(source_libs),
        "source_relinker": str(source_relinker) if source_relinker else None,
        "artifacts": entries,
    }


def load_manifest(path: Path) -> dict:
    try:
        data = json.loads(path.read_text())
    except (OSError, ValueError) as e:
        raise DeployError(f"cannot read manifest {path}: {e}") from e
    if not isinstance(data.get("artifacts"), dict) or not data["artifacts"]:
        raise DeployError(f"manifest {path} has no artifacts")
    return data


def check_manifest(manifest: dict, source_libs: Path, source_relinker: Path | None,
                   expected_revision: str | None) -> dict[str, str]:
    """Verify source-tree hashes + revision against a manifest. Returns {name: sha256}."""
    revision = str(manifest.get("revision") or "unknown")
    detectable: list[tuple[str, str | None]] = [
        ("source tree", git_head(source_libs)),
    ]
    if expected_revision and revision != expected_revision:
        raise DeployError(
            f"manifest revision {revision} != expected revision {expected_revision}")
    for label, head in detectable:
        if head and revision != "unknown" and head != revision:
            raise DeployError(
                f"stale manifest: revision {revision} != {label} revision {head}; "
                "regenerate the manifest from the current build tree")
    wanted: dict[str, str] = {}
    for name, meta in sorted(manifest["artifacts"].items()):
        want = meta.get("sha256") if isinstance(meta, dict) else meta
        if not want:
            raise DeployError(f"manifest entry {name} has no sha256")
        wanted[name] = want
    present = {a["name"]: a for a in collect_artifacts(source_libs, source_relinker)}
    missing = sorted(set(wanted) - set(present))
    if missing:
        raise DeployError(f"manifest artifacts missing from source tree: {missing}")
    extra = sorted(set(present) - set(wanted))
    if extra:
        raise DeployError(
            f"source tree has artifacts not in manifest (refusing mixed deployment): {extra}")
    for name, art in present.items():
        actual = sha256_file(art["source"])
        if actual != wanted[name]:
            raise DeployError(
                f"hash mismatch for {name}: source {actual} != manifest {wanted[name]} "
                "(stale or tampered build artifact)")
    return wanted


def reception_receipt(revision: str, hashes: dict[str, str], mode: str,
                      rolled_back: bool, destinations: dict[str, str]) -> dict:
    return {
        "schema_version": SCHEMA_VERSION,
        "revision": revision,
        "artifacts": dict(sorted(hashes.items())),
        "deployed_at": utc_now(),
        "rolled_back": rolled_back,
        "mode": mode,
        "destinations": destinations,
    }


def write_receipt_atomic(path: Path, receipt: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix=".receipt-", dir=str(path.parent))
    try:
        with os.fdopen(fd, "w") as f:
            json.dump(receipt, f, indent=2, sort_keys=True)
            f.write("\n")
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def verify_only(receipt_path: Path, dest_libs: Path, dest_relinker: Path,
                expected_revision: str | None = None) -> tuple[dict, list[str]]:
    """Compare deployed files against a receipt. Returns (receipt, problems)."""
    try:
        receipt = json.loads(receipt_path.read_text())
    except (OSError, ValueError) as e:
        raise DeployError(f"cannot read receipt {receipt_path}: {e}") from e
    problems: list[str] = []
    if expected_revision and receipt.get("revision") != expected_revision:
        problems.append(
            f"receipt revision {receipt.get('revision')} != expected {expected_revision}")
    destinations: dict[str, str] = receipt.get("destinations") or {}
    artifacts: dict = receipt.get("artifacts") or {}
    if not artifacts:
        problems.append("receipt has no artifacts")
    for name, want in sorted(artifacts.items()):
        if name in destinations:
            dest = Path(destinations[name])
        elif name == dest_relinker.name and not name.endswith(".prx"):
            dest = dest_relinker
        else:
            dest = dest_libs / name
        if not dest.is_file():
            problems.append(f"missing deployed artifact: {name} ({dest})")
            continue
        actual = sha256_file(dest)
        if actual != want:
            problems.append(f"hash mismatch for {name}: deployed {actual} != receipt {want}")
    return receipt, problems


def deploy(source_libs: Path, source_relinker: Path | None,
           dest_libs: Path, dest_relinker: Path, repo: Path | None,
           manifest: dict | None, manifest_hints: dict[str, str],
           expected_revision: str | None,
           dry_run: bool = False, fail_at: str | None = None,
           skip_running_check: bool = False) -> dict:
    """Deploy transactionally; returns the receipt (also on rollback)."""
    if not skip_running_check and not dry_run and is_game_running():
        raise DeployError("a game (/run/app.elf) is running; refusing to deploy")
    if manifest is None:
        manifest = build_manifest(source_libs, source_relinker, repo)
        hashes = {n: m["sha256"] for n, m in manifest["artifacts"].items()}
    else:
        hashes = check_manifest(manifest, source_libs, source_relinker, expected_revision)
    revision = str(manifest.get("revision") or "unknown")
    artifacts = collect_artifacts(source_libs, source_relinker)

    dest_of: dict[str, Path] = {}
    for a in artifacts:
        dest_of[a["name"]] = dest_relinker if a["kind"] == "relinker" else dest_libs / a["name"]
    destinations = {n: str(p) for n, p in dest_of.items()}
    hints = dict(manifest_hints)
    if dry_run:
        receipt = reception_receipt(revision, hashes, "dry-run", False, destinations)
        receipt["would_deploy"] = sorted(hashes)
        return receipt

    dest_libs.mkdir(parents=True, exist_ok=True)
    dest_relinker.parent.mkdir(parents=True, exist_ok=True)
    # Stage on the same filesystem as the destinations (dest_libs parent).
    stage_root = Path(tempfile.mkdtemp(prefix=".deploy-stage-", dir=str(dest_libs.parent)))
    swapped: list[str] = []
    backups: dict[str, Path | None] = {}
    try:
        staged: dict[str, Path] = {}
        backup_dir = stage_root / "backup"
        backup_dir.mkdir()
        for i, a in enumerate(artifacts):
            sp = stage_root / ("relinker.stage" if a["kind"] == "relinker" else f"libs-{a['name']}")
            shutil.copy2(a["source"], sp)
            if sha256_file(sp) != hashes[a["name"]]:
                raise DeployError(f"staged copy hash mismatch for {a['name']}")
            staged[a["name"]] = sp
            dest = dest_of[a["name"]]
            if dest.exists():
                bp = backup_dir / f"{i}-{a['name']}"
                shutil.copy2(dest, bp)
                backups[a["name"]] = bp
            else:
                backups[a["name"]] = None
        # Atomic per-file swap.
        for a in artifacts:
            name = a["name"]
            os.replace(staged[name], dest_of[name])
            swapped.append(name)
            if fail_at is not None and name == fail_at:
                raise RollbackError(f"simulated failure after swapping {name} (--simulate-failure-at)")
        # Verify every deployed file.
        for name in swapped:
            if sha256_file(dest_of[name]) != hashes[name]:
                raise RollbackError(f"post-deploy hash mismatch for {name}")
    except BaseException as exc:
        # Roll back in reverse order, best effort per file.
        rollback_errors: list[str] = []
        for name in reversed(swapped):
            dest = dest_of[name]
            bp = backups.get(name)
            try:
                if bp is not None and bp.exists():
                    os.replace(bp, dest)
                elif dest.exists():
                    dest.unlink()
            except OSError as e:
                rollback_errors.append(f"{name}: {e}")
        receipt = reception_receipt(revision, hashes, "deploy", True, destinations)
        receipt["error"] = str(exc)
        if rollback_errors:
            receipt["rollback_errors"] = rollback_errors
        receipt_path = hints.get("__receipt__")
        if receipt_path:
            try:
                write_receipt_atomic(Path(receipt_path),
                                     {k: v for k, v in receipt.items() if k != "__receipt__"})
            except OSError:
                pass
        raise RollbackError(f"deployment failed and was rolled back: {exc}") from exc
    finally:
        shutil.rmtree(stage_root, ignore_errors=True)
    receipt = reception_receipt(revision, hashes, "deploy", False, destinations)
    return receipt


def _receipt_clean(receipt: dict) -> dict:
    return {k: v for k, v in receipt.items() if not k.startswith("__")}


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--source-libs", default=DEFAULT_SOURCE_LIBS)
    ap.add_argument("--source-relinker", default=DEFAULT_SOURCE_RELINKER)
    ap.add_argument("--skip-relinker", action="store_true",
                    help="deploy only the PRXs (relinker untouched)")
    ap.add_argument("--dest-libs", default=DEFAULT_DEST_LIBS)
    ap.add_argument("--dest-relinker", default=DEFAULT_DEST_RELINKER)
    ap.add_argument("--repo", default=DEFAULT_REPO,
                    help="repo used when no build-tree git revision is detectable")
    ap.add_argument("--manifest", default=None,
                    help="existing build manifest; verified against the source tree")
    ap.add_argument("--write-manifest", default=None,
                    help="generate a manifest to this path and exit (no deploy)")
    ap.add_argument("--expected-revision", default=None)
    ap.add_argument("--receipt", default=None,
                    help="receipt output path (default: <dest-libs>/../deploy-receipt.json)")
    ap.add_argument("--dry-run", action="store_true",
                    help="verify+plan only; write nothing to destinations or receipt file")
    ap.add_argument("--verify-only", action="store_true",
                    help="compare deployed files against the receipt; exit 2 on mismatch")
    ap.add_argument("--skip-running-check", action="store_true",
                    help="TESTS ONLY: do not refuse while a game is running")
    ap.add_argument("--simulate-failure-at", default=None,
                    help="TESTS ONLY: raise (and roll back) after swapping this artifact")
    args = ap.parse_args(argv)

    source_libs = Path(args.source_libs)
    source_relinker = None if args.skip_relinker else Path(args.source_relinker)
    dest_libs = Path(args.dest_libs)
    dest_relinker = Path(args.dest_relinker)
    receipt_path = Path(args.receipt) if args.receipt else dest_libs.parent / "deploy-receipt.json"

    try:
        if args.verify_only:
            receipt, problems = verify_only(receipt_path, dest_libs, dest_relinker,
                                             args.expected_revision)
            out = _receipt_clean({**receipt, "mode": "verify-only",
                                  "verified_at": utc_now(), "problems": problems})
            print(json.dumps(out, indent=2, sort_keys=True))
            if problems:
                for p in problems:
                    print(f"VERIFY FAILED: {p}", file=sys.stderr)
                return 2
            return 0

        if args.write_manifest:
            manifest = build_manifest(source_libs, source_relinker, Path(args.repo))
            wp = Path(args.write_manifest)
            wp.parent.mkdir(parents=True, exist_ok=True)
            wp.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
            print(json.dumps(manifest, indent=2, sort_keys=True))
            return 0

        manifest = load_manifest(Path(args.manifest)) if args.manifest else None
        hints = {} if args.dry_run else {"__receipt__": str(receipt_path)}
        try:
            receipt = deploy(
                source_libs, source_relinker, dest_libs, dest_relinker,
                Path(args.repo), manifest, hints, args.expected_revision,
                dry_run=args.dry_run, fail_at=args.simulate_failure_at,
                skip_running_check=args.skip_running_check)
        except RollbackError as e:
            # deploy() already wrote a rolled_back receipt when a receipt path
            # was hinted; rebuild a minimal one for stdout if needed.
            print(str(e), file=sys.stderr)
            rolled_path = receipt_path
            if not args.dry_run and rolled_path.exists():
                try:
                    print(rolled_path.read_text(), end="")
                except OSError:
                    pass
            return 3
        clean = _receipt_clean(receipt)
        if not args.dry_run:
            write_receipt_atomic(receipt_path, clean)
        print(json.dumps(clean, indent=2, sort_keys=True))
        return 0
    except DeployError as e:
        print(f"refusing: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
