#!/usr/bin/env python3
"""Sample a running AnyPS5/Kyty process and the host memory it lives in.

The tool is deliberately read-only: it only reads /proc, /sys and log files, so
it is safe to run next to a live runtime test. Every missing file is treated as
"not available" instead of raising.

Typical use while a run is already going:

    tools/profile_runtime.py --pid "$(pgrep -x app.elf)" --out /tmp/run.jsonl

It writes one JSON object per sample to --out and a summary next to it
(<out>.summary.json), then prints a peak/median table. If a log contains
``[kyty-startup] guest_entry`` the summary is split into before/after phases.

Exit codes: 0 success, 2 bad arguments, 3 target process never existed.
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import re
import statistics
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterable

MIB = 1024 * 1024
KIB = 1024


# ---------------------------------------------------------------------------
# Safe readers and parsers
# ---------------------------------------------------------------------------


def read_text(path: str | os.PathLike[str]) -> str | None:
    try:
        return Path(path).read_text(errors="replace")
    except (OSError, ValueError):
        return None


def read_int(path: str | os.PathLike[str]) -> int | None:
    text = read_text(path)
    if text is None:
        return None
    text = text.strip()
    try:
        return int(text, 0)
    except ValueError:
        return None


def parse_kv_number(text: str) -> int | None:
    text = text.strip()
    try:
        return int(text, 0)
    except ValueError:
        pass
    try:
        return int(text)
    except ValueError:
        return None


def parse_proc_status(text: str) -> dict[str, int]:
    """Parse /proc/PID/status into a dict of byte values.

    Keys keep their kernel spelling (VmRSS, RssAnon, ...) but the values are
    bytes, not kB, so every JSONL sample uses one unit.
    """
    values: dict[str, int] = {}
    for line in text.splitlines():
        if ":" not in line:
            continue
        key, raw = line.split(":", 1)
        parts = raw.split()
        if not parts:
            continue
        number = parse_kv_number(parts[0])
        if number is None:
            continue
        unit = parts[1].lower() if len(parts) > 1 else ""
        if unit == "kb":
            number *= KIB
        elif unit == "mb":
            number *= MIB
        values[key.strip()] = number
    return values


def parse_meminfo(text: str) -> dict[str, int]:
    values: dict[str, int] = {}
    for line in text.splitlines():
        if ":" not in line:
            continue
        key, raw = line.split(":", 1)
        parts = raw.split()
        if not parts:
            continue
        number = parse_kv_number(parts[0])
        if number is None:
            continue
        unit = parts[1].lower() if len(parts) > 1 else ""
        if unit == "kb":
            number *= KIB
        values[key.strip()] = number
    total = values.get("SwapTotal")
    free = values.get("SwapFree")
    if total is not None and free is not None:
        values["SwapUsed"] = max(0, total - free)
    return values


def parse_task_stat(text: str) -> dict[str, Any] | None:
    """Parse one /proc/<pid>/task/<tid>/stat and keep the name and CPU time.

    The comm field is in parentheses and may itself contain spaces or
    parentheses, so split after the last ')' instead of tokenising the line.
    """
    start = text.find("(")
    end = text.rfind(")")
    if start < 0 or end <= start:
        return None
    comm = text[start + 1:end]
    fields = text[end + 1:].split()
    # After comm, fields[0] is state and fields[11]/fields[12] are utime/stime.
    if len(fields) < 13:
        return None
    try:
        utime = int(fields[11])
        stime = int(fields[12])
    except ValueError:
        return None
    return {"comm": comm, "cpu_ticks": utime + stime}


def sample_threads(pid: int, proc_root: str = "/proc") -> dict[str, dict[str, float]]:
    """Sum CPU time per thread name for every task of the target process."""
    tasks = Path(proc_root) / str(pid) / "task"
    try:
        entries = sorted(tasks.iterdir())
    except OSError:
        return {}
    clock = 100.0
    try:
        clock = float(os.sysconf("SC_CLK_TCK"))
    except (AttributeError, OSError, ValueError):
        pass
    totals: dict[str, dict[str, float]] = {}
    for entry in entries:
        parsed = parse_task_stat(read_text(entry / "stat") or "")
        if parsed is None:
            continue
        into = totals.setdefault(parsed["comm"], {"n": 0.0, "cpu_ticks": 0.0})
        into["n"] += 1
        into["cpu_ticks"] += parsed["cpu_ticks"]
    return {comm: {"n": value["n"], "cpu_s": value["cpu_ticks"] / clock} for comm, value in totals.items()}


def parse_smaps_rollup(text: str) -> dict[str, int]:
    values: dict[str, int] = {}
    for line in text.splitlines():
        if ":" not in line:
            continue
        key, raw = line.split(":", 1)
        parts = raw.split()
        if not parts:
            continue
        number = parse_kv_number(parts[0])
        if number is None:
            continue
        unit = parts[1].lower() if len(parts) > 1 else ""
        if unit == "kb":
            number *= KIB
        elif unit == "mb":
            number *= MIB
        values[key.strip()] = number
    return values


KYTY_MEM = re.compile(r"\[kyty-mem\]\s+(.*)")
KYTY_STARTUP = re.compile(r"\[kyty-startup\]\s+([A-Za-z0-9_]+)(.*)")
KYTY_HOST_VIEW = re.compile(
    r"\[kyty-host-view\]\s+(\d+) imports of guest memory \(([0-9.]+) MiB\),\s+(\d+) refused")
STARTUP_EVENTS = {
    "preparation_started",
    "preparation_released",
    "guest_entry",
    "guest_released",
    "first_draw",
    "first_dispatch",
}


def parse_kyty_mem(line: str) -> dict[str, Any] | None:
    match = KYTY_MEM.search(line)
    if not match:
        return None
    result: dict[str, Any] = {}
    for token in match.group(1).split():
        if "=" not in token:
            continue
        key, value = token.split("=", 1)
        number = parse_kv_number(value)
        result[key] = number if number is not None else value
    return result


def parse_kyty_host_view(line: str) -> dict[str, Any] | None:
    match = KYTY_HOST_VIEW.search(line)
    if not match:
        return None
    try:
        return {
            "imports": int(match.group(1)),
            "imported_mib": float(match.group(2)),
            "refused": int(match.group(3)),
        }
    except ValueError:
        return None


def parse_kyty_startup(line: str) -> dict[str, Any] | None:
    match = KYTY_STARTUP.search(line)
    if not match or match.group(1) not in STARTUP_EVENTS:
        return None
    event: dict[str, Any] = {"event": match.group(1)}
    for token in match.group(2).split():
        if "=" not in token:
            continue
        key, value = token.split("=", 1)
        number = parse_kv_number(value)
        event[key] = number if number is not None else value
    return event


# ---------------------------------------------------------------------------
# /proc and /sys readers
# ---------------------------------------------------------------------------


@dataclass
class LogTail:
    """Incrementally read new lines from one or more logs.

    Existing content is tailed once at startup so a profiler launched after the
    emulator still picks up the last [kyty-mem] sample and any startup markers.
    """

    paths: list[Path]
    seed_bytes: int = 512 * 1024
    offsets: dict[Path, int] = field(default_factory=dict)
    latest_mem: dict[str, Any] | None = None
    latest_host_view: dict[str, Any] | None = None
    events: list[dict[str, Any]] = field(default_factory=list)
    guest_entry_seen: bool = False

    def __post_init__(self) -> None:
        unique: list[Path] = []
        seen: set[str] = set()
        for path in self.paths:
            try:
                resolved = str(path.resolve())
            except OSError:
                continue
            if resolved in seen:
                continue
            seen.add(resolved)
            unique.append(path)
        self.paths = unique

    def _read_seed(self, path: Path) -> None:
        try:
            size = path.stat().st_size
        except OSError:
            return
        start = max(0, size - self.seed_bytes)
        try:
            with path.open("rb") as handle:
                handle.seek(start)
                data = handle.read()
        except OSError:
            return
        # A tail beginning mid-line is fine for the [kyty-...] regexes.
        for raw in data.splitlines():
            self._consume(raw.decode("utf-8", "replace"))
        self.offsets[path] = size

    def _consume(self, line: str) -> None:
        mem = parse_kyty_mem(line)
        if mem is not None:
            self.latest_mem = mem
        host_view = parse_kyty_host_view(line)
        if host_view is not None:
            self.latest_host_view = host_view
        event = parse_kyty_startup(line)
        if event is not None:
            event["wall_time"] = time.time()
            self.events.append(event)
            if event.get("event") == "guest_entry":
                self.guest_entry_seen = True

    def prime(self) -> None:
        for path in self.paths:
            self._read_seed(path)

    def poll(self) -> list[dict[str, Any]]:
        new_events: list[dict[str, Any]] = []
        for path in self.paths:
            try:
                size = path.stat().st_size
            except OSError:
                continue
            offset = self.offsets.get(path, 0)
            if size < offset:
                # Truncated/rotated: read the fresh file from the start.
                offset = 0
            if size == offset:
                continue
            try:
                with path.open("rb") as handle:
                    handle.seek(offset)
                    data = handle.read()
            except OSError:
                continue
            before = len(self.events)
            for raw in data.splitlines():
                self._consume(raw.decode("utf-8", "replace"))
            self.offsets[path] = offset + len(data)
            new_events.extend(self.events[before:])
        return new_events


def proc_text(pid: int, name: str, proc_root: str = "/proc") -> str | None:
    return read_text(os.path.join(proc_root, str(pid), name))


def sample_process(pid: int, proc_root: str = "/proc") -> dict[str, Any]:
    result: dict[str, Any] = {"alive": os.path.exists(os.path.join(proc_root, str(pid)))}
    status = proc_text(pid, "status", proc_root)
    if status is not None:
        values = parse_proc_status(status)
        result["status"] = values
        result["vm_rss"] = values.get("VmRSS")
        result["rss_anon"] = values.get("RssAnon")
        result["rss_file"] = values.get("RssFile")
        result["rss_shmem"] = values.get("RssShmem")
        result["vm_swap"] = values.get("VmSwap")
        result["vm_hwm"] = values.get("VmHWM")
        result["vm_peak"] = values.get("VmPeak")
        result["vm_size"] = values.get("VmSize")
        result["threads"] = values.get("Threads")
    rollup = proc_text(pid, "smaps_rollup", proc_root)
    if rollup is not None:
        values = parse_smaps_rollup(rollup)
        result["smaps"] = values
        result["pss"] = values.get("Pss")
        result["private"] = values.get("Private_Clean", 0) + values.get("Private_Dirty", 0)
        result["shared"] = values.get("Shared_Clean", 0) + values.get("Shared_Dirty", 0)
        result["swap_pss"] = values.get("SwapPss")
    return result


def sample_system(proc_root: str = "/proc") -> dict[str, Any]:
    text = read_text(os.path.join(proc_root, "meminfo"))
    if text is None:
        return {}
    values = parse_meminfo(text)
    return {
        "mem_total": values.get("MemTotal"),
        "mem_free": values.get("MemFree"),
        "mem_available": values.get("MemAvailable"),
        "buffers": values.get("Buffers"),
        "cached": values.get("Cached"),
        "swap_total": values.get("SwapTotal"),
        "swap_free": values.get("SwapFree"),
        "swap_used": values.get("SwapUsed"),
        "dirty": values.get("Dirty"),
        "writeback": values.get("Writeback"),
    }


def _gpu_devices(sys_root: str) -> list[Path]:
    devices: list[Path] = []
    seen: set[str] = set()
    for entry in sorted(glob.glob(os.path.join(sys_root, "card[0-9]*", "device"))):
        try:
            key = os.path.realpath(entry)
        except OSError:
            continue
        if key in seen:
            continue
        seen.add(key)
        devices.append(Path(entry))
    return devices


def _read_temperature_sensors(hwmon_dir: Path) -> dict[str, float]:
    sensors: dict[str, float] = {}
    for label_path in sorted(hwmon_dir.glob("temp*_label")):
        label = read_text(label_path)
        if label is None:
            continue
        stem = label_path.name[: -len("_label")]
        value = read_int(hwmon_dir / f"{stem}_input")
        if value is not None:
            sensors[label.strip()] = value / 1000.0
    for input_path in sorted(hwmon_dir.glob("temp*_input")):
        stem = input_path.name[: -len("_input")]
        name = stem
        if name in sensors:
            continue
        value = read_int(input_path)
        if value is not None:
            sensors[name] = value / 1000.0
    return sensors


def sample_gpu(sys_root: str = "/sys/class/drm") -> dict[str, Any]:
    devices: list[dict[str, Any]] = []
    for device in _gpu_devices(sys_root):
        name = None
        for candidate in ("product_name", "uevent"):
            text = read_text(device / candidate)
            if text:
                if candidate == "uevent":
                    for line in text.splitlines():
                        if line.startswith("DRIVER="):
                            name = line.split("=", 1)[1]
                else:
                    name = text.strip()
                break
        entry: dict[str, Any] = {
            "path": str(device),
            "name": name,
            "vram_used": read_int(device / "mem_info_vram_used"),
            "vram_total": read_int(device / "mem_info_vram_total"),
            "gtt_used": read_int(device / "mem_info_gtt_used"),
            "gtt_total": read_int(device / "mem_info_gtt_total"),
            "temps": {},
        }
        hwmons = sorted(device.glob("hwmon/hwmon*"))
        for hwmon in hwmons:
            entry["temps"].update(_read_temperature_sensors(hwmon))
        devices.append(entry)
    temps = [value for device in devices for value in device["temps"].values()]
    vram = [device["vram_used"] for device in devices if device["vram_used"] is not None]
    gtt = [device["gtt_used"] for device in devices if device["gtt_used"] is not None]
    return {
        "devices": devices,
        "vram_used": sum(vram) if vram else None,
        "gtt_used": sum(gtt) if gtt else None,
        "temp_max": max(temps) if temps else None,
    }


def sample_cpu_temps(sys_root: str = "/sys") -> dict[str, Any]:
    wanted = {"k10temp", "coretemp", "zenpower", "cpu_thermal", "acpitz"}
    sensors: dict[str, float] = {}
    for hwmon in sorted(glob.glob(os.path.join(sys_root, "class", "hwmon", "hwmon*"))):
        path = Path(hwmon)
        name = (read_text(path / "name") or "").strip()
        if name and name not in wanted:
            continue
        for label, value in _read_temperature_sensors(path).items():
            sensors[f"{name or 'hwmon'}:{label}"] = value
    thermal = {}
    for zone in sorted(glob.glob(os.path.join(sys_root, "class", "thermal", "thermal_zone*"))):
        zone_path = Path(zone)
        kind = (read_text(zone_path / "type") or "").strip()
        value = read_int(zone_path / "temp")
        if kind and value is not None:
            thermal[kind] = value / 1000.0
            sensors.setdefault(kind, value / 1000.0)
    values = list(sensors.values())
    return {"sensors": sensors, "thermal": thermal, "max": max(values) if values else None}


def auto_log_paths(pid: int, proc_root: str = "/proc") -> list[Path]:
    paths: list[Path] = []
    for fd in ("1", "2"):
        try:
            target = os.readlink(os.path.join(proc_root, str(pid), "fd", fd))
        except OSError:
            continue
        if not target.startswith("/"):
            continue
        path = Path(target)
        try:
            if path.is_file():
                paths.append(path)
        except OSError:
            continue
    return paths


# ---------------------------------------------------------------------------
# Sample loop and summary
# ---------------------------------------------------------------------------


def sample_once(pid: int, tail: LogTail, elapsed: float, proc_root: str, sys_root: str,
                threads: bool = True) -> dict[str, Any]:
    process = sample_process(pid, proc_root)
    system = sample_system(proc_root)
    gpu = sample_gpu(os.path.join(sys_root, "class", "drm"))
    cpu = sample_cpu_temps(sys_root)
    new_events = tail.poll()
    phase = "after_guest_entry" if tail.guest_entry_seen else "before_guest_entry"
    if not process.get("alive"):
        phase = "process_gone"
    return {
        "wall_time": time.time(),
        "elapsed": elapsed,
        "pid": pid,
        "phase": phase,
        "process": process,
        "system": system,
        "gpu": gpu,
        "cpu_temps": cpu,
        "threads": sample_threads(pid, proc_root) if threads else {},
        "kyty_mem": tail.latest_mem,
        "kyty_host_view": tail.latest_host_view,
        "kyty_events": new_events,
    }


def _flatten(sample: dict[str, Any]) -> dict[str, float]:
    """Turn a sample into the flat numeric series used by the summary."""
    out: dict[str, float] = {}

    def take(prefix: str, source: dict[str, Any], keys: Iterable[str]) -> None:
        for key in keys:
            value = source.get(key)
            if isinstance(value, (int, float)) and not isinstance(value, bool):
                out[f"{prefix}.{key}"] = float(value)

    take("proc", sample.get("process", {}),
         ("vm_rss", "rss_anon", "rss_file", "rss_shmem", "vm_swap", "vm_hwm", "vm_peak",
          "vm_size", "pss", "private", "shared", "swap_pss", "threads"))
    take("system", sample.get("system", {}),
         ("mem_total", "mem_available", "mem_free", "swap_total", "swap_used", "dirty", "writeback"))
    gpu = sample.get("gpu", {})
    take("gpu", gpu, ("vram_used", "gtt_used", "temp_max"))
    take("cpu", {"temp_max": sample.get("cpu_temps", {}).get("max")}, ("temp_max",))
    host_view = sample.get("kyty_host_view") or {}
    take("host_view", host_view, ("imports", "imported_mib", "refused"))
    for comm, entry in (sample.get("threads") or {}).items():
        if not isinstance(entry, dict):
            continue
        for key in ("n", "cpu_s"):
            value = entry.get(key)
            if isinstance(value, (int, float)) and not isinstance(value, bool):
                out[f"thread.{comm}.{key}"] = float(value)
    mem = sample.get("kyty_mem") or {}
    take("kyty", mem,
         ("seconds", "rss", "private", "malloc", "malloc_free", "pipeline_ram", "pipelines",
          "pipeline_caches", "descriptor_pools", "command_pools", "shader_modules",
          "local_usage", "local_budget", "local_vma_blocks", "outside_vma", "local_target",
          "board_usage", "board_total", "parked_local", "mirror_bound", "imported_host",
          "driver_pipeline", "driver_device_memory", "driver_buffer", "driver_image"))
    # heapN has an embedded comma-encoded tuple; keep the first field (usage) only.
    for key, value in mem.items():
        if re.fullmatch(r"heap\d+", key) and isinstance(value, str):
            first = value.split(",", 1)[0]
            number = parse_kv_number(first)
            if number is not None:
                out[f"kyty.{key}_usage"] = float(number)
    return out


@dataclass
class Stats:
    count: int
    minimum: float
    maximum: float
    median: float
    first: float
    last: float

    @property
    def delta(self) -> float:
        return self.last - self.first


def stats(values: list[float]) -> Stats | None:
    if not values:
        return None
    return Stats(
        count=len(values),
        minimum=min(values),
        maximum=max(values),
        median=statistics.median(values),
        first=values[0],
        last=values[-1],
    )


def summarize(samples: list[dict[str, Any]]) -> dict[str, Any]:
    phase_names = ["before_guest_entry", "after_guest_entry"]
    flat = [_flatten(sample) for sample in samples]
    keys = sorted({key for entry in flat for key in entry})
    summary: dict[str, Any] = {
        "samples": len(samples),
        "started_at": samples[0]["wall_time"] if samples else None,
        "ended_at": samples[-1]["wall_time"] if samples else None,
        "duration_s": samples[-1]["elapsed"] if samples else 0,
        "phases": {},
        "metrics": {},
        "kyty_events": [
            {"elapsed": sample["elapsed"], **event}
            for sample in samples
            for event in sample.get("kyty_events", [])
        ],
    }
    for name in phase_names:
        subset = [entry for entry, sample in zip(flat, samples) if sample.get("phase") == name]
        summary["phases"][name] = {
            "samples": len(subset),
            "metrics": {key: _stats_dict(stats([entry[key] for entry in subset if key in entry]))
                        for key in keys if any(key in entry for entry in subset)},
        }
    summary["metrics"] = {
        key: _stats_dict(stats([entry[key] for entry in flat if key in entry])) for key in keys
    }
    return summary


def _stats_dict(value: Stats | None) -> dict[str, Any] | None:
    if value is None:
        return None
    return {
        "count": value.count,
        "min": value.minimum,
        "peak": value.maximum,
        "median": value.median,
        "first": value.first,
        "last": value.last,
        "delta": value.delta,
    }


def human(value: float | None, key: str) -> str:
    if value is None:
        return "-"
    if key.endswith("_s") or key.endswith(".seconds"):
        return f"{value:.1f}s"
    if key.endswith(".temp_max") or "temp" in key:
        return f"{value:.1f}C"
    if key.endswith("_mib"):
        return f"{value:.1f}MiB"
    if key in {"proc.threads", "kyty.pipelines", "kyty.pipeline_caches", "kyty.descriptor_pools",
               "kyty.command_pools", "kyty.shader_modules", "host_view.imports", "host_view.refused"}:
        return f"{value:.0f}"
    if "mem_total" in key and value > 100 * MIB:
        return f"{value / MIB:.1f}MiB"
    return f"{value / MIB:.1f}MiB"


def print_summary(summary: dict[str, Any]) -> None:
    metrics = summary.get("metrics", {})
    preferred = [
        "proc.vm_rss", "proc.rss_anon", "proc.rss_file", "proc.rss_shmem", "proc.vm_swap",
        "proc.pss", "proc.private", "proc.shared", "proc.vm_hwm",
        "system.mem_available", "system.swap_used",
        "gpu.vram_used", "gpu.gtt_used", "gpu.temp_max", "cpu.temp_max",
        "kyty.rss", "kyty.private", "kyty.malloc", "kyty.malloc_free", "kyty.pipeline_ram",
        "kyty.mirror_bound", "kyty.imported_host", "host_view.imports", "host_view.imported_mib",
        "host_view.refused", "kyty.local_usage", "kyty.local_budget", "kyty.board_usage",
        "kyty.pipelines", "kyty.shader_modules",
    ]
    keys = [key for key in preferred if key in metrics]
    keys += [key for key in sorted(metrics) if key not in keys and not key.startswith("thread.")]
    phases = [name for name in ("before_guest_entry", "after_guest_entry")
              if summary.get("phases", {}).get(name, {}).get("samples")]

    print()
    print(f"profile summary: {summary['samples']} samples over {summary['duration_s']:.1f}s")
    header = f"{'metric':34} {'peak':>11} {'median':>11} {'last':>11} {'delta':>11}"
    for phase in phases:
        header += f" | {phase + ' peak':>21}"
    print(header)
    print("-" * len(header))
    for key in keys:
        entry = metrics[key] or {}
        line = (f"{key:34} {human(entry.get('peak'), key):>11} {human(entry.get('median'), key):>11} "
                f"{human(entry.get('last'), key):>11} {human(entry.get('delta'), key):>11}")
        for phase in phases:
            phase_entry = summary["phases"][phase]["metrics"].get(key) or {}
            line += f" | {human(phase_entry.get('peak'), key):>21}"
        print(line)
    threads = []
    for key, entry in metrics.items():
        if key.startswith("thread.") and key.endswith(".cpu_s") and entry:
            name = key[len("thread."):-len(".cpu_s")]
            threads.append((entry.get("delta") or 0.0, entry.get("last") or 0.0, name))
    if threads:
        threads.sort(reverse=True)
        print("\nthread CPU (delta over the samples, top 15):")
        for delta, last, name in threads[:15]:
            print(f"  {name:32} {max(delta, 0.0):8.1f} s cpu  ({last:.1f} s at the last sample)")
    if summary.get("kyty_events"):
        print("\nkyty events:")
        for event in summary["kyty_events"]:
            print(f"  +{event['elapsed']:.1f}s {event.get('event')} {event.get('monotonic_ns', '')}")


def default_out(pid: int) -> Path:
    stamp = time.strftime("%Y%m%d-%H%M%S")
    return Path(f"profile-{pid}-{stamp}.jsonl")


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--pid", type=int, required=True, help="target emulator PID")
    parser.add_argument("--out", type=Path, help="JSONL output path (default profile-<pid>-<time>.jsonl)")
    parser.add_argument("--seconds", type=float, default=0.0,
                        help="stop after this many seconds; 0 (default) stops when the process exits")
    parser.add_argument("--interval", type=float, default=1.0, help="seconds between samples (default 1.0)")
    parser.add_argument("--log", action="append", type=Path, default=[],
                        help="emulator log to tail for [kyty-mem]/[kyty-startup] (repeatable)")
    parser.add_argument("--no-auto-log", action="store_true",
                        help="do not auto-detect stdout/stderr log files from /proc/<pid>/fd")
    parser.add_argument("--summary", type=Path, help="summary JSON path (default <out>.summary.json)")
    parser.add_argument("--no-threads", action="store_true",
                        help="do not sample per-thread CPU time from /proc/<pid>/task")
    parser.add_argument("--proc-root", default="/proc", help=argparse.SUPPRESS)
    parser.add_argument("--sys-root", default="/sys", help=argparse.SUPPRESS)
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(list(sys.argv[1:] if argv is None else argv))
    if args.pid <= 0:
        print("profile_runtime: --pid must be positive", file=sys.stderr)
        return 2
    if args.interval < 0.05:
        print("profile_runtime: --interval must be >= 0.05", file=sys.stderr)
        return 2
    if args.seconds < 0:
        print("profile_runtime: --seconds must be >= 0", file=sys.stderr)
        return 2
    if not os.path.exists(os.path.join(args.proc_root, str(args.pid))):
        print(f"profile_runtime: pid {args.pid} does not exist", file=sys.stderr)
        return 3

    out = args.out or default_out(args.pid)
    summary_path = args.summary or out.with_suffix(out.suffix + ".summary.json")
    out.parent.mkdir(parents=True, exist_ok=True)

    logs = list(args.log)
    if not args.no_auto_log:
        logs.extend(auto_log_paths(args.pid, args.proc_root))
    tail = LogTail(logs)
    tail.prime()
    # Seed the phase from the already tailed content, then collect new events live.
    tail.events.clear()

    samples: list[dict[str, Any]] = []
    started = time.monotonic()
    next_sample = started
    print(f"profile_runtime: sampling pid {args.pid} every {args.interval:.2f}s -> {out}",
          file=sys.stderr)
    if logs:
        print("profile_runtime: tailing " + ", ".join(str(path) for path in tail.paths), file=sys.stderr)

    try:
        with out.open("w") as handle:
            while True:
                now = time.monotonic()
                elapsed = now - started
                if args.seconds and elapsed >= args.seconds:
                    break
                sample = sample_once(args.pid, tail, elapsed, args.proc_root, args.sys_root,
                                     threads=not args.no_threads)
                samples.append(sample)
                handle.write(json.dumps(sample, separators=(",", ":")) + "\n")
                handle.flush()
                if not sample["process"].get("alive"):
                    break
                next_sample += args.interval
                delay = next_sample - time.monotonic()
                if delay < 0:
                    next_sample = time.monotonic()
                    delay = 0
                time.sleep(delay)
    except KeyboardInterrupt:
        print("profile_runtime: interrupted, writing summary", file=sys.stderr)
    except OSError as error:
        print(f"profile_runtime: cannot write {out}: {error}", file=sys.stderr)
        return 2

    summary = summarize(samples)
    try:
        summary_path.write_text(json.dumps(summary, indent=2) + "\n")
    except OSError as error:
        print(f"profile_runtime: cannot write {summary_path}: {error}", file=sys.stderr)
    print_summary(summary)
    print(f"\nJSONL: {out}\nsummary: {summary_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
