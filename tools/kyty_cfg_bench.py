import argparse
import ctypes
import datetime
import hashlib
import json
import math
import os
import platform
import statistics
import subprocess
from pathlib import Path


def peak_memory(process):
    if os.name != "nt":
        return None

    class Counters(ctypes.Structure):
        _fields_ = [("size", ctypes.c_ulong), ("faults", ctypes.c_ulong)] + [
            (name, ctypes.c_size_t)
            for name in (
                "peak_working_set", "working_set", "peak_paged_pool", "paged_pool",
                "peak_nonpaged_pool", "nonpaged_pool", "pagefile", "peak_pagefile",
            )
        ]

    counters = Counters()
    counters.size = ctypes.sizeof(counters)
    query = ctypes.WinDLL("psapi").GetProcessMemoryInfo
    query.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong]
    query.restype = ctypes.c_int
    if not query(int(process._handle), ctypes.byref(counters), counters.size):
        raise ctypes.WinError()
    return counters.peak_working_set


def cpu_time(process, iterations):
    if os.name != "nt":
        return None

    class FileTime(ctypes.Structure):
        _fields_ = [("low", ctypes.c_ulong), ("high", ctypes.c_ulong)]

        def nanoseconds(self):
            return ((self.high << 32) | self.low) * 100

    created, exited, kernel, user = (FileTime() for _ in range(4))
    query = ctypes.WinDLL("kernel32").GetProcessTimes
    query.argtypes = [ctypes.c_void_p] + [ctypes.POINTER(FileTime)] * 4
    query.restype = ctypes.c_int
    if not query(int(process._handle), ctypes.byref(created), ctypes.byref(exited),
                 ctypes.byref(kernel), ctypes.byref(user)):
        raise ctypes.WinError()
    return (kernel.nanoseconds() + user.nanoseconds()) / iterations


def run(executable, shape, count, seconds):
    command = [str(executable), "--bench", shape, str(count), str(seconds)]
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        stdout, stderr = process.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        process.kill()
        process.communicate()
        raise
    if process.returncode:
        raise RuntimeError(f"{command}: {process.returncode}\n{stdout}\n{stderr}")
    fields = dict(word.split("=", 1) for word in stdout.strip().split())
    elapsed = float(fields["elapsed_s"])
    value = float(fields["ns_per_op"])
    if not 1 <= elapsed <= 30 or not math.isfinite(value) or value <= 0:
        raise RuntimeError(f"invalid measurement: {stdout}")
    if int(fields["checksum"]) % int(fields["iterations"]):
        raise RuntimeError(f"non-deterministic checksum: {stdout}")
    return {
        "ns_per_op": value,
        "elapsed_s": elapsed,
        "iterations": int(fields["iterations"]),
        "checksum_per_op": int(fields["checksum"]) // int(fields["iterations"]),
        "peak_working_set_bytes": peak_memory(process),
        "process_cpu_ns_per_op": cpu_time(process, int(fields["iterations"])),
        "raw": stdout.strip(),
    }


def summary(rows):
    values = [row["ns_per_op"] for row in rows]
    mean = statistics.mean(values)
    result = {
        "median_ns": statistics.median(values),
        "min_ns": min(values),
        "max_ns": max(values),
        "stdev_ns": statistics.stdev(values),
        "cv_percent": statistics.stdev(values) / mean * 100,
    }
    cpu = [row["process_cpu_ns_per_op"] for row in rows]
    if all(value is not None for value in cpu):
        result["median_process_cpu_ns"] = statistics.median(cpu)
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--baseline", required=True, type=Path)
    parser.add_argument("--candidate", required=True, type=Path)
    parser.add_argument("--baseline-revision", required=True)
    parser.add_argument("--candidate-revision", required=True)
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--seconds", type=float, default=2)
    parser.add_argument("--sizes", type=int, nargs="+", default=[64, 512, 4096])
    parser.add_argument("--shapes", nargs="+", choices=["chain", "diamonds", "loops", "random"],
                        default=["chain", "diamonds", "loops"])
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.runs < 5 or not 1 <= args.seconds <= 25 or any(not 1 <= n <= 32768 for n in args.sizes):
        parser.error("use at least five runs, 1..25 seconds and sizes 1..32768")
    result = {
        "platform": platform.platform(),
        "started_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "baseline_revision": args.baseline_revision,
        "candidate_revision": args.candidate_revision,
        "seed": 707,
        "seconds": args.seconds,
        "cases": [],
    }
    for arm in ("baseline", "candidate"):
        executable = getattr(args, arm).resolve()
        digest = hashlib.sha256()
        with executable.open("rb") as stream:
            while chunk := stream.read(1024 * 1024):
                digest.update(chunk)
        result[f"{arm}_executable"] = str(executable)
        result[f"{arm}_sha256"] = digest.hexdigest()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    for shape in args.shapes:
        for count in args.sizes:
            case = {"shape": shape, "count": count, "baseline": [], "candidate": []}
            for pair in range(args.runs):
                arms = ["baseline", "candidate"] if pair % 2 == 0 else ["candidate", "baseline"]
                for arm in arms:
                    row = run(getattr(args, arm).resolve(), shape, count, args.seconds)
                    row["pair"] = pair
                    case[arm].append(row)
                    print(f"{arm} pair={pair} {row['raw']}", flush=True)
            if len({row["checksum_per_op"] for arm in ("baseline", "candidate") for row in case[arm]}) != 1:
                raise RuntimeError("benchmark checksums differ")
            before = summary(case["baseline"])
            after = summary(case["candidate"])
            case["summary"] = {
                "baseline": before,
                "candidate": after,
                "reduction_percent": (1 - after["median_ns"] / before["median_ns"]) * 100,
                "speedup": before["median_ns"] / after["median_ns"],
            }
            result["cases"].append(case)
            args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
            print(json.dumps({"shape": shape, "count": count, **case["summary"]}), flush=True)


if __name__ == "__main__":
    main()
