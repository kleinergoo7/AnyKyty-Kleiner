#!/usr/bin/env python3
"""Build the ready-to-run Windows PGO training archive.

The archive is produced by the normal release packager (so it carries the same
runtime DLLs, launcher, docs and instrumented libraries), then the training
wrapper, instructions, profile directory and training manifest are appended.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import subprocess
import sys
import zipfile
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
    parser.add_argument("--stem", default="AnyKyty-Windows-x86-64-v3-PGO-Training")
    parser.add_argument("--abi-test", type=Path, required=True, help="guest_sysv_variadic_abi_tests.exe")
    args = parser.parse_args(argv)

    args.output.mkdir(parents=True, exist_ok=True)
    package_release.package(
        "windows",
        args.build.resolve(),
        args.output.resolve(),
        args.version,
        formats=("zip",),
        bundle=True,
        stem=args.stem,
    )

    archive = args.output / (args.stem + ".zip")
    with zipfile.ZipFile(archive, "a", compression=zipfile.ZIP_DEFLATED, compresslevel=9, strict_timestamps=False) as bundle:
        for source in (HERE / "run-training.cmd", HERE / "PGO-TRAINING.md", HERE / "run-abi-tests.cmd"):
            bundle.write(source, arcname=source.name)
        bundle.write(args.abi_test.resolve(), arcname="guest_sysv_variadic_abi_tests.exe")
        bundle.writestr("profiles/.keep", b"")
        info = {
            "project": "AnyKyty",
            "purpose": "Windows PGO training build",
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
                "ANYPS5_KYTY_DLL": cache_value(args.build, "ANYPS5_KYTY_DLL"),
                "ANYPS5_KYTY_DLL_PGO": cache_value(args.build, "ANYPS5_KYTY_DLL_PGO"),
            },
            "profile_environment": {
                "LLVM_PROFILE_FILE": "profiles-<timestamp>\\anykyty-%p-%m.profraw",
                "KYTY_PGO_DIR": "profiles-<timestamp>",
                "KYTY_PGO_WRITE_SECONDS": "10",
            },
            "instructions": "Run run-training.cmd, exercise representative titles, exit normally, return anykyty-pgo-profiles-<timestamp>.zip.",
            "built_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        }
        bundle.writestr("training-info.json", json.dumps(info, indent=2) + "\n")

    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    (args.output / (args.stem + ".sha256")).write_text(f"{digest}  {archive.name}\n", encoding="utf-8")
    print(archive)
    print(digest)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
