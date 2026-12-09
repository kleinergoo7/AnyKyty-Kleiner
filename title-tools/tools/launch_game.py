#!/usr/bin/env python3
"""Launch the prepared AnyKyty title in the current userspace.

Builds the same launch context as the Tk launcher, adds run-only safety and
diagnostic variables, and execs the game. The prepared run root is resolved
from ``ANYKYTY_RUN_ROOT`` (see ``_runroot.py``); no chroot, container or host
helper is entered at runtime.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path

from _runroot import resolve_data_dir, run_root

RUN_ROOT = run_root()
LAUNCHER = RUN_ROOT / "opt" / "launcher"
DATA_DIR = resolve_data_dir(RUN_ROOT)
sys.path.insert(0, str(LAUNCHER))

from anykyty_launcher.config import ConfigStore  # noqa: E402
from anykyty_launcher.runner import build_launch_context  # noqa: E402
from anykyty_launcher.util import timestamp_slug  # noqa: E402


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--key", required=True)
    ap.add_argument("--duration", type=int, default=720)
    ap.add_argument("--log", default="")
    ap.add_argument("--data-dir", default="")
    ap.add_argument("--gdb", action="store_true")
    ap.add_argument("--strace", action="store_true")
    ap.add_argument("--env", action="append", default=[])
    args = ap.parse_args()

    data_dir = Path(args.data_dir).expanduser() if args.data_dir else DATA_DIR
    store = ConfigStore(data_dir)
    profile = store.load_profile(args.key)
    if profile is None:
        raise SystemExit(f"profile not found: {args.key}")
    config = store.load_app_config()
    config.libpkgstream_path = str(RUN_ROOT / "opt" / "libs" / "libpkgstream.so")
    config.libraries_path = str(RUN_ROOT / "opt" / "libs")
    store.save_app_config(config)

    stamp = timestamp_slug()
    log_path = args.log or str(RUN_ROOT / "logs" / f"game-{stamp}.log")
    Path(log_path).parent.mkdir(parents=True, exist_ok=True)
    ctx = build_launch_context(profile, config, None, profile.settings, log_path=log_path)

    env = dict(ctx.env)
    env["ANYPS5_GPU"] = "radeon"          # guard against silent llvmpipe
    # RADV Polaris reports maxBufferSize = 4 GiB, so the single-buffer mirror
    # cannot reach the required size. The multi-segment layout is the supported
    # fallback for exactly this limit.
    env["KYTY_GUEST_MIRROR"] = "0"
    env["APS5_PROFILE_DRAW"] = "1"
    env["APS5_LOG_TIMESTAMPS"] = "1"
    env["ANYPS5_HOST_REPORT"] = "1"
    env["MESA_SHADER_CACHE_DIR"] = str(RUN_ROOT / "caches" / "mesa")
    env["XDG_CACHE_HOME"] = str(RUN_ROOT / "caches")
    Path(env["MESA_SHADER_CACHE_DIR"]).mkdir(parents=True, exist_ok=True)

    # Run in the current userspace with its own Mesa. Supply only the Ubuntu
    # libc++ runtime the optimized binaries were linked against. The runtime is
    # not tied to a container/Distrobox identity and starts no tooling.
    runtime = RUN_ROOT / "runtime-libs"
    prior = env.get("LD_LIBRARY_PATH", "")
    env["LD_LIBRARY_PATH"] = str(runtime) + (":" + prior if prior else "")
    for item in args.env:
        key, sep, value = item.partition("=")
        if not sep or not key:
            raise SystemExit(f"invalid --env {item!r}, expected KEY=VALUE")
        env[key] = value

    if args.strace:
        strace_log = RUN_ROOT / "logs" / f"strace-{stamp}.log"
        cmd = ["timeout", "--signal=TERM", "--kill-after=10", str(args.duration),
               "strace", "-f", "-tt", "-s", "128",
               "-e", "trace=mmap,munmap,memfd_create", "-o", str(strace_log),
               "--"] + list(ctx.command)
    elif args.gdb:
        cmd = ["timeout", "--signal=TERM", "--kill-after=10", str(args.duration),
               "gdb", "-q", "-batch",
               "-x", str(RUN_ROOT / "evidence" / "entry.cmds"),
               "--args"] + list(ctx.command)
    else:
        cmd = ["setarch", "x86_64", "-R", "timeout", "--signal=TERM",
               "--kill-after=20", str(args.duration)] + list(ctx.command)

    meta = {
        "stamp": stamp,
        "key": args.key,
        "cwd": ctx.cwd,
        "command": cmd,
        "log_path": log_path,
        "app_elf": ctx.app_elf,
        "pid": os.getpid(),
        "env_safety": {k: env[k] for k in (
            "ANYPS5_GPU", "APS5_PROFILE_DRAW", "APS5_LOG_TIMESTAMPS",
            "ANYPS5_HOST_REPORT", "ANYPS5_PKG", "ANYPS5_PKGSTREAM",
            "ANYPS5_INPUT_CONFIG", "ANYPS5_LOG_FILE",
            "APS5_OUTPUT_RESOLUTION", "ANYPS5_UPSCALE",
            "KYTY_ASYNC_PIPELINES", "KYTY_MEMORY_BUDGET_MB",
            "KYTY_DEVICE_MEMORY_REPORT", "KYTY_SHADER_CACHE",
            "KYTY_PIPELINE_LIBRARIES", "KYTY_NATIVE_RT", "KYTY_GUEST_MIRROR",
            "VK_DRIVER_FILES") if k in env},
    }
    (RUN_ROOT / "evidence" / f"launch-{stamp}.json").write_text(json.dumps(meta, indent=2) + "\n")
    print("LAUNCH_META " + json.dumps(meta, sort_keys=True), flush=True)

    os.chdir(ctx.cwd)
    os.execvpe(cmd[0], cmd, env)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
