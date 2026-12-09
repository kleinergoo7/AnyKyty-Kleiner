#!/usr/bin/env python3
"""Session orchestrator and safety watchdog for one AnyKyty run.

The game is spawned as a direct child of this shell and shares its namespaces,
X11 display and DRM devices. Only builds use the Ubuntu 24.04 rootfs through
noble-run.sh; the runtime does not enter it and starts no container tooling,
host-exec helper or environment. This process monitors kernel MCE/GPU faults,
temperature, free RAM/disk and the run log. VRAM usage is recorded but is NOT a
kill criterion: the runtime's adaptive budget is left free to use VRAM.
"""

from __future__ import annotations

import json
import os
import re
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path

from _runroot import resolve_data_dir, run_root

ROOT = run_root()
TOOLS = Path(__file__).resolve().parent
LOGS = ROOT / "logs"
EVIDENCE = ROOT / "evidence"
KEY = "GAME00000-01.002.001-<profile-id>"
# The legacy on-disk label is accepted, but new trees use `data`.
DATA_DIR = resolve_data_dir(ROOT)
PROFILE_RUN = DATA_DIR / "profiles" / KEY / "run"
APP_MARK = str(DATA_DIR / "profiles") + os.sep

KERNEL_FATAL = [
    (re.compile(r"mce:\s*\[Hardware Error\]", re.I), "MCE hardware error"),
    (re.compile(r"Machine Check", re.I), "machine check"),
    (re.compile(r"uncorrected error", re.I), "uncorrected error"),
    (re.compile(r"amdgpu.*ring .*timeout", re.I), "amdgpu ring timeout"),
    (re.compile(r"amdgpu.*(GPU reset|soft reset)", re.I), "amdgpu GPU reset"),
    (re.compile(r"GPU hang", re.I), "GPU hang"),
]
LOG_FATAL = [
    (re.compile(r"VK_ERROR_DEVICE_LOST|ErrorDeviceLost"), "device lost"),
    (re.compile(r"ring gfx timeout|GPU reset", re.I), "GPU ring/reset"),
    (re.compile(r"vkAllocateMemory.{0,120}(-2|OUT_OF_DEVICE_MEMORY)", re.I), "vkAllocateMemory OOM"),
    (re.compile(r"std::bad_alloc|Out of memory|MemoryError", re.I), "host OOM"),
]
D16 = re.compile(r"512x512.*D16|D16.*512x512", re.I)

TEMP_LIMIT = 95.0
MEMAVAIL_LIMIT_KIB = 1024 * 1024      # 1 GiB
SWAP_LIMIT_KIB = 24 * 1024 * 1024     # 24 GiB
DISK_LIMIT = 1.5 * 1024 ** 3
STALL_LIMIT = 600.0


def now() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%S")


def read_int(path: Path) -> int:
    try:
        return int(path.read_text().strip())
    except Exception:
        return 0


def journal_since(epoch: int) -> str:
    try:
        p = subprocess.run(["journalctl", "-k", "--since", f"@{epoch}", "--no-pager", "-o", "short-iso"],
                           capture_output=True, text=True, timeout=20)
        return p.stdout
    except Exception as e:  # noqa: BLE001
        return f""  # keep quiet


def app_pids() -> list[int]:
    pids = []
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        try:
            exe = os.readlink(entry / "exe")
        except OSError:
            continue
        if exe.endswith("/run/app.elf") and str(ROOT) in exe:
            pids.append(int(entry.name))
    return pids


def kill_tree(pgid: int, note: str) -> None:
    try:
        os.killpg(pgid, signal.SIGTERM)
    except OSError:
        pass
    time.sleep(10)
    try:
        os.killpg(pgid, signal.SIGKILL)
    except OSError:
        pass


def main() -> int:
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--data-dir", default="")
    ap.add_argument("--duration", type=int, default=720)
    ap.add_argument("--gdb", action="store_true")
    ap.add_argument("--strace", action="store_true")
    ap.add_argument("--mem-limit-mib", type=int, default=1024)
    ap.add_argument("--env", action="append", default=[])
    ns = ap.parse_args()
    mem_limit_kib = max(64, ns.mem_limit_mib) * 1024
    data_dir = Path(ns.data_dir).expanduser() if ns.data_dir else DATA_DIR
    LOGS.mkdir(parents=True, exist_ok=True)
    EVIDENCE.mkdir(parents=True, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    session_log = LOGS / f"session-{stamp}.log"
    summary = EVIDENCE / f"session-{stamp}.json"
    logf = session_log.open("w", buffering=1)

    def out(msg: str) -> None:
        line = f"[{now()}] {msg}"
        print(line, flush=True)
        logf.write(line + "\n")

    start_epoch = int(time.time())
    out(f"session start epoch={start_epoch} key={KEY}")
    out("VRAM is monitored but is NOT an abort criterion (adaptive budget).")

    env = dict(os.environ)
    runtime = ROOT / "runtime-libs"
    prior = env.get("LD_LIBRARY_PATH", "")
    env["LD_LIBRARY_PATH"] = str(runtime) + (":" + prior if prior else "")
    env_cmd = ["python3", str(TOOLS / "launch_game.py"),
               "--key", KEY, "--duration", str(ns.duration),
               "--data-dir", str(data_dir)]
    if ns.gdb:
        env_cmd.append("--gdb")
    if ns.strace:
        env_cmd.append("--strace")
    for item in ns.env:
        env_cmd.extend(["--env", item])
    spawn_cwd = str(ROOT)
    out("spawn: " + " ".join(env_cmd))
    proc = subprocess.Popen(env_cmd, stdout=logf, stderr=subprocess.STDOUT,
                            start_new_session=True, cwd=spawn_cwd, env=env)

    abort = {"reason": "", "time": ""}
    stop = threading.Event()
    events: list[str] = []

    def watch() -> None:
        last_size = -1
        last_growth = time.time()
        last_seen = time.time()
        while not stop.wait(3.0):
            reasons = []

            j = journal_since(start_epoch)
            for rx, label in KERNEL_FATAL:
                if rx.search(j):
                    reasons.append(f"kernel:{label}")

            log_paths = sorted(LOGS.glob("game-*.log"))
            if log_paths:
                lf = log_paths[-1]
                try:
                    size = lf.stat().st_size
                    if size != last_size:
                        last_size = size
                        last_growth = time.time()
                    tail = lf.read_text(errors="replace")[-40000:]
                    for rx, label in LOG_FATAL:
                        if rx.search(tail):
                            reasons.append(f"log:{label}")
                    if D16.search(tail):
                        reasons.append("log:512x512 D16 allocation")
                except OSError:
                    pass

            temp = read_int(Path("/sys/class/hwmon/hwmon2/temp1_input")) / 1000.0
            if temp >= TEMP_LIMIT:
                reasons.append(f"gpu temp {temp:.1f}C")

            mem = {}
            for line in Path("/proc/meminfo").read_text().splitlines():
                k, _, v = line.partition(":")
                mem[k] = int(v.strip().split()[0])
            avail = mem.get("MemAvailable", 0)
            swap_total = mem.get("SwapTotal", 0)
            swap_free = mem.get("SwapFree", 0)
            swap_used = swap_total - swap_free
            if avail < mem_limit_kib:
                reasons.append(f"MemAvailable {avail // 1024} MiB")
            if swap_used > SWAP_LIMIT_KIB:
                reasons.append(f"swap used {swap_used // 1024} MiB")

            disk_root = PROFILE_RUN if PROFILE_RUN.exists() else ROOT
            st = os.statvfs(disk_root)
            free = st.f_bavail * st.f_frsize
            if free < DISK_LIMIT:
                reasons.append(f"disk free {free / 1024**3:.2f} GiB")

            pids = app_pids()
            if pids:
                last_seen = time.time()
            elif time.time() - last_seen > 30:
                # process exited normally; nothing to abort
                return
            if pids and time.time() - last_growth > STALL_LIMIT and time.time() - start_epoch > STALL_LIMIT:
                reasons.append(f"no log growth for {STALL_LIMIT:.0f}s")

            if reasons:
                abort["reason"] = "; ".join(dict.fromkeys(reasons))
                abort["time"] = now()
                out(f"ABORT: {abort['reason']}")
                kill_tree(proc.pid, abort["reason"])
                return

    watcher = threading.Thread(target=watch, daemon=True)
    watcher.start()

    try:
        rc = proc.wait(timeout=max(900, ns.duration + 120))
    except subprocess.TimeoutExpired:
        out("orchestrator timeout; terminating process group")
        kill_tree(proc.pid, "orchestrator timeout")
        rc = -9

    stop.set()
    watcher.join(timeout=10)

    duration = int(time.time()) - start_epoch
    j = journal_since(start_epoch)
    (EVIDENCE / f"journal-{stamp}.log").write_text(j)

    app_logs = sorted(LOGS.glob("game-*.log"))
    tail = ""
    if app_logs:
        data = app_logs[-1].read_text(errors="replace")
        tail = "\n".join(data.splitlines()[-120:])
        (EVIDENCE / f"game-tail-{stamp}.log").write_text(tail + "\n")

    mce_hits = [ln for ln in j.splitlines() if re.search(r"mce:|Machine Check|uncorrected", ln, re.I)]
    presents = [ln for ln in tail.splitlines() if "[present]" in ln]
    gpu_lines = [ln for ln in tail.splitlines() if "Selected GPU name=" in ln or "GPU name" in ln]

    result = {
        "stamp": stamp,
        "key": KEY,
        "exit_code": rc,
        "duration_seconds": duration,
        "abort": abort,
        "new_mce_lines": mce_hits,
        "present_lines": presents[-10:],
        "gpu_lines": gpu_lines[:5],
        "session_log": str(session_log),
        "game_log": str(app_logs[-1]) if app_logs else "",
    }
    summary.write_text(json.dumps(result, indent=2) + "\n")
    out(f"session end exit={rc} duration={duration}s aborted={bool(abort['reason'])}")
    out(f"summary {summary}")
    logf.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
