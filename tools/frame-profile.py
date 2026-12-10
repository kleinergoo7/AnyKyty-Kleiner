#!/usr/bin/env python3
import argparse
import json
import math
import re
from collections import Counter
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import flame_look

SCHEMA_VERSIONS = (2, 3)
COMMON_KEYS = ("frame", "t", "wall_ms", "stage_thread", "threads", "stages", "counts", "gpu_ms", "paths", "compiles",
               "game", "memory", "stalls", "stalls_more", "stall_ms", "skipped", "skipped_more", "fallbacks",
               "fallbacks_more")
V3_KEYS = ("by_thread", "waits", "submits_by", "gpu", "null_images", "null_images_more")
WORST = 20
TOP_STAGES = 5
TOLERANCE = 0.10
QUIET = ("idle", "other")
NULL_NOTICES = {
    "bindless table texture bound as null image",
    "view that would replace the bound depth target bound as null image",
}
FAILURE_KEYS = {"skipped": ("skipped",), "null_images": ("null_images",),
                "defects": ("compute_compile_defects", "graphics_compile_defects")}
FAILURE_KINDS = {"null_images": "null-image"}
DEFECT_KINDS = {"dispatch": ("compute-compile", "compute_compile_defects"),
                "draw": ("graphics-compile", "graphics_compile_defects")}


class SchemaError(ValueError):
    pass


def number(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def check_times(where, value):
    if not isinstance(value, dict):
        raise SchemaError(f"{where} is not an object")
    for key, item in value.items():
        if not isinstance(key, str) or not number(item) or item < 0:
            raise SchemaError(f"{where}.{key} is not a time in ms")


def check_list(line, key):
    if not isinstance(line.get(key), list) or not isinstance(line.get(f"{key}_more"), int):
        raise SchemaError(f"{key} is not a capped list")
    for item in line[key]:
        if not isinstance(item, dict) or not isinstance(item.get("shader"), str) or not isinstance(item.get("cause"), str):
            raise SchemaError(f"{key} holds an entry without shader and cause")


def upgrade(line):
    if "by_thread" in line:
        return line
    by_thread = {kind: {"n": 1, "cpu": line["threads"].get(kind, 0.0), "wall": dict(stages)}
                 for kind, stages in line.get("side", {}).items()}
    by_thread[line["stage_thread"]] = {"n": 1, "cpu": line["threads"].get(line["stage_thread"], 0.0),
                                       "wall": dict(line["stages"])}
    line.update({"by_thread": by_thread, "waits": {}, "submits_by": {}, "gpu": None, "null_images": [],
                 "null_images_more": 0})
    return line


def validate(line, meta):
    if not isinstance(line, dict):
        raise SchemaError("a line is not an object")
    keys = COMMON_KEYS + (V3_KEYS if meta is None or meta.get("version", 3) >= 3 else ("side",))
    missing = [key for key in keys if key not in line]
    if missing:
        raise SchemaError(f"frame line lacks {', '.join(missing)}")
    if not isinstance(line["frame"], int) or line["frame"] < 1:
        raise SchemaError("frame is not a positive integer")
    for key in ("t", "wall_ms"):
        if not number(line[key]) or line[key] < 0:
            raise SchemaError(f"{key} is not a positive number")
    if "partial" in line and line["partial"] is not True:
        raise SchemaError("partial is present but not true")
    if not isinstance(line["stage_thread"], str):
        raise SchemaError("stage_thread is not a string")
    check_times("threads", line["threads"])
    if "compile_wait" not in line["threads"]:
        raise SchemaError("threads.compile_wait is missing")
    check_times("stages", line["stages"])
    check_times("paths", line["paths"])
    counts = line["counts"]
    if not isinstance(counts, dict) or any(not isinstance(v, int) or v < 0 for v in counts.values()):
        raise SchemaError("counts are not whole numbers")
    upgrade(line)
    for kind, entry in line["by_thread"].items():
        if not isinstance(entry, dict) or not number(entry.get("cpu")) or not isinstance(entry.get("n"), int):
            raise SchemaError(f"by_thread.{kind} lacks n and cpu")
        check_times(f"by_thread.{kind}.wall", entry.get("wall"))
    for kind, waits in line["waits"].items():
        if not isinstance(waits, dict):
            raise SchemaError(f"waits.{kind} is not an object")
        for name, wait in waits.items():
            if not isinstance(wait, dict) or not number(wait.get("ms")) or not isinstance(wait.get("n"), int):
                raise SchemaError(f"waits.{kind}.{name} lacks ms and n")
            check_times(f"waits.{kind}.{name}.in", wait.get("in"))
    if not isinstance(line["submits_by"], dict) or any(not isinstance(v, int) for v in line["submits_by"].values()):
        raise SchemaError("submits_by is not an object of counts")
    if meta is not None:
        expected = set(meta["counts"])
        if set(counts) != expected:
            raise SchemaError(f"counts keys {sorted(counts)} differ from the meta line {sorted(expected)}")
        stages = set(meta["stages"])
        unknown = set(line["stages"]) - stages
        for entry in line["by_thread"].values():
            unknown |= set(entry["wall"]) - stages
        for waits in line["waits"].values():
            unknown |= set(waits) - stages
        if unknown:
            raise SchemaError(f"unknown stages {sorted(unknown)}")
        kinds = set(meta["threads"])
        if set(line["threads"]) - kinds - {"compile_wait"} or set(line["by_thread"]) - kinds:
            raise SchemaError(f"unknown threads {sorted((set(line['threads']) | set(line['by_thread'])) - kinds - {'compile_wait'})}")
    for key in ("compiles", "game", "memory"):
        if not isinstance(line[key], dict) or any(v is not None and not number(v) for v in line[key].values()):
            raise SchemaError(f"{key} is not an object of numbers")
    for key in ("stalls", "skipped", "fallbacks", "null_images"):
        check_list(line, key)
    if "defects" in line:
        check_list(line, "defects")
    if line.get("partial"):
        if "open_op" in line and not isinstance(line["open_op"], dict):
            raise SchemaError("open_op is not an object")
        if "now" in line and not isinstance(line["now"], dict):
            raise SchemaError("now is not an object")
    else:
        if not isinstance(line.get("ops"), list) or len(line["ops"]) > 10:
            raise SchemaError("ops is not a list of at most 10 operations")
        for op in line["ops"]:
            if not isinstance(op, dict) or not number(op.get("us")) or not isinstance(op.get("shader"), str):
                raise SchemaError("ops holds an entry without us and shader")
    if line["gpu_ms"] is not None and (not number(line["gpu_ms"]) or line["gpu_ms"] < 0):
        raise SchemaError("gpu_ms is neither null nor a time")
    gpu = line["gpu"]
    if gpu is not None:
        if not isinstance(gpu, dict) or not number(gpu.get("busy_ms")) or not number(gpu.get("span_ms")):
            raise SchemaError("gpu lacks busy_ms and span_ms")
        if gpu.get("detailed"):
            check_times("gpu.by", gpu.get("by"))
            if not isinstance(gpu.get("top"), list) or len(gpu["top"]) > 5:
                raise SchemaError("gpu.top is not a list of at most 5 operations")


def read_lines(path):
    texts = []
    older = path.with_name(path.stem + ".1.jsonl")
    for source in ((older,) if older.exists() else ()) + (path,):
        texts.extend(source.read_text(encoding="utf-8").splitlines())
    return texts


def load(path):
    meta = None
    lines = []
    texts = read_lines(Path(path))
    for number_, text in enumerate(texts, 1):
        text = text.strip()
        if not text:
            continue
        try:
            value = json.loads(text)
        except json.JSONDecodeError as error:
            if number_ == len(texts) and number_ > 1:
                break
            raise SchemaError(f"line {number_}: {error}") from error
        if isinstance(value, dict) and "meta" in value:
            meta = value["meta"]
            if meta.get("version") not in SCHEMA_VERSIONS:
                raise SchemaError(f"line {number_}: schema version {meta.get('version')} is not one of {SCHEMA_VERSIONS}")
            continue
        try:
            validate(value, meta)
        except SchemaError as error:
            raise SchemaError(f"line {number_}: {error}") from error
        lines.append(value)
    if meta is None:
        raise SchemaError("no meta line")
    normalize_failures(Path(path).parent, meta, lines)
    return meta, lines


def shutdown_tail(directory, lines):
    try:
        control = (directory / "autopilot.log").read_text(encoding="utf-8", errors="replace")
        log = (directory / "stderr.log").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return set()
    if not re.search(r"^\S+ arrêt \(SIGTERM\)\s*$", control, re.MULTILINE) or "[kyty] GPU teardown:" not in log:
        return set()
    frames, _, partial = frames_of(lines)
    suffix = set()
    for line in reversed(frames):
        if not line["skipped"] or line["skipped_more"] or any(
                item["cause"] != "unknown" or item["shader"] != "0000000000000000" for item in line["skipped"]):
            break
        suffix.add(line["frame"])
    if suffix and min(suffix) in partial and not partial[min(suffix)]["skipped"]:
        return suffix
    return set()


def normalize_failures(directory, meta, lines):
    legacy = not meta.get("render_failure_accounting")
    cancelled = shutdown_tail(directory, lines) if legacy and any(line["skipped"] for line in lines) else set()
    for line in lines:
        line.setdefault("defects", [])
        line.setdefault("defects_more", 0)
        if legacy:
            if "generic_served" in line["counts"]:
                line["counts"]["generic_attempted"] = line["counts"].pop("generic_served")
            coverage = Counter()
            for item in line["null_images"]:
                if item["cause"] in ("conversion declined", "incompatible view"):
                    coverage[item["shader"]] += item["n"]
            fallbacks = []
            for item in line["fallbacks"]:
                cause = item["cause"]
                if cause not in NULL_NOTICES:
                    fallbacks.append(item)
                    continue
                duplicate = min(coverage[item["shader"]], item["n"]) if cause.startswith("bindless table") else 0
                coverage[item["shader"]] -= duplicate
                if item["n"] > duplicate:
                    line["null_images"].append({**item, "n": item["n"] - duplicate})
            line["fallbacks"] = fallbacks
        for key in ("skipped", "null_images"):
            for item in line[key]:
                item["status"] = "failure"
                item.setdefault("format", item.get("detail", "n/a" if key == "skipped" else "unavailable"))
        for item in line["skipped"]:
            if item["cause"] == "unknown":
                item["cause"] = "compile-cancelled (inferred)" if line["frame"] in cancelled else "cause-unrecorded"


def defect_kind(item):
    return DEFECT_KINDS.get(item["op"], DEFECT_KINDS["dispatch"])[0]


def defect_totals(line):
    shown = Counter()
    for item in line.get("defects", []):
        shown[defect_kind(item)] += item["n"]
    totals = Counter()
    for kind, count_key in DEFECT_KINDS.values():
        totals[kind] = max(shown[kind], line["counts"].get(count_key, 0))
    more = shown.total() + line.get("defects_more", 0) - totals.total()
    if more > 0:
        totals[DEFECT_KINDS["dispatch"][0]] += more
    return shown, totals


def failure_summary(frames):
    counts = Counter()
    failure_frames = []
    for line in frames:
        has_failure = False
        for key, count_keys in FAILURE_KEYS.items():
            if key == "defects":
                for item in line.get(key, []):
                    counts[defect_kind(item), item["cause"], item["shader"]] += item["n"]
                shown, totals = defect_totals(line)
                for kind, total in totals.items():
                    has_failure |= total > 0
                    if total > shown[kind]:
                        counts[kind, "detail-unavailable", "n/a"] += total - shown[kind]
                continue
            shown = 0
            for item in line.get(key, []):
                kind = FAILURE_KINDS.get(key, item["op"])
                counts[kind, item["cause"], item.get("format", item.get("detail", "n/a"))] += item["n"]
                shown += item["n"]
            total = max(shown + line.get(f"{key}_more", 0), sum(line["counts"].get(name, 0) for name in count_keys))
            has_failure |= total > 0
            if total > shown:
                kind = FAILURE_KINDS.get(key, "skip")
                counts[kind, "detail-unavailable", "unavailable" if key == "null_images" else "n/a"] += total - shown
        if has_failure:
            failure_frames.append(line["frame"])
    return {"total": counts.total(), "causes": [
        {"kind": kind, "cause": cause, "format": format_, "count": count}
        for (kind, cause, format_), count in sorted(counts.items(), key=lambda item: (-item[1], item[0]))
    ]}, failure_frames


def frames_of(lines):
    full = {}
    partial = {}
    for line in lines:
        if line.get("partial"):
            partial[line["frame"]] = line
        else:
            full[line["frame"]] = line
    merged = dict(full)
    for frame, line in partial.items():
        if frame not in full:
            merged[frame] = line
    return [merged[key] for key in sorted(merged)], full, partial


def percentile(values, share):
    if not values:
        return None
    ordered = sorted(values)
    rank = share * (len(ordered) - 1)
    low = math.floor(rank)
    high = min(low + 1, len(ordered) - 1)
    return ordered[low] + (ordered[high] - ordered[low]) * (rank - low)


def rounded(value, digits=3):
    return None if value is None else round(value, digits)


def seconds_text(ms):
    return f"{ms / 1000:.1f} s" if ms >= 1000 else f"{ms:.1f} ms"


def top_waits(line, count=2):
    waits = []
    for kind, entries in line.get("waits", {}).items():
        for name, wait in entries.items():
            where = max(wait["in"].items(), key=lambda item: item[1])[0] if wait["in"] else None
            waits.append((wait["ms"], kind, name, wait["n"], where))
    waits.sort(reverse=True)
    return waits[:count]


def headline(line):
    wall = line["wall_ms"]
    parts = []
    stages = sorted(((k, v) for k, v in line["stages"].items() if k not in QUIET), key=lambda item: -item[1])
    if stages and wall > 0:
        key, value = stages[0]
        text = f"{100 * value / wall:.0f} % {key}"
        ops = line.get("ops") or []
        if ops:
            op = ops[0]
            text += f" (costliest {op['op']} shader {op['shader']}: {op['us'] / 1000:.1f} ms, {op['slots']} table slots)"
        elif line.get("open_op"):
            op = line["open_op"]
            text += f" (open {op['op']} shader {op['shader']} for {op['ms']:.0f} ms)"
        parts.append(text)
    idle = line["stages"].get("idle", 0)
    if wall > 0 and idle / wall > 0.2:
        parts.append(f"{100 * idle / wall:.0f} % idle")
    for ms, kind, name, count, where in top_waits(line):
        if wall > 0 and ms / wall >= 0.05:
            parts.append(f"{kind} {name} {seconds_text(ms)}" + (f" in {where}" if where else "") + f" ({count}x)")
    for kind, now in (line.get("now") or {}).items():
        if now["ms"] >= 100:
            parts.append(f"{kind} now in {now['at']} for {seconds_text(now['ms'])}")
    submits = line.get("submits_by") or {}
    if submits:
        total = sum(submits.values())
        parts.append(f"{total} submits (" + ", ".join(f"{n} {why}" for why, n in list(submits.items())[:3]) + ")")
    _, defects = defect_totals(line)
    for key, name, kind in (("skipped", "skipped operations failed", None), ("fallbacks", "served by a fallback", None),
                            ("null_images", "null image binds failed", None),
                            ("defects", "compute compiles after startup", "compute-compile"),
                            ("defects", "graphics compiles after the first draw", "graphics-compile")):
        items = line.get(key) or []
        if kind is not None:
            items = [item for item in items if defect_kind(item) == kind]
            total = defects[kind]
        else:
            total = sum(item["n"] for item in items) + line.get(f"{key}_more", 0)
            if key in FAILURE_KEYS:
                total = max(total, sum(line["counts"].get(name, 0) for name in FAILURE_KEYS[key]))
        if total:
            detail = ""
            if items:
                first = items[0]
                extra = f" {first['detail']}" if first.get("detail") else ""
                detail = f" ({first['op']} {first['shader']}: {first['cause']}{extra})"
            parts.append(f"{total} {name}{detail}")
    stalls = line.get("stalls") or []
    if stalls:
        count = len(stalls) + line.get("stalls_more", 0)
        longest = stalls[0]
        parts.append(f"{count} blocking compile{'s' if count > 1 else ''}, {line.get('stall_ms', 0):.0f} ms, longest "
                     f"{longest['ms']:.0f} ms ({longest['op']} {longest['shader']}: {longest['cause']})")
    gpu = line.get("gpu")
    if gpu:
        text = f"GPU busy {gpu['busy_ms']:.1f} ms of {gpu['span_ms']:.1f} ms"
        if gpu.get("detailed") and gpu.get("top"):
            top = gpu["top"][0]
            text += f" (top {top['op']} {top['shader']}: {top['ms']:.1f} ms)"
        parts.append(text)
    mark = " (not presented yet)" if line.get("partial") else ""
    return f"frame {line['frame']}{mark}, {wall:.1f} ms: " + ", ".join(parts)


def add(into, key, value):
    into[key] = into.get(key, 0) + value


def sort_ms(values, digits=3):
    return {key: rounded(value, digits) for key, value in sorted(values.items(), key=lambda item: -item[1])}


def summarize(meta, lines):
    frames, full, partial = frames_of(lines)
    walls = [line["wall_ms"] for line in full.values()]
    wall_total = sum(line["wall_ms"] for line in frames)
    stage_totals = {}
    thread_totals = {}
    by_thread = {}
    waits = {}
    submits_by = {}
    count_totals = {key: 0 for key in meta["counts"]}
    if not meta.get("render_failure_accounting") and "generic_served" in count_totals:
        del count_totals["generic_served"]
    deviations = []
    for line in frames:
        for key, value in line["stages"].items():
            add(stage_totals, key, value)
        for key, value in line["threads"].items():
            add(thread_totals, key, value)
        for kind, entry in line["by_thread"].items():
            into = by_thread.setdefault(kind, {"threads": 0, "cpu": 0.0, "wall": {}})
            into["threads"] = max(into["threads"], entry["n"])
            into["cpu"] += entry["cpu"]
            for key, value in entry["wall"].items():
                add(into["wall"], key, value)
        for kind, entries in line["waits"].items():
            for name, wait in entries.items():
                into = waits.setdefault(f"{kind}.{name}", {"ms": 0.0, "n": 0, "in": {}})
                into["ms"] += wait["ms"]
                into["n"] += wait["n"]
                for where, ms in wait["in"].items():
                    add(into["in"], where, ms)
        for why, n in line["submits_by"].items():
            add(submits_by, why, n)
        for key, value in line["counts"].items():
            count_totals[key] = count_totals.get(key, 0) + value
        if line["wall_ms"] > 0:
            deviations.append(abs(sum(line["stages"].values()) - line["wall_ms"]) / line["wall_ms"])
    gpu = [line["gpu_ms"] for line in full.values() if line["gpu_ms"] is not None]
    gpu_by = {}
    gpu_top = {}
    gpu_detailed = 0
    gpu_idle = []
    for line in full.values():
        entry = line["gpu"]
        if not entry:
            continue
        gpu_idle.append(entry.get("idle_ms", 0.0))
        if entry.get("detailed"):
            gpu_detailed += 1
            for key, value in entry["by"].items():
                add(gpu_by, key, value)
            for op in entry["top"]:
                into = gpu_top.setdefault(f"{op['op']} {op['shader']}", [0.0, 0])
                into[0] += op["ms"]
                into[1] += op["n"]
    events = {"stalls": 0, "stall_ms": 0.0, "skipped": 0, "fallbacks": 0, "null_images": 0, "defects": 0,
              "graphics_defects": 0}
    causes = {}
    shaders = {}
    for line in frames:
        events["stalls"] += len(line["stalls"]) + line["stalls_more"]
        events["stall_ms"] += line["stall_ms"]
        events["fallbacks"] += sum(item["n"] for item in line["fallbacks"]) + line["fallbacks_more"]
        for key, name in (("stalls", "stall"), ("fallbacks", "fallback")):
            for item in line[key]:
                detail = f" {item['detail']}" if item.get("detail") else ""
                add(causes, f"{name} {item['op']} {item['shader']}: {item['cause']}{detail}", item.get("n", 1))
        for op in line.get("ops") or []:
            entry = shaders.setdefault(f"{op['op']} {op['shader']}", {"us": 0.0, "times": 0, "slots": 0})
            entry["us"] += op["us"]
            entry["times"] += 1
            entry["slots"] += op["slots"]
    failures, failure_frames = failure_summary(frames)
    events["null_images"] = sum(row["count"] for row in failures["causes"] if row["kind"] == "null-image")
    events["defects"] = sum(row["count"] for row in failures["causes"] if row["kind"] == "compute-compile")
    events["graphics_defects"] = sum(row["count"] for row in failures["causes"] if row["kind"] == "graphics-compile")
    events["skipped"] = failures["total"] - events["null_images"] - events["defects"] - events["graphics_defects"]
    for key, count_key in (("fallbacks", "fallbacks"), ("skipped", "skipped"), ("null_images", "null_images"),
                           ("defects", "compute_compile_defects"), ("graphics_defects", "graphics_compile_defects")):
        if count_key in count_totals:
            count_totals[count_key] = events[key]

    def defect_programs(kind):
        return sorted({row["format"] for row in failures["causes"]
                       if row["kind"] == kind and row["cause"] != "detail-unavailable"})
    compiles = {"background": 0, "driver_ms": 0.0, "words": 0, "translations": 0, "translate_ms": 0.0}
    game = {"submits": 0, "flips": 0, "flip_wait_ms": 0.0, "max_flips_behind": 0}
    memory = {}
    for line in frames:
        for key in ("background", "words", "translations"):
            compiles[key] += line["compiles"].get(key, 0)
        for key in ("driver_ms", "translate_ms"):
            compiles[key] += line["compiles"].get(key, 0.0)
        for key in ("submits", "flips", "flip_wait_ms"):
            game[key] += line["game"].get(key, 0)
        game["max_flips_behind"] = max(game["max_flips_behind"], line["game"].get("flips_behind", 0))
        for key, value in line["memory"].items():
            if value is not None:
                memory[f"max_{key}"] = max(memory.get(f"max_{key}", 0), value)
    compiles["driver_ms"] = round(compiles["driver_ms"], 3)
    compiles["translate_ms"] = round(compiles["translate_ms"], 3)
    game["flip_wait_ms"] = round(game["flip_wait_ms"], 3)
    events["stall_ms"] = round(events["stall_ms"], 3)
    seconds = (max(line["t"] for line in lines) - min(line["t"] - line["wall_ms"] / 1000 for line in lines)) if lines else 0
    # The first presented frame carries the title's startup: shader/pipeline
    # preparation, guest entry and the first draws.  Report it separately so a
    # 40 s first frame does not hide the frame rate of the frames after it.
    first = min(full.values(), key=lambda item: item["t"]) if full else None
    after = [line for line in full.values() if line is not first]
    after_walls = [line["wall_ms"] for line in after]
    after_seconds = (max(line["t"] for line in after) - first["t"]) if len(after) > 0 and first else 0
    startup = None
    after_startup = None
    if first is not None:
        startup = {
            "frame": first["frame"],
            "first_present_s": rounded(first["t"]),
            "frame_ms": rounded(first["wall_ms"]),
            "share": rounded(first["wall_ms"] / wall_total, 4) if wall_total > 0 else None,
        }
        if after_walls:
            def over(limit):
                return [line for line in after if line["wall_ms"] > limit]

            after_startup = {
                "frames": len(after),
                "seconds": rounded(after_seconds),
                "fps": rounded(len(after) / after_seconds, 2) if after_seconds > 0 else None,
                "wall_ms": {
                    "mean": rounded(sum(after_walls) / len(after_walls)),
                    "p50": rounded(percentile(after_walls, 0.50)),
                    "p90": rounded(percentile(after_walls, 0.90)),
                    "p95": rounded(percentile(after_walls, 0.95)),
                    "p99": rounded(percentile(after_walls, 0.99)),
                    "max": rounded(max(after_walls)),
                },
                "over_100_ms": {"frames": len(over(100.0)),
                                "ms": rounded(sum(line["wall_ms"] for line in over(100.0)))},
                "over_1_s": {"frames": len(over(1000.0)),
                             "ms": rounded(sum(line["wall_ms"] for line in over(1000.0)))},
            }
    named = sum(value for key, value in stage_totals.items() if key not in QUIET)
    shares = {key: round(value / wall_total, 4) if wall_total > 0 else 0.0
              for key, value in sorted(stage_totals.items(), key=lambda item: -item[1])}
    worst = []
    for line in sorted(frames, key=lambda item: -item["wall_ms"])[:WORST]:
        top = sorted(line["stages"].items(), key=lambda item: -item[1])[:TOP_STAGES]
        worst.append({
            "frame": line["frame"],
            "t": line["t"],
            "wall_ms": line["wall_ms"],
            "partial": bool(line.get("partial")),
            "gpu_ms": line["gpu_ms"],
            "top_stages": [[key, round(value, 3)] for key, value in top],
            "threads": {key: round(value, 3) for key, value in line["threads"].items()},
            "by_thread": {kind: {"cpu": rounded(entry["cpu"]),
                                 "wall": [[key, rounded(value)] for key, value in
                                          sorted(entry["wall"].items(), key=lambda item: -item[1])[:3]]}
                          for kind, entry in line["by_thread"].items()},
            "waits": [[f"{kind}.{name}", rounded(ms), count, where] for ms, kind, name, count, where in top_waits(line, 4)],
            "now": line.get("now"),
            "submits_by": line["submits_by"],
            "counts": {key: value for key, value in line["counts"].items() if value},
            "summary": headline(line),
            "ops": (line.get("ops") or [])[:5],
            "gpu": line["gpu"],
            "stalls": line["stalls"][:5],
            "skipped": line["skipped"][:5],
            "fallbacks": line["fallbacks"][:5],
            "null_images": line["null_images"][:5],
            "defects": line.get("defects", [])[:5],
        })
    over = sum(1 for value in deviations if value > TOLERANCE)
    rendering_status = "failed" if failure_frames else (
        "no_failures_observed" if full and meta["version"] >= 3 else "unverified")
    return {
        "rendering": {"status": rendering_status, "failure_frames": failure_frames},
        "frames": len(full),
        "partial_lines": sum(1 for line in lines if line.get("partial")),
        "unpresented_frames": sorted(set(partial) - set(full)),
        "dropped": sum(line.get("dropped", 0) for line in lines),
        "seconds": rounded(seconds),
        "fps": rounded(len(full) / seconds, 2) if seconds > 0 else None,
        "wall_ms": {
            "total": rounded(wall_total),
            "mean": rounded(sum(walls) / len(walls)) if walls else None,
            "p50": rounded(percentile(walls, 0.50)),
            "p90": rounded(percentile(walls, 0.90)),
            "p95": rounded(percentile(walls, 0.95)),
            "p99": rounded(percentile(walls, 0.99)),
            "max": rounded(max(walls)) if walls else None,
        },
        "startup": startup,
        "after_startup": after_startup,
        "gpu_ms": {
            "samples": len(gpu),
            "mean": rounded(sum(gpu) / len(gpu)) if gpu else None,
            "p50": rounded(percentile(gpu, 0.50)),
            "max": rounded(max(gpu)) if gpu else None,
            "idle_mean": rounded(sum(gpu_idle) / len(gpu_idle)) if gpu_idle else None,
            "detailed_frames": gpu_detailed,
            "by": sort_ms(gpu_by),
            "top": [[name, rounded(value[0]), value[1]] for name, value in
                    sorted(gpu_top.items(), key=lambda item: -item[1][0])[:10]],
        },
        "totals": {
            "stages": sort_ms(stage_totals),
            "threads": sort_ms(thread_totals),
            "by_thread": {kind: {"threads": entry["threads"], "cpu": rounded(entry["cpu"]), "wall": sort_ms(entry["wall"])}
                          for kind, entry in sorted(by_thread.items(), key=lambda item: -item[1]["cpu"])},
            "waits": {key: {"ms": rounded(entry["ms"]), "n": entry["n"], "in": sort_ms(entry["in"])}
                      for key, entry in sorted(waits.items(), key=lambda item: -item[1]["ms"])},
            "submits_by": dict(sorted(submits_by.items(), key=lambda item: -item[1])),
            "counts": count_totals,
        },
        "stage_shares": shares,
        "events": events,
        "failures": failures,
        "compute_compile_defects": {"count": events["defects"], "programs": defect_programs("compute-compile")},
        "graphics_compile_defects": {"count": events["graphics_defects"], "programs": defect_programs("graphics-compile")},
        "top_causes": [[name, count] for name, count in sorted(causes.items(), key=lambda item: -item[1])[:20]],
        "costliest_shaders": [[name, round(entry["us"] / 1000, 3), entry["times"], entry["slots"]]
                              for name, entry in sorted(shaders.items(), key=lambda item: -item[1]["us"])[:20]],
        "compiles": compiles,
        "game": game,
        "memory": memory,
        "check": {
            "stage_sum_over_wall": rounded(sum(stage_totals.values()) / wall_total, 4) if wall_total > 0 else None,
            "named_stage_share": rounded(named / wall_total, 4) if wall_total > 0 else None,
            "max_deviation": rounded(max(deviations), 4) if deviations else None,
            "frames_over_10_percent": over,
            "ok": over == 0,
        },
        "worst": worst,
    }


def folded(lines):
    frames, _, _ = frames_of(lines)
    stacks = {}
    for line in frames:
        for path, ms in line["paths"].items():
            stacks[path] = stacks.get(path, 0.0) + ms
    return {path: max(1, round(ms * 1000)) for path, ms in stacks.items() if ms > 0}


def flame_header(name, summary):
    wall = summary["wall_ms"]
    gpu = summary["gpu_ms"]
    busy = gpu["mean"] / wall["mean"] if gpu["mean"] is not None and wall["mean"] else None
    return flame_look.Header(run=name, frames=summary["frames"], open_frames=len(summary["unpresented_frames"]),
                             wall_ms=wall["total"] or 0.0, median_ms=wall["p50"], p90_ms=wall["p90"],
                             seconds=summary["seconds"] or 0.0, gpu_busy=busy)


def flame(stacks, out, header):
    text = "".join(f"{path} {value}\n" for path, value in sorted(stacks.items()))
    (out.parent / "frames.folded").write_text(text, encoding="utf-8")
    out.write_text(flame_look.svg(stacks, header), encoding="utf-8")
    return "built-in"


def joined(values, limit, unit=" ms"):
    return ", ".join(f"{key} {value}{unit}" for key, value in list(values.items())[:limit])


def _epoch_arg(value):
    try:
        result = float(value)
    except ValueError:
        raise argparse.ArgumentTypeError(f"not a number: {value!r}") from None
    if not math.isfinite(result) or result < 0:
        raise argparse.ArgumentTypeError(f"epoch must be finite and >= 0: {value!r}")
    return result


def stale_evidence(path, fresh_after):
    """Return freshness info if the evidence files predate fresh_after.

    Only the input evidence files count (frames.jsonl and its rotated
    .1.jsonl predecessor): this tool's own outputs (summary.json,
    flame.svg, report.md) and the directory mtime move whenever the tool
    runs, so counting them would mask a stale replay. Returns None when
    fresh_after is not given or the evidence is fresh.
    """
    if fresh_after is None:
        return None
    files = [path]
    older = path.with_name(path.stem + ".1.jsonl")
    if older.exists():
        files.append(older)
    try:
        newest = max(item.stat().st_mtime for item in files)
    except OSError:
        return None
    if newest >= fresh_after:
        return None
    return {
        "fresh_after": fresh_after,
        "newest_evidence_mtime": newest,
        "evidence_files": [str(item) for item in files],
        "message": (f"STALE: FrameProfile evidence newest file mtime {newest:.3f} "
                    f"predates --fresh-after {fresh_after:.3f} "
                    f"({', '.join(str(item) for item in files)}); "
                    "verdict: stale — not this run's evidence"),
    }


def report(summary, drawer, run, stale=None):
    out = []
    if stale is not None:
        out.append(stale["message"])
    status = summary["rendering"]["status"]
    if status == "stale":
        out.append("rendering: stale — not this run's evidence (evidence predates "
                   "--fresh-after; do not attribute this FPS/rendering verdict to the current run)")
    elif status == "failed":
        events = summary["events"]
        defects = f", {events['defects']} compute compiles after startup" if events["defects"] else ""
        if events["graphics_defects"]:
            defects += f", {events['graphics_defects']} graphics compiles after the first draw"
        out.append(f"rendering: failed ({events['skipped']} skipped operations, {events['null_images']} null images{defects}); "
                   "FPS does not demonstrate a rendering improvement")
    elif status == "unverified":
        out.append("rendering: unverified (no presented frames with all rendering-failure counters)")
    else:
        out.append("rendering: no skipped operations or null images observed; image correctness is not checked")
    unbound = summary["totals"]["counts"].get("unbound_draws", 0)
    if unbound:
        out.append(f"{unbound} draws without a bound framebuffer or pixel shader (not failures: nothing to render)")
    wall = summary["wall_ms"]
    out.append(f"frame profile of {run}: {summary['frames']} frames in {summary['seconds']} s"
               f" ({summary['fps']} fps), {summary['partial_lines']} partial lines, {summary['dropped']} dropped")
    if summary["unpresented_frames"]:
        frames = summary["unpresented_frames"]
        out.append(f"frames that never presented: {frames[:10]}{' ...' if len(frames) > 10 else ''}")
    out.append(f"wall_ms mean {wall['mean']} p50 {wall['p50']} p90 {wall['p90']} p99 {wall['p99']} max {wall['max']}")
    startup = summary.get("startup")
    after = summary.get("after_startup")
    if startup is not None:
        share = f" ({100 * startup['share']:.1f} % of the profiled frame time)" if startup["share"] is not None else ""
        line = (f"startup: frame {startup['frame']} first presented at {startup['first_present_s']} s after "
                f"{startup['frame_ms']} ms{share}")
        if after is not None:
            steady = after["wall_ms"]
            line += (f"; after it {after['frames']} frames in {after['seconds']} s"
                     f" ({after['fps']} fps), wall p50 {steady['p50']} p90 {steady['p90']}"
                     f" p99 {steady['p99']} max {steady['max']} ms, {after['over_100_ms']['frames']} frames"
                     f" over 100 ms ({after['over_100_ms']['ms']} ms), {after['over_1_s']['frames']} over 1 s")
        out.append(line)
    gpu = summary["gpu_ms"]
    out.append(f"gpu busy ms: {gpu['samples']} frames, mean {gpu['mean']}, p50 {gpu['p50']}, max {gpu['max']}, "
               f"GPU idle inside the frame span {gpu['idle_mean']} ms on average")
    if gpu["detailed_frames"]:
        out.append(f"  gpu by category over {gpu['detailed_frames']} detailed frames: {joined(gpu['by'], 6)}")
        for name, ms, count in gpu["top"][:5]:
            out.append(f"  gpu top {name}: {ms} ms over {count} operations")
    out.append("where the frames went, by thread (CPU ms, then wall ms by stage):")
    for kind, entry in list(summary["totals"]["by_thread"].items())[:8]:
        out.append(f"  {kind:<12} x{entry['threads']:<3} cpu {entry['cpu']:>11} ms | {joined(entry['wall'], 6)}")
    out.append("stage shares of wall time (flipping thread):")
    for key, share in list(summary["stage_shares"].items())[:12]:
        out.append(f"  {key:<18} {100 * share:6.2f} %  {summary['totals']['stages'][key]:>12.3f} ms")
    waits = summary["totals"]["waits"]
    if waits:
        out.append("named waits (thread.wait: total, count, where):")
        for key, entry in list(waits.items())[:10]:
            out.append(f"  {key:<24} {entry['ms']:>11} ms  {entry['n']:>7}x  in {joined(entry['in'], 3)}")
    submits = summary["totals"]["submits_by"]
    if submits:
        out.append("submits by reason: " + joined(submits, 10, ""))
    counts = summary["totals"]["counts"]
    out.append("counts: " + ", ".join(f"{key} {value}" for key, value in counts.items()))
    events = summary["events"]
    for key, what in (("compute_compile_defects", "compute pipeline compiles after startup"),
                      ("graphics_compile_defects", "graphics compiles after the first draw")):
        defects = summary[key]
        if defects["count"]:
            programs = defects["programs"]
            listed = ", ".join(programs[:10]) + (f" and {len(programs) - 10} more" if len(programs) > 10 else "")
            out.append(f"DEFECT: {defects['count']} {what}"
                       + (f", programs {listed}" if programs else ", programs unavailable"))
    compiles = summary["compiles"]
    if compiles["translations"]:
        out.append(f"DEFECT: {compiles['translations']} shader translations in the game ({compiles['translate_ms']} ms)")
    for failure in summary["failures"]["causes"]:
        out.append(f"  failure x{failure['count']}: {failure['kind']} | {failure['cause']} | {failure['format']}")
    out.append(f"blocking compiles {events['stalls']} ({events['stall_ms']} ms), "
               f"fallbacks {events['fallbacks']}; background compiles "
               f"{compiles['background']} ({compiles['driver_ms']} ms driver, "
               f"{compiles['words']} words); translations {compiles['translations']} "
               f"({compiles['translate_ms']} ms)")
    game = summary["game"]
    out.append(f"game: {game['submits']} submits, {game['flips']} flips, waited {game['flip_wait_ms']} ms on flips, "
               f"at most {game['max_flips_behind']} flips behind")
    if summary["memory"]:
        out.append("memory peaks: " + ", ".join(f"{key[4:]} {value}" for key, value in summary["memory"].items()))
    for name, count in summary["top_causes"][:8]:
        out.append(f"  cause x{count}: {name}")
    for name, ms, times, slots in summary["costliest_shaders"][:8]:
        out.append(f"  costly {name}: {ms} ms in {times} top-10 entries, {slots} table slots")
    out.append(f"worst {len(summary['worst'])} frames:")
    for item in summary["worst"]:
        out.append(f"  {item['summary']}")
    check = summary["check"]
    out.append(f"check: stages / wall {check['stage_sum_over_wall']}, named stages {check['named_stage_share']}, "
               f"max deviation {check['max_deviation']}, frames over 10 % {check['frames_over_10_percent']}"
               f" -> {'ok' if check['ok'] else 'MISMATCH'}")
    out.append(f"wrote {run / 'summary.json'}, {run / 'flame.svg'} ({drawer}), {run / 'frames.folded'}, {run / 'report.md'}")
    return out


def main(argv=None):
    parser = argparse.ArgumentParser(description="Summarize a KYTY_FRAME_PROFILE run")
    parser.add_argument("run", type=Path, help="the KYTY_FRAME_PROFILE directory, or its frames.jsonl")
    parser.add_argument("--check", action="store_true", help="only validate the schema of every line")
    parser.add_argument("--fresh-after", type=_epoch_arg, metavar="EPOCH", default=None,
                        help="if the newest evidence file (frames.jsonl / frames.1.jsonl) is older "
                             "than EPOCH seconds since the epoch, print a STALE warning and replace "
                             "the rendering verdict with 'stale — not this run's evidence' (exit "
                             "code unchanged). Use the current run's start time to catch stale replays.")
    args = parser.parse_args(argv)
    path = args.run / "frames.jsonl" if args.run.is_dir() else args.run
    run = path.parent
    try:
        meta, lines = load(path)
    except (OSError, SchemaError) as error:
        print(f"frame-profile: {path}: {error}", file=sys.stderr)
        return 1
    stale = stale_evidence(path, args.fresh_after)
    if args.check:
        if stale is not None:
            print(stale["message"])
        print(f"frame-profile: {path}: {len(lines)} lines valid")
        return 0
    summary = summarize(meta, lines)
    if stale is not None:
        summary["rendering"] = {
            "status": "stale",
            "failure_frames": summary["rendering"]["failure_frames"],
            "observed_status": summary["rendering"]["status"],
        }
        summary["stale"] = {key: stale[key] for key in
                            ("fresh_after", "newest_evidence_mtime", "evidence_files")}
    (run / "summary.json").write_text(json.dumps(summary, indent=1) + "\n", encoding="utf-8")
    drawer = flame(folded(lines), run / "flame.svg", flame_header(run.name, summary))
    text = report(summary, drawer, run, stale)
    (run / "report.md").write_text("```\n" + "\n".join(text) + "\n```\n", encoding="utf-8")
    print("\n".join(text))
    return 0


if __name__ == "__main__":
    sys.exit(main())
