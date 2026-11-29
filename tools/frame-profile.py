#!/usr/bin/env python3
import argparse
import json
import math
import os
import shutil
import subprocess
import sys
import zlib
from pathlib import Path
from xml.sax.saxutils import escape

SCHEMA_VERSION = 2
KEYS = ("frame", "t", "wall_ms", "stage_thread", "threads", "stages", "side", "counts", "gpu_ms", "paths",
        "compiles", "game", "memory", "stalls", "stalls_more", "stall_ms", "skipped", "skipped_more", "fallbacks",
        "fallbacks_more")
WORST = 20
TOP_STAGES = 5
TOLERANCE = 0.10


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


def validate(line, meta):
    if not isinstance(line, dict):
        raise SchemaError("a line is not an object")
    missing = [key for key in KEYS if key not in line]
    if missing:
        raise SchemaError(f"frame line lacks {', '.join(missing)}")
    if not isinstance(line["frame"], int) or line["frame"] < 1:
        raise SchemaError("frame is not a positive integer")
    for key in ("t", "wall_ms"):
        if not number(line[key]) or line[key] < 0:
            raise SchemaError(f"{key} is not a positive number")
    if "partial" in line and line["partial"] is not True:
        raise SchemaError("partial is present but not true")
    check_times("threads", line["threads"])
    if "compile_wait" not in line["threads"]:
        raise SchemaError("threads.compile_wait is missing")
    check_times("stages", line["stages"])
    if not isinstance(line["side"], dict):
        raise SchemaError("side is not an object")
    for kind, stages in line["side"].items():
        check_times(f"side.{kind}", stages)
    check_times("paths", line["paths"])
    counts = line["counts"]
    if not isinstance(counts, dict) or any(not isinstance(v, int) or v < 0 for v in counts.values()):
        raise SchemaError("counts are not whole numbers")
    if meta is not None:
        expected = set(meta["counts"])
        if set(counts) != expected:
            raise SchemaError(f"counts keys {sorted(counts)} differ from the meta line {sorted(expected)}")
        stages = set(meta["stages"])
        unknown = set(line["stages"]) - stages
        for side in line["side"].values():
            unknown |= set(side) - stages
        if unknown:
            raise SchemaError(f"unknown stages {sorted(unknown)}")
        kinds = set(meta["threads"]) | {"compile_wait"}
        if set(line["threads"]) - kinds:
            raise SchemaError(f"unknown threads {sorted(set(line['threads']) - kinds)}")
    for key in ("compiles", "game", "memory"):
        if not isinstance(line[key], dict) or any(v is not None and not number(v) for v in line[key].values()):
            raise SchemaError(f"{key} is not an object of numbers")
    for key in ("stalls", "skipped", "fallbacks"):
        if not isinstance(line[key], list) or not isinstance(line[f"{key}_more"], int):
            raise SchemaError(f"{key} is not a capped list")
        for item in line[key]:
            if not isinstance(item, dict) or not isinstance(item.get("shader"), str) or not isinstance(item.get("cause"), str):
                raise SchemaError(f"{key} holds an entry without shader and cause")
    if line.get("partial"):
        if "open_op" in line and not isinstance(line["open_op"], dict):
            raise SchemaError("open_op is not an object")
    else:
        if not isinstance(line.get("ops"), list) or len(line["ops"]) > 10:
            raise SchemaError("ops is not a list of at most 10 operations")
        for op in line["ops"]:
            if not isinstance(op, dict) or not number(op.get("us")) or not isinstance(op.get("shader"), str):
                raise SchemaError("ops holds an entry without us and shader")
    if line["gpu_ms"] is not None and (not number(line["gpu_ms"]) or line["gpu_ms"] < 0):
        raise SchemaError("gpu_ms is neither null nor a time")
    if not isinstance(line["stage_thread"], str):
        raise SchemaError("stage_thread is not a string")


def load(path):
    meta = None
    lines = []
    texts = Path(path).read_text(encoding="utf-8").splitlines()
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
            if meta.get("version") != SCHEMA_VERSION:
                raise SchemaError(f"line {number_}: schema version {meta.get('version')} is not {SCHEMA_VERSION}")
            continue
        try:
            validate(value, meta)
        except SchemaError as error:
            raise SchemaError(f"line {number_}: {error}") from error
        lines.append(value)
    if meta is None:
        raise SchemaError("no meta line")
    return meta, lines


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


def headline(line):
    wall = line["wall_ms"]
    parts = []
    stages = sorted(((k, v) for k, v in line["stages"].items() if k != "idle"), key=lambda item: -item[1])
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
    for key, name in (("skipped", "skipped"), ("fallbacks", "served by a fallback")):
        items = line.get(key) or []
        total = sum(item["n"] for item in items) + line.get(f"{key}_more", 0)
        if total:
            first = items[0]
            parts.append(f"{total} {name} ({first['op']} {first['shader']}: {first['cause']})")
    stalls = line.get("stalls") or []
    if stalls:
        count = len(stalls) + line.get("stalls_more", 0)
        longest = stalls[0]
        parts.append(f"{count} blocking compile{'s' if count > 1 else ''}, {line.get('stall_ms', 0):.0f} ms, longest "
                     f"{longest['ms']:.0f} ms ({longest['op']} {longest['shader']}: {longest['cause']})")
    if line.get("gpu_ms") is not None:
        parts.append(f"GPU {line['gpu_ms']:.1f} ms")
    mark = " (not presented yet)" if line.get("partial") else ""
    return f"frame {line['frame']}{mark}, {wall:.1f} ms: " + ", ".join(parts)


def summarize(meta, lines):
    frames, full, partial = frames_of(lines)
    walls = [line["wall_ms"] for line in full.values()]
    wall_total = sum(line["wall_ms"] for line in frames)
    stage_totals = {}
    side_totals = {}
    thread_totals = {}
    count_totals = {key: 0 for key in meta["counts"]}
    deviations = []
    for line in frames:
        for key, value in line["stages"].items():
            stage_totals[key] = stage_totals.get(key, 0.0) + value
        for kind, stages in line["side"].items():
            into = side_totals.setdefault(kind, {})
            for key, value in stages.items():
                into[key] = into.get(key, 0.0) + value
        for key, value in line["threads"].items():
            thread_totals[key] = thread_totals.get(key, 0.0) + value
        for key, value in line["counts"].items():
            count_totals[key] = count_totals.get(key, 0) + value
        if line["wall_ms"] > 0:
            deviations.append(abs(sum(line["stages"].values()) - line["wall_ms"]) / line["wall_ms"])
    gpu = [line["gpu_ms"] for line in full.values() if line["gpu_ms"] is not None]
    events = {"stalls": 0, "stall_ms": 0.0, "skipped": 0, "fallbacks": 0}
    causes = {}
    shaders = {}
    for line in frames:
        events["stalls"] += len(line["stalls"]) + line["stalls_more"]
        events["stall_ms"] += line["stall_ms"]
        for key in ("skipped", "fallbacks"):
            events[key] += sum(item["n"] for item in line[key]) + line[f"{key}_more"]
        for key in ("stalls", "skipped", "fallbacks"):
            for item in line[key]:
                name = f"{key[:-1] if key != 'fallbacks' else 'fallback'} {item['op']} {item['shader']}: {item['cause']}"
                causes[name] = causes.get(name, 0) + item.get("n", 1)
        for op in line.get("ops") or []:
            entry = shaders.setdefault(f"{op['op']} {op['shader']}", {"us": 0.0, "times": 0, "slots": 0})
            entry["us"] += op["us"]
            entry["times"] += 1
            entry["slots"] += op["slots"]
    compiles = {"background": 0, "driver_ms": 0.0, "words": 0}
    game = {"submits": 0, "flips": 0, "flip_wait_ms": 0.0, "max_flips_behind": 0}
    memory = {}
    for line in frames:
        for key in ("background", "words"):
            compiles[key] += line["compiles"].get(key, 0)
        compiles["driver_ms"] += line["compiles"].get("driver_ms", 0.0)
        for key in ("submits", "flips", "flip_wait_ms"):
            game[key] += line["game"].get(key, 0)
        game["max_flips_behind"] = max(game["max_flips_behind"], line["game"].get("flips_behind", 0))
        for key, value in line["memory"].items():
            if value is not None:
                memory[f"max_{key}"] = max(memory.get(f"max_{key}", 0), value)
    compiles["driver_ms"] = round(compiles["driver_ms"], 3)
    game["flip_wait_ms"] = round(game["flip_wait_ms"], 3)
    events["stall_ms"] = round(events["stall_ms"], 3)
    seconds = (max(line["t"] for line in lines) - min(line["t"] - line["wall_ms"] / 1000 for line in lines)) if lines else 0
    named = sum(value for key, value in stage_totals.items() if key not in ("other", "idle"))
    shares = {
        key: round(value / wall_total, 4) if wall_total > 0 else 0.0
        for key, value in sorted(stage_totals.items(), key=lambda item: -item[1])
    }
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
            "counts": {key: value for key, value in line["counts"].items() if value},
            "summary": headline(line),
            "ops": (line.get("ops") or [])[:5],
            "stalls": line["stalls"][:5],
            "skipped": line["skipped"][:5],
            "fallbacks": line["fallbacks"][:5],
        })
    over = sum(1 for value in deviations if value > TOLERANCE)
    return {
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
        "gpu_ms": {
            "samples": len(gpu),
            "mean": rounded(sum(gpu) / len(gpu)) if gpu else None,
            "max": rounded(max(gpu)) if gpu else None,
        },
        "totals": {
            "stages": {key: rounded(value) for key, value in sorted(stage_totals.items(), key=lambda item: -item[1])},
            "side": {kind: {key: rounded(value) for key, value in sorted(stages.items(), key=lambda item: -item[1])}
                     for kind, stages in sorted(side_totals.items())},
            "threads": {key: rounded(value) for key, value in sorted(thread_totals.items(), key=lambda item: -item[1])},
            "counts": count_totals,
        },
        "stage_shares": shares,
        "events": events,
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


def color(name):
    value = zlib.crc32(name.encode("utf-8"))
    return f"rgb({205 + value % 50},{80 + (value >> 8) % 120},{(value >> 16) % 55})"


def builtin_svg(stacks, title):
    root = {"name": "all", "value": 0, "children": {}}
    for path, value in stacks.items():
        node = root
        node["value"] += value
        for part in path.split(";"):
            node = node["children"].setdefault(part, {"name": part, "value": 0, "children": {}})
            node["value"] += value
    def depth(node):
        return 1 + max((depth(child) for child in node["children"].values()), default=0)
    width, row = 1200, 18
    height = row * depth(root) + 40
    total = max(root["value"], 1)
    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" viewBox="0 0 {width} {height}" '
        f'font-family="monospace" font-size="11">',
        f'<rect width="{width}" height="{height}" fill="#fdfdf6"/>',
        f'<text x="{width / 2}" y="20" text-anchor="middle" font-size="14">{escape(title)}</text>',
    ]
    def draw(node, x, level, scale):
        node_width = node["value"] * scale
        if node_width < 0.3:
            return
        y = height - (level + 1) * row
        label = f'{node["name"]} ({node["value"] / 1000:.1f} ms, {100 * node["value"] / total:.1f} %)'
        parts.append(f'<g><title>{escape(label)}</title><rect x="{x:.2f}" y="{y}" width="{node_width:.2f}" '
                     f'height="{row - 1}" fill="{color(node["name"])}" rx="2"/>')
        chars = int(node_width / 7)
        if chars >= 3:
            text = label if len(label) <= chars else node["name"][:chars]
            parts.append(f'<text x="{x + 3:.2f}" y="{y + row - 5}">{escape(text)}</text>')
        parts.append("</g>")
        offset = x
        for child in sorted(node["children"].values(), key=lambda item: item["name"]):
            draw(child, offset, level + 1, scale)
            offset += child["value"] * scale
    draw(root, 0, 0, width / total)
    parts.append("</svg>")
    return "\n".join(parts) + "\n"


def flame(stacks, out, title):
    text = "".join(f"{path} {value}\n" for path, value in sorted(stacks.items()))
    (out.parent / "frames.folded").write_text(text, encoding="utf-8")
    for tool in (["inferno-flamegraph", "--title", title, "--countname", "us"],
                 ["flamegraph.pl", "--title", title, "--countname", "us"]):
        if shutil.which(tool[0]) is None:
            continue
        result = subprocess.run(tool, input=text, capture_output=True, text=True, check=False)
        if result.returncode == 0 and result.stdout.lstrip().startswith(("<?xml", "<svg")):
            out.write_text(result.stdout, encoding="utf-8")
            return tool[0]
    out.write_text(builtin_svg(stacks, title), encoding="utf-8")
    return "built-in"


def report(summary, drawer, run):
    out = []
    wall = summary["wall_ms"]
    out.append(f"frame profile of {run}: {summary['frames']} frames in {summary['seconds']} s"
               f" ({summary['fps']} fps), {summary['partial_lines']} partial lines, {summary['dropped']} dropped")
    if summary["unpresented_frames"]:
        frames = summary["unpresented_frames"]
        out.append(f"frames that never presented: {frames[:10]}{' ...' if len(frames) > 10 else ''}")
    out.append(f"wall_ms mean {wall['mean']} p50 {wall['p50']} p90 {wall['p90']} p99 {wall['p99']} max {wall['max']}")
    gpu = summary["gpu_ms"]
    out.append(f"gpu_ms {gpu['samples']} samples, mean {gpu['mean']}, max {gpu['max']}")
    out.append("stage shares of wall time (flipping thread):")
    for key, share in list(summary["stage_shares"].items())[:12]:
        out.append(f"  {key:<18} {100 * share:6.2f} %  {summary['totals']['stages'][key]:>12.3f} ms")
    threads = summary["totals"]["threads"]
    out.append("thread CPU ms: " + ", ".join(f"{key} {value}" for key, value in threads.items()))
    for kind, stages in summary["totals"]["side"].items():
        out.append(f"{kind} stages ms: " + ", ".join(f"{key} {value}" for key, value in list(stages.items())[:8]))
    counts = summary["totals"]["counts"]
    out.append("counts: " + ", ".join(f"{key} {value}" for key, value in counts.items()))
    events = summary["events"]
    out.append(f"blocking compiles {events['stalls']} ({events['stall_ms']} ms), skipped {events['skipped']}, "
               f"fallbacks {events['fallbacks']}; background compiles {summary['compiles']['background']} "
               f"({summary['compiles']['driver_ms']} ms driver, {summary['compiles']['words']} words)")
    game = summary["game"]
    out.append(f"game: {game['submits']} submits, {game['flips']} flips, waited {game['flip_wait_ms']} ms on flips, "
               f"at most {game['max_flips_behind']} flips behind")
    if summary["memory"]:
        out.append("memory peaks: " + ", ".join(f"{key[4:]} {value}" for key, value in summary["memory"].items()))
    for name, count in summary["top_causes"][:8]:
        out.append(f"  cause x{count}: {name}")
    for name, ms, times, slots in summary["costliest_shaders"][:8]:
        out.append(f"  costly {name}: {ms} ms over {times} frames' top ops, {slots} table slots")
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
    args = parser.parse_args(argv)
    path = args.run / "frames.jsonl" if args.run.is_dir() else args.run
    run = path.parent
    try:
        meta, lines = load(path)
    except (OSError, SchemaError) as error:
        print(f"frame-profile: {path}: {error}", file=sys.stderr)
        return 1
    if args.check:
        print(f"frame-profile: {path}: {len(lines)} lines valid")
        return 0
    summary = summarize(meta, lines)
    (run / "summary.json").write_text(json.dumps(summary, indent=1) + "\n", encoding="utf-8")
    drawer = flame(folded(lines), run / "flame.svg", f"{run.name}: wall time by thread and stage")
    text = report(summary, drawer, run)
    (run / "report.md").write_text("```\n" + "\n".join(text) + "\n```\n", encoding="utf-8")
    print("\n".join(text))
    return 0


if __name__ == "__main__":
    sys.exit(main())
