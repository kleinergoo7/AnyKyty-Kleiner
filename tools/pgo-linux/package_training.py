#!/usr/bin/env python3
"""Build the ready-to-run Linux PGO training archive."""

from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
from datetime import datetime, timezone
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import package_release  # noqa: E402


def cache_value(build: Path, name: str) -> str:
    cache = build / "CMakeCache.txt"
    if not cache.is_file():
        return ""
    for line in cache.read_text(encoding="utf-8-sig").splitlines():
        if line.startswith(name + ":"):
            return line.partition("=")[2]
    return ""


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--version", default="v0.1.0")
    parser.add_argument("--stem", default="AnyKyty-Linux-x86-64-v3-PGO-Training")
    args = parser.parse_args(argv)

    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".pgo-training-", dir=args.output) as temporary:
        temporary = Path(temporary)
        package_release.package(
            "linux",
            args.build.resolve(),
            temporary,
            args.version,
            formats=("tar.zst",),
            bundle=True,
            stem=args.stem,
        )
        bundle = temporary / (args.stem + ".tar.zst")
        staging = temporary / "tree"
        staging.mkdir()
        subprocess.run(["tar", "--zstd", "-xf", str(bundle), "-C", str(staging)], check=True)

        for source in (HERE / "run-training.sh", HERE / "PGO-TRAINING.md"):
            target = staging / source.name
            shutil.copy2(source, target)
            if source.suffix == ".sh":
                target.chmod(0o755)
        profiles = staging / "profiles"
        profiles.mkdir(exist_ok=True)
        (profiles / ".keep").write_bytes(b"")

        info = {
            "project": "AnyKyty",
            "purpose": "Linux PGO training build",
            "version": args.version,
            "archive": args.stem,
            "instrumented": True,
            "source_revision": subprocess.run(
                ["git", "-C", str(ROOT), "rev-parse", "HEAD"], capture_output=True, text=True, timeout=60
            ).stdout.strip(),
            "options": {
                "ANYPS5_PGO": cache_value(args.build, "ANYPS5_PGO"),
                "ANYPS5_PGO_DIR": cache_value(args.build, "ANYPS5_PGO_DIR"),
                "ANYPS5_LTO": cache_value(args.build, "ANYPS5_LTO"),
                "ANYPS5_MARCH": cache_value(args.build, "ANYPS5_MARCH"),
                "ANYPS5_USE_LIBCXX": cache_value(args.build, "ANYPS5_USE_LIBCXX"),
                "ANYPS5_USE_LLD": cache_value(args.build, "ANYPS5_USE_LLD"),
                "ANYPS5_KYTY_PGO_GENERATE": cache_value(args.build, "ANYPS5_KYTY_PGO_GENERATE"),
                "ANYPS5_LTO_EXCLUDE": cache_value(args.build, "ANYPS5_LTO_EXCLUDE"),
            },
            "profile_environment": {
                "LLVM_PROFILE_FILE": "profiles-<timestamp>/anykyty-%p-%m.profraw",
                "KYTY_PGO_DIR": "profiles-<timestamp>",
                "KYTY_PGO_DUMP_SECONDS": "10",
            },
            "instructions": "Run ./run-training.sh, exercise representative titles, exit normally, return anykyty-pgo-profiles-<timestamp>.tar.zst.",
            "built_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        }
        (staging / "training-info.json").write_text(json.dumps(info, indent=2) + "\n", encoding="utf-8")

        archive = args.output / (args.stem + ".tar.zst")
        subprocess.run(["tar", "-C", str(staging), "--zstd", "-cf", str(archive), "."], check=True)

    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    (args.output / (args.stem + ".sha256")).write_text(f"{digest}  {archive.name}\n", encoding="utf-8")
    print(archive)
    print(digest)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
