import argparse
import json
import re
import struct
import sys
from pathlib import Path

EMPTY_TILE = 0xFFFFFFFF
GRID_FORMATS = {"R32Uint", "R32Sint"}
TICK_LINE = re.compile(r"the GPU is at (?:tick )?(\d+)")
ASKED_LINE = re.compile(r"snapshot asked for: (\S+) ticks, the GPU is at (\d+)")


def load_capture(directory):
    draws = []
    files = {}
    index = directory / "capture.jsonl"
    if not index.exists():
        return draws, files
    for line in index.read_text().splitlines():
        if not line.strip():
            continue
        try:
            record = json.loads(line)
        except json.JSONDecodeError:
            continue
        if record.get("kind") == "draw":
            draws.append(record)
        elif record.get("kind") == "file":
            files[record["file"]] = record
    return draws, files


def read_grid(path, width, height, depth):
    data = path.read_bytes()
    count = width * height * depth
    if len(data) < count * 4:
        return None
    return struct.unpack_from(f"<{count}I", data)


def tile_tables(grid, width, height, depth):
    plane = width * height
    ranges = []
    prefixes = []
    for tile in range(plane):
        value = grid[tile]
        if value == EMPTY_TILE:
            ranges.append(None)
            prefixes.append(None)
            continue
        ranges.append((value & 0xFFFF, value >> 16))
        prefix = [0]
        for z in range(1, depth):
            prefix.append(prefix[-1] + bin(grid[z * plane + tile]).count("1"))
        prefixes.append(prefix)
    return ranges, prefixes


def lights_between(prefix, lo, hi, depth):
    if hi < lo:
        return 0
    return prefix[min(hi + 1, depth - 1)] - prefix[min(lo, depth - 1)]


def grid_report(grid, width, height, depth):
    ranges, prefixes = tile_tables(grid, width, height, depth)
    lit = [tile for tile, loop in enumerate(ranges) if loop is not None]
    inverted = sum(1 for tile in lit if ranges[tile][1] < ranges[tile][0])
    past_end = sum(1 for tile in lit if ranges[tile][1] >= ranges[tile][0] and ranges[tile][1] + 1 >= depth)
    worst_tile = (0, 0, None)
    buckets = {}
    for tile in lit:
        lo, hi = ranges[tile]
        words = hi - lo + 1 if hi >= lo else 0
        lights = lights_between(prefixes[tile], lo, hi, depth)
        bucket = 0 if words == 0 else 1 << (words - 1).bit_length()
        buckets[bucket] = buckets.get(bucket, 0) + 1
        if (words, lights) > worst_tile[:2]:
            worst_tile = (words, lights, (tile % width, tile // width, lo, hi))
    worst_block = (0, 0, None)
    for y in range(height):
        for x in range(width):
            block = [by * width + bx for bx in (x, x + 1) for by in (y, y + 1) if bx < width and by < height]
            block = [tile for tile in block if ranges[tile] is not None]
            if not block:
                continue
            lo = min(ranges[tile][0] for tile in block)
            hi = max(ranges[tile][1] for tile in block)
            if hi < lo:
                continue
            words = hi - lo + 1
            lights = sum(lights_between(prefixes[tile], lo, hi, depth) for tile in block)
            if (words, lights) > worst_block[:2]:
                worst_block = (words, lights, (x, y, lo, hi))
    return {
        "tiles": len(lit),
        "inverted": inverted,
        "past_end": past_end,
        "worst_tile": worst_tile,
        "worst_block": worst_block,
        "buckets": dict(sorted(buckets.items())),
    }


def read_snapshots(hang):
    lines = []
    reached = {}
    if hang is None or not hang.is_dir():
        return lines, reached
    for path in sorted(hang.glob("stall-*.txt")) + sorted(hang.glob("device-lost-*.txt")):
        text = path.read_text(errors="replace")
        head = text.splitlines()[:6]
        lines.append(f"{path.name}:")
        lines.extend(f"  {line}" for line in head if line.strip())
        for match in ASKED_LINE.finditer(text):
            reached[match.group(1)] = int(match.group(2))
    return lines, reached


def describe_writer(writer):
    if not writer:
        return "no writer seen"
    kind = "draw" if "draw" in writer else "dispatch"
    return f"{kind} {writer[kind]}, {writer['ops_ago']} ops and {writer['flips_ago']} flips before, tick {writer['tick']}"


def report(run, out):
    hang = run / "hang" if (run / "hang").is_dir() else run
    capture = hang / "capture" if (hang / "capture").is_dir() else run
    draws, files = load_capture(capture)
    snapshot_lines, reached = read_snapshots(hang)
    out.write(f"capture {capture}: {len(draws)} listed draws, {len(files)} files\n")
    for line in snapshot_lines:
        out.write(line + "\n")
    stuck_ticks = {tick + 1 for tick in reached.values()}
    if stuck_ticks:
        stuck = [draw for draw in draws if draw.get("tick") in stuck_ticks]
        out.write(f"listed draws in the unfinished ticks {sorted(stuck_ticks)}: {len(stuck)}\n")
        for draw in stuck:
            out.write(f"  draw {draw['draw']} ps {draw['ps']} flip {draw['flip']} tick {draw['tick']} op {draw['op']}\n")
    for draw in draws:
        out.write(
            f"draw {draw['draw']} ps {draw['ps']} vs {draw['vs']} flip {draw['flip']} frame {draw['frame']}.{draw['frame_draw']} "
            f"tick {draw['tick']} captured {int(draw['captured'])} indirect {draw['indirect_count']}\n"
        )
        for image in draw.get("images", []):
            if image.get("view_type") != "3D":
                continue
            out.write(
                f"  3D {image['source']}{image['index']} {image['address']} {image['format']} "
                f"{image['width']}x{image['height']}x{image['depth']} writer: {describe_writer(image.get('writer'))}\n"
            )
            name = image.get("file") or ""
            record = files.get(name)
            if not name or record is None:
                continue
            if not record.get("complete"):
                out.write(f"    {name}: incomplete copy, skipped\n")
                continue
            fmt = record.get("image_format", "")
            if fmt not in GRID_FORMATS:
                out.write(f"    {name}: format {fmt}, not a light grid\n")
                continue
            width, height, depth = record["width"], record["height"], record["depth"]
            grid = read_grid(capture / name, width, height, depth)
            if grid is None:
                out.write(f"    {name}: short file\n")
                continue
            stats = grid_report(grid, width, height, depth)
            tile = stats["worst_tile"]
            block = stats["worst_block"]
            out.write(
                f"    grid {name}: {stats['tiles']} lit tiles, {stats['inverted']} with hi < lo, {stats['past_end']} whose "
                f"words run past slice {depth - 1}; worst tile {tile[0]} words {tile[1]} lights at {tile[2]}; worst 2x2 "
                f"block {block[0]} words, at most {block[1]} lights, at {block[2]}; tiles by words (power of two above): "
                f"{stats['buckets']}\n"
            )
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description="Summarize a KYTY_HANG_CAPTURE run: listed draws, writers, light grids, snapshots")
    parser.add_argument("run", type=Path, help="run directory (with hang/ and hang/capture/) or a capture directory")
    args = parser.parse_args(argv)
    return report(args.run, sys.stdout)


if __name__ == "__main__":
    sys.exit(main())
