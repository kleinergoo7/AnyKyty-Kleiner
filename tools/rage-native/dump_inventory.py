#!/usr/bin/env python3
"""Filename-only inventory of a PS5 guest-memory dump directory.

Reads only directory entries and stat() sizes -- never opens a segment
file.  Filenames are expected to look like:

    <idx>_<VAstart>-<VAend>_p<prot>_<module>.bin

Outputs aggregate statistics (totals, per-module table data, segment
maps for named modules, __aux_ duplicate/overlap analysis, large anon
regions, and anomalies).  Stdlib only.
"""
import argparse
import json
import os
import re
import sys
from collections import Counter, defaultdict

SEG_RE = re.compile(
    r"^(?P<idx>\d+)_(?P<start>[0-9A-Fa-f]+)-(?P<end>[0-9A-Fa-f]+)"
    r"_p(?P<prot>\d+)_(?P<module>.+)\.bin$"
)
PAGE = 0x1000


def hx(v):
    return f"0x{v:X}"


def mib(n):
    return f"{n / (1024 * 1024):.2f} MiB"


def gib(n):
    return f"{n / (1024 ** 3):.3f} GiB"


def parse_dir(path):
    segs, bad = [], []
    with os.scandir(path) as it:
        for entry in it:
            if not entry.is_file():
                bad.append((entry.name, "not a regular file"))
                continue
            m = SEG_RE.match(entry.name)
            if not m:
                bad.append((entry.name, "filename does not match segment pattern"))
                continue
            start = int(m.group("start"), 16)
            end = int(m.group("end"), 16)
            segs.append({
                "idx": int(m.group("idx")),
                "name": entry.name,
                "start": start,
                "end": end,
                "va_len": end - start,
                "prot": int(m.group("prot")),
                "module": m.group("module"),
                "file_size": entry.stat().st_size,
            })
    return segs, bad


def merge_intervals(ranges):
    """ranges: iterable of (start, end). Returns merged [(s, e), ...]."""
    merged = []
    for s, e in sorted(ranges):
        if merged and s <= merged[-1][1]:
            if e > merged[-1][1]:
                merged[-1][1] = e
        else:
            merged.append([s, e])
    out = [(s, e) for s, e in merged]
    return out, sum(e - s for s, e in out)


def overlap_pairs(segs):
    """Count overlapping pairs and collect examples (sorted sweep)."""
    ordered = sorted(segs, key=lambda x: (x["start"], x["end"], x["idx"]))
    pairs, examples = 0, []
    max_end, max_seg = -1, None
    for s in ordered:
        if max_seg is not None and s["start"] < max_end:
            pairs += 1
            if len(examples) < 15:
                examples.append((max_seg, s))
        if s["end"] > max_end:
            max_end, max_seg = s["end"], s
    return pairs, examples


def continuity(segs_sorted):
    """Gaps/overlaps between consecutive segments in VA order."""
    gaps, overlaps = [], []
    for a, b in zip(segs_sorted, segs_sorted[1:]):
        if b["start"] > a["end"]:
            gaps.append((a["end"], b["start"], b["start"] - a["end"], a, b))
        elif b["start"] < a["end"]:
            overlaps.append((b["start"], a["end"], a["end"] - b["start"], a, b))
    return gaps, overlaps


def fmt_seg(s):
    return (f"idx={s['idx']} {hx(s['start'])}-{hx(s['end'])} "
            f"p{s['prot']} len={hx(s['va_len'])} file={s['file_size']} {s['name']}")


def segment_map(segs, title):
    lines = [f"### {title} ({len(segs)} segments)"]
    ordered = sorted(segs, key=lambda x: (x["start"], x["end"]))
    if not ordered:
        lines.append("(none)")
        return "\n".join(lines)
    lines.append(f"VA span {hx(ordered[0]['start'])} .. {hx(max(s['end'] for s in ordered))} "
                 f"(span bytes {hx(max(s['end'] for s in ordered) - ordered[0]['start'])})")
    lines.append(f"sum VA len {hx(sum(s['va_len'] for s in ordered))} ({mib(sum(s['va_len'] for s in ordered))}); "
                 f"sum file size {sum(s['file_size'] for s in ordered)}")
    lines.append(f"protections: {dict(sorted(Counter(s['prot'] for s in ordered).items()))}")
    gaps, overlaps = continuity(ordered)
    lines.append(f"consecutive gaps: {len(gaps)}; consecutive overlaps: {len(overlaps)}")
    for gs, ge, glen, a, b in gaps:
        lines.append(f"  GAP {hx(gs)}..{hx(ge)} ({hx(glen)}, {mib(glen)}) between idx {a['idx']} and idx {b['idx']}")
    for os_, oe, olen, a, b in overlaps:
        lines.append(f"  OVERLAP {hx(os_)}..{hx(oe)} ({hx(olen)}) between idx {a['idx']} and idx {b['idx']}")
    for s in ordered:
        lines.append(f"  {fmt_seg(s)}")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("dump_dir")
    ap.add_argument("--module-table-out", help="write per-module markdown table to this path")
    ap.add_argument("--json-out", help="write full machine-readable stats to this path")
    ap.add_argument("--focus", action="append", default=[],
                    help="module name to print a full segment map for (repeatable)")
    args = ap.parse_args()

    segs, bad = parse_dir(args.dump_dir)
    out = []
    stats = {}

    total_file = sum(s["file_size"] for s in segs)
    total_va = sum(s["va_len"] for s in segs)
    prots = Counter(s["prot"] for s in segs)
    modules = defaultdict(list)
    for s in segs:
        modules[s["module"]].append(s)

    out.append("# Dump inventory (filename/stat metadata only)")
    out.append(f"files parsed: {len(segs)}; unparseable/non-file entries: {len(bad)}")
    out.append(f"total file bytes: {total_file} ({gib(total_file)}); total VA-length bytes: {total_va} ({gib(total_va)})")
    out.append(f"distinct modules: {len(modules)}")
    out.append(f"protections (raw pN): {dict(sorted(prots.items()))}  "
               + ", ".join(f"p{p}: {c} files, {gib(sum(s['file_size'] for s in segs if s['prot']==p))}" for p, c in sorted(prots.items())))
    va_min = min(s["start"] for s in segs); va_max = max(s["end"] for s in segs)
    out.append(f"VA min {hx(va_min)} max {hx(va_max)}")
    stats["total_files"] = len(segs)
    stats["total_file_bytes"] = total_file
    stats["total_va_bytes"] = total_va
    stats["distinct_modules"] = len(modules)
    stats["protections"] = {str(k): v for k, v in sorted(prots.items())}
    stats["va_min"], stats["va_max"] = va_min, va_max
    stats["bad_entries"] = bad

    # --- anomalies: size mismatch, alignment, idx, ranges
    mism = [s for s in segs if s["file_size"] != s["va_len"]]
    out.append(f"\n## Size mismatches (file_size != VA end-start): {len(mism)}")
    for s in sorted(mism, key=lambda x: -abs(x["file_size"] - x["va_len"]))[:25]:
        out.append(f"  DIFF {s['file_size']-s['va_len']:+d} {fmt_seg(s)}")
    stats["size_mismatches"] = [{**{k: s[k] for k in ("idx","start","end","va_len","prot","module","file_size")},
                                "name": s["name"]} for s in mism]

    unaligned = [s for s in segs if s["start"] % PAGE or s["end"] % PAGE]
    out.append(f"non-page-aligned VA start/end: {len(unaligned)}")
    for s in unaligned[:10]:
        out.append(f"  {fmt_seg(s)}")
    stats["unaligned_count"] = len(unaligned)
    stats["unaligned_examples"] = [s["name"] for s in unaligned[:10]]

    zero = [s for s in segs if s["va_len"] == 0]
    out.append(f"zero-length VA segments: {len(zero)}")
    stats["zero_len_count"] = len(zero)

    idx_counter = Counter(s["idx"] for s in segs)
    dup_idx = {k: v for k, v in idx_counter.items() if v > 1}
    idx_min, idx_max = min(idx_counter), max(idx_counter)
    missing_idx = [i for i in range(idx_min, idx_max + 1) if i not in idx_counter]
    out.append(f"\n## Index numbers")
    out.append(f"idx min {idx_min} max {idx_max}; distinct idx values {len(idx_counter)}; "
               f"duplicated idx values {len(dup_idx)} (extra files {sum(v-1 for v in dup_idx.values())}); "
               f"missing idx in [{idx_min},{idx_max}]: {len(missing_idx)} {missing_idx[:40]}")
    out.append(f"idx multiplicity histogram: {dict(sorted(Counter(idx_counter.values()).items()))}")
    dup_idx_sorted = sorted(dup_idx.items())
    out.append(f"first duplicated idx: {dup_idx_sorted[:10]}")
    out.append(f"last duplicated idx: {dup_idx_sorted[-10:]}")
    stats["idx_min"], stats["idx_max"] = idx_min, idx_max
    stats["idx_distinct"] = len(idx_counter)
    stats["idx_dup_values"] = len(dup_idx)
    stats["idx_extra_files"] = sum(v - 1 for v in dup_idx.values())
    stats["idx_missing"] = missing_idx
    stats["idx_multiplicity"] = {str(k): v for k, v in sorted(Counter(idx_counter.values()).items())}
    miss_runs = []
    for x in missing_idx:
        if miss_runs and x == miss_runs[-1][1] + 1:
            miss_runs[-1][1] = x
        else:
            miss_runs.append([x, x])
    out.append(f"missing-idx runs ({len(miss_runs)}): "
               + ", ".join(f"{a}..{b}" if a != b else f"{a}" for a, b in miss_runs if b - a >= 1) +
               f"; singleton missing count {sum(1 for a, b in miss_runs if a == b)}")
    stats["idx_missing_runs"] = miss_runs
    nonaux_prots = Counter(s["prot"] for s in segs if s["module"] != "_aux_")
    out.append(f"non-aux protections: {dict(sorted(nonaux_prots.items()))} "
               f"({len([s for s in segs if s['module'] != '_aux_'])} files)")
    stats["nonaux_protections"] = {str(k): v for k, v in sorted(nonaux_prots.items())}

    range_counter = Counter((s["start"], s["end"]) for s in segs)
    dup_ranges = {k: v for k, v in range_counter.items() if v > 1}
    out.append(f"\n## Exact duplicate VA ranges (all modules)")
    out.append(f"distinct (start,end) ranges: {len(range_counter)}; ranges captured >1x: {len(dup_ranges)} "
               f"(extra copies {sum(v-1 for v in dup_ranges.values())}); multiplicity histogram: "
               f"{dict(sorted(Counter(range_counter.values()).items()))}")
    stats["distinct_ranges_all"] = len(range_counter)
    stats["dup_ranges_all_count"] = len(dup_ranges)
    stats["range_multiplicity_all"] = {str(k): v for k, v in sorted(Counter(range_counter.values()).items())}

    # --- overlaps
    for label, subset in (("all", segs),
                          ("non-__aux_", [s for s in segs if s["module"] != "_aux_"]),
                          ("__aux_", [s for s in segs if s["module"] == "_aux_"])):
        pairs, examples = overlap_pairs(subset)
        out.append(f"\noverlapping-segment sweep ({label}, {len(subset)} files): {pairs} segments start before a prior segment's end")
        for a, b in examples[:5]:
            out.append(f"  {fmt_seg(a)}")
            out.append(f"  {fmt_seg(b)}")
        stats[f"overlap_sweep_{label}"] = pairs

    # --- merged coverage per class
    def coverage(subset):
        return merge_intervals([(s["start"], s["end"]) for s in subset])

    for label, subset in (("all", segs), ("non-__aux_", [s for s in segs if s["module"] != "_aux_"])):
        merged, cov = coverage(subset)
        out.append(f"\nmerged coverage ({label}): {len(merged)} intervals, {cov} bytes ({gib(cov)}); "
                   f"file bytes {sum(s['file_size'] for s in subset)}; raw VA sum {sum(s['va_len'] for s in subset)}")
        stats[f"coverage_{label}"] = {"intervals": len(merged), "bytes": cov}

    # --- focus segment maps
    out.append("\n## Focus segment maps")
    focus_names = args.focus or ["executable", "libSceAgc.sprx"]
    focus_stats = {}
    for name in focus_names:
        sub = modules.get(name, [])
        out.append("")
        out.append(segment_map(sub, name))
        ordered = sorted(sub, key=lambda x: x["start"])
        gaps, overlaps = continuity(ordered)
        focus_stats[name] = {
            "count": len(sub),
            "gaps": [{"from": g[0], "to": g[1], "len": g[2]} for g in gaps],
            "overlaps": [{"from": g[0], "to": g[1], "len": g[2]} for g in overlaps],
            "segments": [{k: s[k] for k in ("idx","start","end","va_len","prot","file_size","name")} for s in ordered],
        }
    stats["focus"] = focus_stats

    # --- __aux_ deep dive
    aux = [s for s in segs if s["module"] == "_aux_"]
    out.append("\n## __aux_ analysis")
    if aux:
        aranges = Counter((s["start"], s["end"]) for s in aux)
        adup = {k: v for k, v in aranges.items() if v > 1}
        merged_aux, cov_aux = merge_intervals([(s["start"], s["end"]) for s in aux])
        gaps_aux = [(merged_aux[i][1], merged_aux[i + 1][0],
                     merged_aux[i + 1][0] - merged_aux[i][1]) for i in range(len(merged_aux) - 1)]
        sizes = sorted(s["va_len"] for s in aux)
        def pct(p):
            return sizes[min(len(sizes) - 1, int(p * len(sizes)))]
        size_counter = Counter(sizes)
        buckets = Counter()
        for n in sizes:
            if n == PAGE: buckets["==4KiB"] += 1
            elif n <= 16 * 1024: buckets["<=16KiB"] += 1
            elif n <= 64 * 1024: buckets["<=64KiB (excl. above)"] += 1
            elif n <= 256 * 1024: buckets["<=256KiB"] += 1
            elif n <= 1024 * 1024: buckets["<=1MiB"] += 1
            elif n <= 4 * 1024 * 1024: buckets["<=4MiB"] += 1
            else: buckets[">4MiB"] += 1
        out.append(f"aux files: {len(aux)}; distinct VA ranges: {len(aranges)}; "
                   f"duplicate-range groups (>1 capture): {len(adup)}")
        out.append(f"multiplicity histogram (captures per distinct range): "
                   f"{dict(sorted(Counter(aranges.values()).items()))}")
        out.append(f"extra copies beyond first per range: {sum(v-1 for v in adup.values())}")
        out.append(f"aux file bytes {sum(s['file_size'] for s in aux)} ({gib(sum(s['file_size'] for s in aux))}); "
                   f"raw VA sum {sum(s['va_len'] for s in aux)}; merged union coverage {cov_aux} ({gib(cov_aux)}); "
                   f"redundant bytes (raw-union) {sum(s['va_len'] for s in aux)-cov_aux}")
        out.append(f"aux idx span: {min(s['idx'] for s in aux)}..{max(s['idx'] for s in aux)}; "
                   f"distinct aux idx values: {len(set(s['idx'] for s in aux))}")
        out.append(f"aux protections: {dict(sorted(Counter(s['prot'] for s in aux).items()))}")
        out.append(f"aux VA span: {hx(min(s['start'] for s in aux))} .. {hx(max(s['end'] for s in aux))}")
        out.append(f"aux merged intervals: {len(merged_aux)}")
        # macro-clusters: split merged intervals at gaps > 64 MiB
        MACRO_GAP = 64 * 1024 * 1024
        macro_bounds = [merged_aux[0][0]]
        macros = []
        cur_s, cur_e, cur_cov, cur_n = merged_aux[0][0], merged_aux[0][1], merged_aux[0][1] - merged_aux[0][0], 1
        for (a, b) in merged_aux[1:]:
            if a - cur_e > MACRO_GAP:
                macros.append((cur_s, cur_e, cur_cov, cur_n))
                cur_s, cur_e, cur_cov, cur_n = a, b, b - a, 1
            else:
                cur_e = b; cur_cov += b - a; cur_n += 1
        macros.append((cur_s, cur_e, cur_cov, cur_n))
        out.append(f"aux macro-regions (split at gaps > {mib(MACRO_GAP)}): {len(macros)}")
        for i, (a, b, cov, n) in enumerate(macros):
            out.append(f"  macro[{i}] {hx(a)}..{hx(b)} span {hx(b-a)} ({mib(b-a)}), "
                       f"union {cov} ({mib(cov)}), density {100.0*cov/(b-a):.1f}%, merged intervals {n}")
        out.append("largest aux merged intervals:")
        for a, b in sorted(merged_aux, key=lambda t: -(t[1] - t[0]))[:10]:
            out.append(f"  {hx(a)}..{hx(b)} ({hx(b-a)}, {mib(b-a)})")
        if gaps_aux:
            glens = sorted(g[2] for g in gaps_aux)
            gap_buckets = Counter()
            for g in glens:
                if g <= 0x10000: gap_buckets["<=64KiB"] += 1
                elif g <= 0x100000: gap_buckets["<=1MiB"] += 1
                elif g <= 16 * 1024 * 1024: gap_buckets["<=16MiB"] += 1
                elif g <= 64 * 1024 * 1024: gap_buckets["<=64MiB"] += 1
                else: gap_buckets[">64MiB"] += 1
            out.append(f"aux inter-interval gaps: {len(gaps_aux)}; min {hx(glens[0])}, median {hx(glens[len(glens)//2])}, max {hx(glens[-1])}; buckets {dict(gap_buckets)}")
            for gs, ge, gl in sorted(gaps_aux, key=lambda g: -g[2])[:10]:
                out.append(f"  largest gap {hx(gs)}..{hx(ge)} ({hx(gl)}, {mib(gl)})")
        # start alignment
        for unit in (0x100000, 0x10000, PAGE):
            c = sum(1 for s in aux if s["start"] % unit == 0)
            out.append(f"aux starts aligned to {hx(unit)}: {c}/{len(aux)} ({100.0*c/len(aux):.1f}%)")
        # distinct-range overlaps (proper sweep over distinct ranges)
        distinct_sorted = sorted(aranges.keys())
        d_pairs = 0; d_involved = set()
        max_end = -1; max_r = None
        for r in distinct_sorted:
            if max_r is not None and r[0] < max_end:
                d_pairs += 1; d_involved.add(r); d_involved.add(max_r)
            if r[1] > max_end:
                max_end = r[1]; max_r = r
        same_start = defaultdict(set)
        for (a, b) in distinct_sorted:
            same_start[a].add(b)
        ss_groups = {k: v for k, v in same_start.items() if len(v) > 1}
        out.append(f"aux distinct ranges overlapping another distinct range (sweep pairs): {d_pairs}; "
                   f"distinct ranges involved in any overlap: {len(d_involved)}")
        out.append(f"aux same-start different-end groups (distinct ranges sharing a start): {len(ss_groups)}")
        for st in sorted(ss_groups)[:8]:
            ends = sorted(ss_groups[st])
            out.append(f"  start {hx(st)} ends {[hx(e) for e in ends]}")
        # idx-pair relations for duplicated aux idx values
        rel = Counter()
        by_idx_tmp = defaultdict(list)
        for s in aux:
            by_idx_tmp[s["idx"]].append(s)
        for idx, lst in by_idx_tmp.items():
            if len(lst) != 2:
                continue
            a, b = lst
            if (a["start"], a["end"]) == (b["start"], b["end"]):
                rel["identical_range"] += 1
            elif a["end"] <= b["start"] or b["end"] <= a["start"]:
                rel["disjoint"] += 1
            elif (a["start"] <= b["start"] and b["end"] <= a["end"]) or (b["start"] <= a["start"] and a["end"] <= b["end"]):
                rel["one_contains_other"] += 1
            else:
                rel["partial_overlap"] += 1
        out.append(f"aux duplicated-idx pair relations: {dict(rel)}")
        out.append(f"aux size: min {hx(sizes[0])} p50 {hx(pct(0.5))} p90 {hx(pct(0.9))} p99 {hx(pct(0.99))} max {hx(sizes[-1])}; "
                   f"mean {sum(sizes)/len(sizes):.0f}")
        out.append(f"aux size buckets: {dict(buckets)}")
        out.append(f"aux most common sizes: {[(hx(k), v) for k, v in size_counter.most_common(12)]}")
        # examples: first duplicate groups in VA order + largest duplicated ranges
        by_range = defaultdict(list)
        for s in aux:
            by_range[(s["start"], s["end"])].append(s)
        dup_sorted = sorted(adup.items(), key=lambda kv: kv[0][0])
        out.append("example duplicate-range groups (lowest VAs):")
        for (a, b), cnt in dup_sorted[:8]:
            idxs = sorted(s["idx"] for s in by_range[(a, b)])
            out.append(f"  {hx(a)}-{hx(b)} ({hx(b-a)}) x{cnt} idx={idxs}")
        out.append("largest duplicate-range groups:")
        for (a, b), cnt in sorted(adup.items(), key=lambda kv: -(kv[0][1]-kv[0][0]))[:8]:
            idxs = sorted(s["idx"] for s in by_range[(a, b)])
            out.append(f"  {hx(a)}-{hx(b)} ({hx(b-a)}) x{cnt} idx={idxs}")
        # idx-collision structure within aux: same idx, identical range vs different range
        by_idx = defaultdict(list)
        for s in aux:
            by_idx[s["idx"]].append(s)
        same = diff = 0
        for idx, lst in by_idx.items():
            if len(lst) > 1:
                if len({(x["start"], x["end"]) for x in lst}) == 1:
                    same += 1
                else:
                    diff += 1
        out.append(f"aux idx values used >1x: {same+diff}; of those, all files share one range: {same}; "
                   f"idx reused for different ranges: {diff}")
        idx_deltas = []
        for (a, b), cnt in adup.items():
            if cnt == 2:
                ii = sorted(s["idx"] for s in by_range[(a, b)])
                idx_deltas.append(ii[1] - ii[0])
        idx_deltas.sort()
        if idx_deltas:
            out.append(f"aux duplicate-range idx deltas (2nd file idx - 1st): min {idx_deltas[0]}, "
                       f"p50 {idx_deltas[len(idx_deltas)//2]}, p90 {idx_deltas[int(0.9*len(idx_deltas))]}, "
                       f"max {idx_deltas[-1]}; delta==1 count {sum(1 for d in idx_deltas if d == 1)}")
        dup_file_bytes = sum(s["file_size"] for s in aux if aranges[(s["start"], s["end"])] > 1)
        out.append(f"aux bytes in ranges captured twice: {dup_file_bytes}; in singleton ranges: "
                   f"{sum(s['file_size'] for s in aux) - dup_file_bytes}")
        # non-identical overlaps within aux: count segment pairs overlapping but not equal ranges
        ordered_aux = sorted(aux, key=lambda x: (x["start"], x["end"]))
        partial = 0; partial_ex = []
        for a, b in zip(ordered_aux, ordered_aux[1:]):
            # consecutive-in-sorted-order heuristic only; labelled as such
            if b["start"] < a["end"] and (a["start"], a["end"]) != (b["start"], b["end"]):
                partial += 1
                if len(partial_ex) < 8:
                    partial_ex.append((a, b))
        out.append(f"aux consecutive-sorted partial overlaps (heuristic, adjacent pairs only): {partial}")
        for a, b in partial_ex:
            out.append(f"  {fmt_seg(a)}")
            out.append(f"  {fmt_seg(b)}")
        stats["aux"] = {
            "files": len(aux), "distinct_ranges": len(aranges),
            "dup_groups": len(adup),
            "multiplicity": {str(k): v for k, v in sorted(Counter(aranges.values()).items())},
            "extra_copies": sum(v - 1 for v in adup.values()),
            "file_bytes": sum(s["file_size"] for s in aux),
            "raw_va_bytes": sum(s["va_len"] for s in aux),
            "union_bytes": cov_aux,
            "merged_intervals_count": len(merged_aux),
            "macro_regions": [{"start": a, "end": b, "union_bytes": cov, "merged_intervals": n}
                              for a, b, cov, n in macros],
            "distinct_range_overlap_pairs": d_pairs,
            "distinct_ranges_in_overlaps": len(d_involved),
            "same_start_diff_end_groups": len(ss_groups),
            "idx_pair_relations": dict(rel),
            "start_aligned_1MiB": sum(1 for s in aux if s["start"] % 0x100000 == 0),
            "start_aligned_64KiB": sum(1 for s in aux if s["start"] % 0x10000 == 0),
            "idx_min": min(s["idx"] for s in aux), "idx_max": max(s["idx"] for s in aux),
            "idx_distinct": len(set(s["idx"] for s in aux)),
            "idx_reused_same_range": same, "idx_reused_diff_range": diff,
            "dup_range_idx_delta": {"min": idx_deltas[0], "p50": idx_deltas[len(idx_deltas)//2],
                                    "p90": idx_deltas[int(0.9*len(idx_deltas))], "max": idx_deltas[-1],
                                    "eq1": sum(1 for d in idx_deltas if d == 1)} if idx_deltas else None,
            "bytes_in_twice_captured_ranges": dup_file_bytes,
            "size_min": sizes[0], "size_p50": pct(0.5), "size_p90": pct(0.9),
            "size_p99": pct(0.99), "size_max": sizes[-1],
            "size_buckets": dict(buckets),
            "dup_examples_low": [{"start": k[0][0], "end": k[0][1], "count": k[1],
                                  "idx": sorted(s["idx"] for s in by_range[k[0]])} for k in dup_sorted[:8]],
            "dup_examples_large": [{"start": k[0][0], "end": k[0][1], "count": k[1],
                                    "idx": sorted(s["idx"] for s in by_range[k[0]])}
                                   for k in sorted(adup.items(), key=lambda kv: -(kv[0][1]-kv[0][0]))[:8]],
            "partial_overlap_adjacent_pairs": partial,
            "partial_overlap_examples": [[a["name"], b["name"]] for a, b in partial_ex],
        }

    # --- large anon / high VA
    out.append("\n## Large / high-VA anonymous regions")
    anon = [s for s in segs if s["module"] == "anon" or s["module"].startswith("anon_")]
    out.append(f"modules named anon/anon_*: {len(set(s['module'] for s in anon))} distinct, {len(anon)} files, "
               f"{sum(s['file_size'] for s in anon)} bytes")
    for s in sorted(anon, key=lambda x: -x["va_len"])[:20]:
        out.append(f"  {fmt_seg(s)}")
    high = [s for s in segs if s["module"] != "_aux_" and s["start"] >= 0x1000000000]
    out.append(f"\nnon-aux files with VA >= 0x1000000000: {len(high)}; bytes {sum(s['file_size'] for s in high)} "
               f"({gib(sum(s['file_size'] for s in high))}); distinct modules {len(set(s['module'] for s in high))}")
    merged_high, cov_high = merge_intervals([(s["start"], s["end"]) for s in high])
    out.append(f"merged high-VA intervals: {len(merged_high)}; union bytes {cov_high} ({gib(cov_high)})")
    for a, b in merged_high:
        out.append(f"  {hx(a)}..{hx(b)} ({hx(b-a)}, {mib(b-a)})")
    out.append("largest non-aux files overall:")
    for s in sorted([s for s in segs if s["module"] != "_aux_"], key=lambda x: -x["file_size"])[:20]:
        out.append(f"  {fmt_seg(s)}")
    stats["anon_files"] = len(anon)
    stats["anon_distinct_modules"] = len(set(s["module"] for s in anon))
    stats["anon_bytes"] = sum(s["file_size"] for s in anon)
    stats["anon_top"] = [{k: s[k] for k in ("idx","start","end","va_len","prot","module","file_size","name")}
                          for s in sorted(anon, key=lambda x: -x["va_len"])[:20]]
    stats["high_va_nonaux"] = {"files": len(high), "bytes": sum(s["file_size"] for s in high),
                               "intervals": [[a, b] for a, b in merged_high], "union_bytes": cov_high}
    stats["largest_nonaux"] = [{k: s[k] for k in ("idx","start","end","va_len","prot","module","file_size","name")}
                                for s in sorted([s for s in segs if s["module"] != "_aux_"],
                                                  key=lambda x: -x["file_size"])[:20]]
    stats["largest_all"] = [{k: s[k] for k in ("idx","start","end","va_len","prot","module","file_size","name")}
                             for s in sorted(segs, key=lambda x: -x["file_size"])[:10]]

    # --- per-module summary (for table + stats)
    mod_rows = []
    for name, lst in modules.items():
        merged, cov = merge_intervals([(s["start"], s["end"]) for s in lst])
        # ranges text: merged intervals (aux handled separately in prose; still list count)
        mod_rows.append({
            "module": name,
            "count": len(lst),
            "va_min": min(s["start"] for s in lst),
            "va_max": max(s["end"] for s in lst),
            "file_bytes": sum(s["file_size"] for s in lst),
            "va_bytes_raw": sum(s["va_len"] for s in lst),
            "union_bytes": cov,
            "merged_intervals": len(merged),
            "merged": merged,
            "prots": dict(sorted(Counter(s["prot"] for s in lst).items())),
        })
    mod_rows.sort(key=lambda r: (r["va_min"], r["module"]))
    stats["modules"] = [{k: v for k, v in r.items() if k != "merged"} | {"merged": r["merged"]}
                        for r in mod_rows]

    # module-class rollups
    def classify(name):
        if name == "_aux_": return "__aux_"
        if name == "executable": return "executable"
        if name == "anon" or name.startswith("anon_"): return "anon*"
        if name.startswith("libSce") and (name.endswith(".sprx") or name.endswith(".spr.bin") or ".sprx" in name): return "libSce*.sprx/spr"
        if name.endswith(".sprx") or name.endswith(".prx"): return "*.prx/*.sprx other"
        if "TlsBlk" in name: return "SceKernelTlsBlk*"
        if name.startswith("tid_"): return "tid_* thread stacks"
        if name.startswith("_"): return "named _* (shm/other)"
        return "other named mappings"
    classes = defaultdict(lambda: {"files": 0, "bytes": 0, "modules": set()})
    for name, lst in modules.items():
        c = classify(name)
        classes[c]["files"] += len(lst)
        classes[c]["bytes"] += sum(s["file_size"] for s in lst)
        classes[c]["modules"].add(name)
    out.append("\n## Module-class rollup")
    for c, v in sorted(classes.items(), key=lambda kv: -kv[1]["bytes"]):
        out.append(f"  {c}: {len(v['modules'])} distinct names, {v['files']} files, {v['bytes']} bytes ({gib(v['bytes'])})")
    stats["classes"] = {c: {"distinct": len(v["modules"]), "files": v["files"], "bytes": v["bytes"]}
                        for c, v in classes.items()}

    counts_sorted = sorted(((len(v), k) for k, v in modules.items()), reverse=True)
    out.append("\n## Largest modules by segment count")
    for cnt, name in counts_sorted[:20]:
        out.append(f"  {name}: {cnt}")
    out.append("\n## Largest modules by file bytes")
    for r in sorted(mod_rows, key=lambda r: -r["file_bytes"])[:20]:
        out.append(f"  {r['module']}: {r['file_bytes']} bytes ({gib(r['file_bytes'])}), {r['count']} files, "
                   f"VA {hx(r['va_min'])}..{hx(r['va_max'])}, prots {r['prots']}")
    stats["top_count_modules"] = [(k, v) for v, k in counts_sorted[:20]]
    stats["top_bytes_modules"] = [r["module"] for r in sorted(mod_rows, key=lambda r: -r["file_bytes"])[:20]]

    # non-aux overlaps detail
    nonaux = [s for s in segs if s["module"] != "_aux_"]
    pairs, examples = overlap_pairs(nonaux)
    out.append(f"\n## Non-aux overlaps (sweep count): {pairs}")
    for a, b in examples:
        out.append(f"  {fmt_seg(a)}")
        out.append(f"  {fmt_seg(b)}")
    stats["nonaux_overlap_sweep"] = pairs
    stats["nonaux_overlap_examples"] = [[a["name"], b["name"]] for a, b in examples]

    # duplicate exact ranges outside aux
    na_ranges = Counter((s["start"], s["end"]) for s in nonaux)
    na_dups = [(k, v) for k, v in na_ranges.items() if v > 1]
    out.append(f"non-aux exact-duplicate ranges: {len(na_dups)}")
    for (a, b), cnt in sorted(na_dups)[:20]:
        names = [s["name"] for s in nonaux if s["start"] == a and s["end"] == b]
        out.append(f"  {hx(a)}-{hx(b)} x{cnt} {names}")
    stats["nonaux_dup_ranges"] = [{"start": k[0], "end": k[1], "count": v} for k, v in sorted(na_dups)]

    text = "\n".join(out)
    print(text)
    if args.json_out:
        with open(args.json_out, "w") as f:
            json.dump(stats, f, indent=1, default=str)
    if args.module_table_out:
        with open(args.module_table_out, "w") as f:
            f.write("| Module | Segs | VA range(s) (merged) | Prots | File bytes | Union VA bytes |\n")
            f.write("|---|---:|---|---|---:|---:|\n")
            for r in mod_rows:
                if r["merged_intervals"] == 1:
                    rng = f"{hx(r['merged'][0][0])}–{hx(r['merged'][0][1])}"
                elif r["merged_intervals"] <= 4:
                    rng = "; ".join(f"{hx(a)}–{hx(b)}" for a, b in r["merged"])
                else:
                    rng = (f"{r['merged_intervals']} merged intervals; "
                           f"{hx(r['va_min'])}–{hx(r['va_max'])} overall")
                prots_s = ",".join(f"p{p}×{c}" for p, c in sorted(r["prots"].items()))
                mod = r["module"].replace("|", "\\|")
                f.write(f"| `{mod}` | {r['count']} | {rng} | {prots_s} | {r['file_bytes']} | {r['union_bytes']} |\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
