#!/usr/bin/env python3
"""L3 builder-trace join: per-dispatch guest-PC attribution for hot shaders.

Joins a KYTY_BUILDER_TRACE=1 trace file (JSONL, one record per compute
dispatch resolved at submit time in EntryGpu.cpp: {tick, submit_serial,
ordinal, kind, data_addr, guest_pc}) with a GPU breadcrumbs file (text
snapshot, `tick=N ... DISPATCH ... sh=<hash>/...`), and prints, for each
target shader hash, a guest_pc histogram whose top return addresses are the
enclosing engine routine candidates (ENCLOSING_ROUTINES.md Targets 1-2).

Target resolution, in order:
  1. --data-addr HASH=ADDR sidecar entries (repeatable), and
  2. --game-log FILE greps of compile/fill lines carrying both a shader hash
     and its guest data address, e.g.
       GraphicsRenderDispatchDirect: compute buffer fill shader=0x<hash> addr=0x<addr>
     (also generic same-line `hash=0x<hash> ... addr=0x<addr>` pairs).
     The hash<->addr association is many-to-one in practice; every distinct
     addr seen for a hash is kept.

Attribution, reported separately per target so neither is silently trusted:
  * by data_addr: trace records whose data_addr is a resolved target address
    (exact; preferred when the sidecar/log map resolved).
  * by tick join: trace records whose tick equals (within --tick-window) the
    tick of a breadcrumb DISPATCH entry for the target hash. tick is sampled
    at submit time in the trace and at execute/record time in breadcrumbs,
    so a small window is expected; --tick-window 0 means exact-tick only.

Defaults target the two documented hot shaders (817d prefix-sum direct,
fb3c visibility indirect-threads); override with --hash.

Examples:
  python3 scripts/l3_trace_join.py builder-trace.jsonl \
      --breadcrumbs bc-1796866016.txt --game-log game.log
  python3 scripts/l3_trace_join.py builder-trace.jsonl \
      --breadcrumbs bc-*.txt --game-log game.log --hash 817d9d2f8e73938d
"""
import argparse
import json
import re
import sys
from collections import Counter, defaultdict

DEFAULT_HASHES = ("817d9d2f8e73938d", "fb3ca6c727da6121")
HASH_RE = re.compile(r"\bhash=0[xX]([0-9a-fA-F]{16})\b")
SHADER_RE = re.compile(r"\bshader=0[xX]([0-9a-fA-F]{16})\b")
ADDR_RE = re.compile(r"\baddr=0[xX]([0-9a-fA-F]+)\b")
BC_RE = re.compile(
    r"\[gpu-breadcrumbs\]\s+\d+\s+\d+\s+ms\s+sub=(\d+)\s+tick=(\d+)\s+(\S+)\s+.*?sh=([0-9a-fA-F]{16})/"
)


def parse_num(value):
    if isinstance(value, int):
        return value
    if isinstance(value, str):
        return int(value, 0)
    return None


def load_trace(path):
    records, summaries, malformed = [], [], 0
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            line = line.strip()
            if not line:
                continue
            try:
                rec = json.loads(line)
            except ValueError:
                malformed += 1
                continue
            if rec.get("type") == "summary":
                summaries.append(rec)
                continue
            tick = parse_num(rec.get("tick"))
            guest_pc = parse_num(rec.get("guest_pc"))
            data_addr = parse_num(rec.get("data_addr"))
            if tick is None or guest_pc is None or data_addr is None:
                malformed += 1
                continue
            records.append(
                {
                    "tick": tick,
                    "submit_serial": parse_num(rec.get("submit_serial")) or 0,
                    "ordinal": parse_num(rec.get("ordinal")) or 0,
                    "kind": str(rec.get("kind", "?")),
                    "data_addr": data_addr,
                    "guest_pc": guest_pc,
                }
            )
    return records, summaries, malformed


def load_breadcrumbs(paths):
    """Return {shader_hash: set(ticks)} from DISPATCH breadcrumb entries."""
    ticks_by_hash = defaultdict(set)
    entries = 0
    for path in paths:
        with open(path, encoding="utf-8", errors="replace") as handle:
            for line in handle:
                match = BC_RE.search(line)
                if match:
                    _sub, tick, kind, shader = match.groups()
                    entries += 1
                    if kind == "DISPATCH":
                        ticks_by_hash[shader.lower()].add(int(tick))
                    continue
                stripped = line.lstrip()
                if stripped.startswith("{"):  # JSONL breadcrumbs (extension)
                    try:
                        rec = json.loads(stripped)
                    except ValueError:
                        continue
                    tick = parse_num(rec.get("tick"))
                    shader = rec.get("shader") or rec.get("shader_hash") or ""
                    if tick is not None and shader:
                        entries += 1
                        ticks_by_hash[str(shader).lower().removeprefix("0x")].add(tick)
    return ticks_by_hash, entries


def load_game_log_addrs(paths):
    """hash -> set(data_addr) from game.log fill/compile lines."""
    addrs_by_hash = defaultdict(set)
    for path in paths:
        with open(path, encoding="utf-8", errors="replace") as handle:
            for line in handle:
                addr_match = ADDR_RE.search(line)
                if not addr_match:
                    continue
                shader_match = SHADER_RE.search(line) or HASH_RE.search(line)
                if not shader_match:
                    continue
                addrs_by_hash[shader_match.group(1).lower()].add(int(addr_match.group(1), 16))
    return addrs_by_hash


def histogram(records, top):
    counts = Counter(r["guest_pc"] for r in records if r["guest_pc"] != 0)
    return counts.most_common(top), len(records), sum(1 for r in records if r["guest_pc"] != 0)


def print_attribution(label, records, top):
    rows, total, nonzero = histogram(records, top)
    print(f"  [{label}] records={total} guest_pc!=0={nonzero} coverage={nonzero / total:.1%}" if total else f"  [{label}] records=0")
    for pc, count in rows:
        pct = count / nonzero if nonzero else 0.0
        print(f"    guest_pc=0x{pc:016x} ({pc})  n={count}  {pct:.1%}")
    if total and not rows:
        print("    (no non-zero guest_pc; builder-origin miss or no builder call -- inline PM4?)")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("trace", help="builder-trace JSONL file(s) (KYTY_BUILDER_TRACE_FILE)")
    parser.add_argument("--breadcrumbs", action="append", default=[], help="breadcrumbs snapshot file (repeatable)")
    parser.add_argument("--game-log", action="append", default=[], help="game.log for hash<->data_addr sidecar (repeatable)")
    parser.add_argument("--data-addr", action="append", default=[], metavar="HASH=ADDR",
                        help="sidecar map entry, e.g. 817d9d2f8e73938d=0xfbfa240000 (repeatable)")
    parser.add_argument("--hash", action="append", default=[], metavar="HASH",
                        help="target shader hash(es); default: 817d... and fb3c...")
    parser.add_argument("--tick-window", type=int, default=1,
                        help="breadcrumb tick join tolerance (default 1; 0 = exact)")
    parser.add_argument("--top", type=int, default=20, help="guest_pc histogram rows per group (default 20)")
    args = parser.parse_args(argv)

    targets = [h.lower().removeprefix("0x") for h in args.hash] or list(DEFAULT_HASHES)

    try:
        records, summaries, malformed = load_trace(args.trace)
    except OSError as error:
        print(f"error: cannot read trace file: {error}", file=sys.stderr)
        return 2

    addrs_by_hash = defaultdict(set)
    for path in args.game_log:
        for shader, addrs in load_game_log_addrs([path]).items():
            addrs_by_hash[shader] |= addrs
    for entry in args.data_addr:
        shader, sep, addr = entry.partition("=")
        if not sep:
            parser.error(f"--data-addr expects HASH=ADDR, got {entry!r}")
        addrs_by_hash[shader.lower().removeprefix("0x")].add(int(addr, 0))

    ticks_by_hash, bc_entries = ({}, 0)
    if args.breadcrumbs:
        try:
            ticks_by_hash, bc_entries = load_breadcrumbs(args.breadcrumbs)
        except OSError as error:
            print(f"error: cannot read breadcrumbs file: {error}", file=sys.stderr)
            return 2

    nonzero = sum(1 for r in records if r["guest_pc"] != 0)
    kinds = Counter(r["kind"] for r in records)
    print(f"trace: {args.trace}")
    print(f"  records={len(records)} guest_pc!=0={nonzero} "
          f"coverage={nonzero / len(records):.1%}" if records else "  records=0")
    print(f"  kinds={dict(kinds)} malformed={malformed} summaries={summaries}")
    if args.breadcrumbs:
        print(f"breadcrumbs: entries={bc_entries} ticks_by_hash={ {h: len(t) for h, t in ticks_by_hash.items() if h in targets} }")
    print(f"tick join window=+/-{args.tick_window}")

    for shader in targets:
        addrs = addrs_by_hash.get(shader, set())
        print(f"\ntarget hash={shader}")
        print(f"  data_addrs={sorted(hex(a) for a in addrs) if addrs else '(unresolved: no --data-addr/--game-log hit)'}")
        by_addr = [r for r in records if r["data_addr"] in addrs] if addrs else []
        if addrs:
            print_attribution("by data_addr", by_addr, args.top)
        target_ticks = ticks_by_hash.get(shader, set())
        if target_ticks:
            window = args.tick_window
            tick_set = set()
            for tick in target_ticks:
                tick_set.update(range(tick - window, tick + window + 1))
            by_tick = [r for r in records if r["tick"] in tick_set]
            print_attribution(f"by tick join ({len(target_ticks)} target ticks)", by_tick, args.top)
        elif addrs:
            pass
        else:
            print("  no attribution possible: no data_addr map and no breadcrumb ticks for this hash")
            print("  (supply --game-log/--data-addr and/or --breadcrumbs from the same run)")

    return 0


if __name__ == "__main__":
    sys.exit(main())
