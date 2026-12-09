#!/usr/bin/env python3
"""Phase-1 AGC inventory gate (Workstream L5).

Consumes a T0 tap JSONL (docs/dev/experimental/AGC_TAP_DESIGN.md sec.3;
current runtime schema in KytyShim EntryGpu.cpp TapSubmit: serial, queue,
addr, dw, caller_pc[, words]) plus reference counts, and produces the
gate verdict: per-queue draw/dispatch/barrier counts T0 vs reference,
with every residual assigned to a named bucket carrying packet-offset
evidence. Exit 0 only if every residual is bucketed and no hard
completeness failure (stub bypass, dropped tap records, duplicate
serials, dw/words mismatch, malformed tap lines, incomplete records,
group-index gaps) is present.

Reference sources:
  * Primary: `[kyty-submit-scan]` cumulative lines in a run's game.log
    (graphicsRun.cpp ScanAhead logging; format verified against
    <data-disk>/anykyty-test/phase8-20261208/**/game.log). NOTE: sampled
    logs contain no literal `DebugCounters` lines; the submit-scan
    line is the pre-execution comparator of design sec.4.1. A generic
    `Draws=/Dispatches=/QueueSubmits=...` DebugCounters-style line is
    also parsed when present (secondary, see INVENTORY_GATE.md).
  * Or --reference-json {"submissions":N,"draws":N,"dispatches":N,
    "ends":{rewind,unreadable,malformed,budget,error},
    "barriers":{...}, "debug_counters":{Draws,...}}.

Tap records may carry `words` (walked with the sibling
agc_pass_inventory.inventory() -- the same counting rules, never a
reimplementation), or precomputed `ops`/`counts` (design sec.3
schema). Records with neither are `tap_words_missing` incomplete
records and hard-fail the gate unless --allow-missing-words.

Optional integrator fields understood (INVENTORY_GATE.md spec):
  group {id,index,count} or flat group/group_index/group_count (T1);
  flip_join [{token,offset_dw,handle,index,mode,argument}] (T2 EOP);
  stub_hits / tap_bypass_stub_hits cumulative snapshot per record,
  stub_hits_by_site, and {"type":"stub"|"flip"|"suspend"|"summary"}
  side records; drops/dropped tap counters; gnm_merged/gnm flag.

Windows: submit-scan/DebugCounters lines are cumulative for the run.
--window last (default) uses the final sample; --window delta uses
last-minus-first, for a tap capture that started after the reference
run's first sample (align tap start/stop with the log window).
Exit codes: 0 PASS, 1 FAIL, 2 usage/input errors. Stdlib only.
"""
import argparse
import json
import os
import re
import sys
from collections import Counter, defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from agc_pass_inventory import inventory as walker_inventory
except Exception:  # pragma: no cover - sibling import guard
    walker_inventory = None

SUBMIT_SCAN_RE = re.compile(
    r"\[kyty-submit-scan\] submissions (\d+); draws (\d+), dispatches (\d+); "
    r"sent to translation: draws (\d+), dispatches (\d+); seen before (\d+); "
    r"queue full (\d+); ray tracing library programs (\d+); "
    r"indirect draws with a draw index (\d+); scans ended by rewind (\d+), "
    r"unreadable memory (\d+), unknown packets (\d+), budget (\d+), errors (\d+); "
    r"translation errors (\d+)"
)
DC_KEYS = ("Draws", "DrawInstances", "IndirectDraws", "Dispatches", "QueueSubmits")
DC_VALUE_RE = re.compile(r"\b(" + "|".join(DC_KEYS) + r")\s*[=:]\s*(\d+)")


def parse_int(value):
    """Accept int, decimal string, or 0x-prefixed string; else None."""
    if value is None or isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value
    if isinstance(value, float) and float(value).is_integer():
        return int(value)
    if isinstance(value, str):
        text = value.strip()
        if not text:
            return None
        try:
            return int(text, 16) if text.lower().startswith(("0x", "0X")) else int(text, 10)
        except ValueError:
            return None
    return None


def parse_words(value):
    """Tap `words`: space-separated hex string, or list of ints."""
    if isinstance(value, str):
        out = []
        for tok in value.split():
            try:
                out.append(int(tok, 16))
            except ValueError:
                return None
        return out
    if isinstance(value, list):
        words = [parse_int(v) for v in value]
        return words if all(w is not None for w in words) else None
    return None


def parse_submit_scan_line(line):
    m = SUBMIT_SCAN_RE.search(line)
    if not m:
        return None
    g = [int(x) for x in m.groups()]
    return {
        "submissions": g[0], "draws": g[1], "dispatches": g[2],
        "sent_draws": g[3], "sent_dispatches": g[4], "seen_before": g[5],
        "queue_full": g[6], "library": g[7], "unindexed": g[8],
        "ends": {"rewind": g[9], "unreadable": g[10], "malformed": g[11],
                 "budget": g[12], "error": g[13]},
        "translation_errors": g[14],
    }


def parse_debug_counters_line(line):
    """Generic DebugCounters-style line, e.g. 'Draws=1209 Dispatches=7 ...'.

    Requires >=2 recognised keys so prose mentioning one counter does
    not become a reference sample."""
    found = {k: int(v) for k, v in DC_VALUE_RE.findall(line)}
    return found if len(found) >= 2 else None


def _subtract_sample(last, first):
    def sub(a, b):
        if isinstance(a, dict):
            return {k: sub(a.get(k, 0), b.get(k, 0)) for k in a}
        return a - b
    return sub(last, first)


def _window(samples, window, what):
    if not samples:
        return None
    if window == "delta":
        if len(samples) < 2:
            raise ValueError(f"--window delta needs >=2 {what} samples in log, got {len(samples)}")
        return _subtract_sample(samples[-1], samples[0])
    return samples[-1]


def load_reference_log(path, window):
    scans, counters = [], []
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            scan = parse_submit_scan_line(line)
            if scan is not None:
                scans.append(scan)
                continue
            dc = parse_debug_counters_line(line)
            if dc is not None:
                counters.append(dc)
    ref = {"source": path, "window": window, "submit_scan": _window(scans, window, "submit-scan"),
           "debug_counters": _window(counters, window, "DebugCounters"), "barriers": None}
    if scans and window in ("last", "delta"):
        # Align tap serials to the cumulative scan-submission window. Valid
        # when flip joins are verified empty / no drops (gate checks both);
        # with EOP splits the serial==scan-submissions mapping is approximate
        # and residuals surface as failures rather than silently passing.
        lo = scans[0].get("submissions", 0) if window == "delta" else 0
        ref["_tap_serial_window"] = (lo, scans[-1].get("submissions", 0))
    if ref["submit_scan"] is None and ref["debug_counters"] is None:
        raise ValueError(f"{path}: no [kyty-submit-scan] or DebugCounters reference lines found")
    return ref


def load_reference_json(path):
    with open(path, encoding="utf-8") as handle:
        obj = json.load(handle)
    if not isinstance(obj, dict):
        raise ValueError(f"{path}: reference JSON must be an object")
    ends = dict(obj.get("ends") or {})
    if "malformed" not in ends and "unknown_packets" in ends:
        ends["malformed"] = ends.pop("unknown_packets")
    for key in ("rewind", "unreadable", "malformed", "budget", "error"):
        ends.setdefault(key, int(obj.get(f"ends_{key}", 0) or 0))
    scan = None
    if any(k in obj for k in ("submissions", "draws", "dispatches")):
        scan = {
            "submissions": int(obj.get("submissions", 0) or 0),
            "draws": int(obj.get("draws", 0) or 0),
            "dispatches": int(obj.get("dispatches", 0) or 0),
            "sent_draws": int(obj.get("sent_draws", 0) or 0),
            "sent_dispatches": int(obj.get("sent_dispatches", 0) or 0),
            "seen_before": int(obj.get("seen_before", 0) or 0),
            "queue_full": int(obj.get("queue_full", 0) or 0),
            "library": int(obj.get("library", 0) or 0),
            "unindexed": int(obj.get("unindexed", 0) or 0),
            "ends": {k: int(ends[k] or 0) for k in ("rewind", "unreadable", "malformed", "budget", "error")},
            "translation_errors": int(obj.get("translation_errors", 0) or 0),
        }
    dc = obj.get("debug_counters") or obj.get("DebugCounters")
    barriers = obj.get("barriers")
    return {"source": path, "window": "reference-json", "submit_scan": scan,
            "debug_counters": {str(k): int(v) for k, v in dc.items()} if isinstance(dc, dict) else None,
            "barriers": {str(k): int(v) for k, v in barriers.items()} if isinstance(barriers, dict) else None}


def load_tap(path):
    records, malformed = [], 0
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            line = line.strip()
            if not line:
                continue
            try:
                obj = json.loads(line)
            except ValueError:
                malformed += 1
                continue
            if isinstance(obj, dict):
                records.append(obj)
            else:
                malformed += 1
    return records, malformed


class Evidence:
    """Named-bucket evidence (serial/queue/offset_dw) with a display cap."""

    def __init__(self, limit):
        self.limit = limit
        self.counts = Counter()
        self.items = defaultdict(list)

    def add(self, bucket, serial=None, queue=None, offset_dw=None):
        self.counts[bucket] += 1
        if len(self.items[bucket]) < self.limit:
            self.items[bucket].append(
                {"serial": serial, "queue": queue, "offset_dw": offset_dw})

    def view(self):
        return {name: {"count": self.counts[name], "evidence": self.items[name]}
                for name in sorted(self.counts)}


def _record_counter(raw, names):
    for name in names:
        val = parse_int(raw.get(name))
        if val is not None:
            return val
    return None


def analyse_tap(records, malformed_lines, evidence_limit):
    ev = Evidence(evidence_limit)
    per_queue = {}
    totals = Counter(submits=0, draws=0, dispatches=0, barriers=0,
                     indirect_draw_ops=0, dispatch_indirect_ops=0,
                     conditional_ops=0, incomplete_records=0)
    seen_serials, dup_serials = Counter(), []
    groups = {}          # group id -> {"declared": count|None, "indexes": set}
    records_with_group = 0
    groups_missing = 0
    dw_mismatches = 0
    stub_snapshot_max = 0
    stub_event_max = 0
    stub_by_site = Counter()
    drop_total = 0
    eop_splits = 0
    expected_scan_delta = 0   # extra ScanAhead submissions from EOP splits
    flip_join_missing_records = 0
    flip_join_invalid = 0
    cpu_flips = reserves = suspends = 0
    gnm_records = 0

    def queue_entry(queue):
        return per_queue.setdefault(queue, {
            "submits": 0, "draws": 0, "dispatches": 0, "barriers": {},
            "barrier_total": 0, "indirect_buffer_ops": 0, "gnm_records": 0})

    for raw in records:
        rtype = raw.get("type") or raw.get("kind") if isinstance(raw.get("type"), str) else raw.get("type")
        if rtype in ("summary", "flip", "suspend", "stub"):
            if rtype == "flip":
                if raw.get("flip_kind") == "reserve_eop" or raw.get("reserve"):
                    reserves += 1
                else:
                    cpu_flips += 1
            elif rtype == "suspend":
                suspends += 1
            elif rtype == "stub":
                val = _record_counter(raw, ("stub_hits", "tap_bypass_stub_hits"))
                if val is not None:
                    stub_event_max = max(stub_event_max, val)
                site = raw.get("site")
                if site:
                    stub_by_site[str(site)] += 1
            snap = _record_counter(raw, ("stub_hits", "tap_bypass_stub_hits", "stub_bypass_hits"))
            if snap is not None:
                stub_snapshot_max = max(stub_snapshot_max, snap)
            dist = raw.get("stub_hits_by_site")
            if isinstance(dist, dict):
                for site, val in dist.items():
                    parsed = parse_int(val)
                    if parsed is not None:
                        stub_by_site[str(site)] = max(stub_by_site[str(site)], parsed)
            drops = raw.get("drops")
            if isinstance(drops, dict):
                for val in drops.values():
                    parsed = parse_int(val)
                    if parsed is not None:
                        drop_total += parsed
            else:
                drop_total += _record_counter(raw, ("dropped", "tap_drops", "drops")) or 0
            continue

        serial = parse_int(raw.get("serial") if raw.get("serial") is not None else raw.get("tap_serial"))
        queue = parse_int(raw.get("queue"))
        queue = 0 if queue is None else queue
        dw = parse_int(raw.get("dw") if raw.get("dw") is not None else raw.get("dw_num"))
        entry = queue_entry(queue)
        entry["submits"] += 1
        totals["submits"] += 1
        if serial is not None:
            seen_serials[serial] += 1
            if seen_serials[serial] == 2:
                dup_serials.append(serial)
                ev.add("duplicate_serial", serial=serial, queue=queue)

        snap = _record_counter(raw, ("stub_hits", "tap_bypass_stub_hits", "stub_bypass_hits"))
        if snap is not None:
            stub_snapshot_max = max(stub_snapshot_max, snap)
        drops = raw.get("drops")
        if isinstance(drops, dict):
            for val in drops.values():
                parsed = parse_int(val)
                if parsed is not None:
                    drop_total += parsed
        else:
            drop_total += _record_counter(raw, ("dropped", "tap_drops")) or 0
        if _record_counter(raw, ("gnm_merged", "gnm")) or raw.get("source") == "gnm":
            gnm_records += 1
            entry["gnm_records"] += 1
            ev.add("gnm_merge", serial=serial, queue=queue)

        # --- T1 group (SubmitMany) ---
        group_id, group_index, group_count = None, None, None
        grp = raw.get("group")
        if isinstance(grp, dict):
            group_id = parse_int(grp.get("id"))
            group_index = parse_int(grp.get("index"))
            group_count = parse_int(grp.get("count"))
        elif grp is not None:
            group_id = parse_int(grp)
        if group_id is None:
            group_id = parse_int(raw.get("group_id"))
        if group_index is None:
            group_index = parse_int(raw.get("group_index"))
        if group_count is None:
            group_count = parse_int(raw.get("group_count"))
        if group_id:
            records_with_group += 1
            slot = groups.setdefault(group_id, {"declared": group_count, "indexes": set(), "records": 0})
            slot["records"] += 1
            if group_count is not None:
                slot["declared"] = group_count
            if group_index is not None:
                slot["indexes"].add(group_index)
        else:
            groups_missing += 1

        # --- inventory: ops/counts as stamped, else walker over words ---
        counts = Counter()
        buckets = raw.get("buckets") if isinstance(raw.get("buckets"), dict) else {}
        ops = raw.get("ops") if isinstance(raw.get("ops"), list) else None
        words = parse_words(raw.get("words")) if raw.get("words") is not None else None
        if dw is not None and words is not None and len(words) != dw:
            dw_mismatches += 1
            ev.add("dw_mismatch", serial=serial, queue=queue)
        if ops is not None:
            for op in ops:
                if not isinstance(op, dict):
                    continue
                kind = op.get("kind")
                off = parse_int(op.get("offset_dw"))
                if op.get("conditional"):
                    totals["conditional_ops"] += 1
                if kind in ("Draw", "DrawIndirect", "DrawIndexIndirect"):
                    counts["draws"] += 1
                    if kind != "Draw":
                        totals["indirect_draw_ops"] += 1
                elif kind in ("Dispatch", "DispatchIndirect"):
                    counts["dispatches"] += 1
                    if kind == "DispatchIndirect":
                        totals["dispatch_indirect_ops"] += 1
                elif kind == "Barrier":
                    bname = str(op.get("barrier") or "Unknown")
                    counts[f"barrier_{bname}"] += 1
                elif kind == "IndirectBuffer":
                    entry["indirect_buffer_ops"] += 1
                    ev.add("indirect_unreadable", serial=serial, queue=queue, offset_dw=off)
                elif kind == "DrawNonCanonical":
                    ev.add("noncanonical", serial=serial, queue=queue, offset_dw=off)
            stamped = raw.get("counts")
            if isinstance(stamped, dict):
                for key, val in stamped.items():
                    parsed = parse_int(val)
                    if parsed is not None:
                        counts[str(key)] = parsed
        elif words is not None:
            if walker_inventory is None:
                totals["incomplete_records"] += 1
                ev.add("tap_words_missing", serial=serial, queue=queue)
            else:
                inv = walker_inventory(words, queue=queue)
                counts.update({k: int(v) for k, v in (inv.get("counts") or {}).items()})
                for key, val in (inv.get("buckets") or {}).items():
                    if key.endswith("_offset_dw"):
                        continue
                    for _ in range(int(val or 0)):
                        off = None
                        if key == "rewind_truncated":
                            off = inv["buckets"].get("rewind_offset_dw")
                        elif key == "malformed":
                            off = inv["buckets"].get("malformed_offset_dw")
                        ev.add(key, serial=serial, queue=queue,
                               offset_dw=parse_int(off) if off is not None else None)
                for op in inv.get("ops") or []:
                    if op.get("kind") == "IndirectBuffer":
                        entry["indirect_buffer_ops"] += 1
                    if op.get("conditional"):
                        totals["conditional_ops"] += 1
                    if op.get("kind") in ("DrawIndirect", "DrawIndexIndirect"):
                        totals["indirect_draw_ops"] += 1
                    if op.get("kind") == "DispatchIndirect":
                        totals["dispatch_indirect_ops"] += 1
        elif isinstance(raw.get("counts"), dict):
            for key, val in raw["counts"].items():
                parsed = parse_int(val)
                if parsed is not None:
                    counts[str(key)] = parsed
        else:
            totals["incomplete_records"] += 1
            ev.add("tap_words_missing", serial=serial, queue=queue)
        for bname, val in buckets.items():
            parsed = parse_int(val)
            # Stamped buckets from a future runtime are additive evidence
            # labels only; walker/ops-derived evidence above is counted
            # once. Stamp-only names (e.g. budget) are recorded here.
            if parsed and bname not in ev.counts:
                for _ in range(parsed):
                    ev.add(str(bname), serial=serial, queue=queue)

        entry["draws"] += counts.get("draws", 0)
        entry["dispatches"] += counts.get("dispatches", 0)
        totals["draws"] += counts.get("draws", 0)
        totals["dispatches"] += counts.get("dispatches", 0)
        for key, val in counts.items():
            if key.startswith("barrier_"):
                bname = key[len("barrier_"):]
                entry["barriers"][bname] = entry["barriers"].get(bname, 0) + int(val)
                entry["barrier_total"] += int(val)
                totals["barriers"] += int(val)

        # --- T2 flip joins (EOP-split points) ---
        joins = raw.get("flip_join") if raw.get("flip_join") is not None else raw.get("flip_joins")
        if joins is None:
            flip_join_missing_records += 1
        elif isinstance(joins, list):
            offsets = []
            tokens = set()
            for join in joins:
                if not isinstance(join, dict):
                    flip_join_invalid += 1
                    continue
                off = parse_int(join.get("offset_dw") if join.get("offset_dw") is not None
                                else join.get("end", join.get("offset")))
                token = parse_int(join.get("token"))
                valid = off is not None and dw is not None and 0 < off <= dw \
                    and token not in tokens
                if token is not None:
                    tokens.add(token)
                if not valid:
                    flip_join_invalid += 1
                    ev.add("flip_join_invalid", serial=serial, queue=queue, offset_dw=off)
                    continue
                offsets.append(off)
                eop_splits += 1
                ev.add("eop_split", serial=serial, queue=queue, offset_dw=off)
            bounds = [0] + sorted(offsets) + ([dw] if dw is not None else [])
            nonempty = sum(1 for a, b in zip(bounds, bounds[1:]) if b > a) if dw is not None else len(offsets) + 1
            expected_scan_delta += (nonempty - 1) + len(offsets)

    stub_hits = max(stub_snapshot_max, stub_event_max,
                    sum(stub_by_site.values()) if stub_by_site and not stub_event_max else 0)
    group_gaps = []
    for gid, slot in sorted(groups.items()):
        declared = slot["declared"]
        if declared is not None:
            missing = sorted(set(range(declared)) - slot["indexes"])
            if missing or slot["records"] != declared:
                group_gaps.append({"group": gid, "declared": declared,
                                   "records": slot["records"], "missing_indexes": missing})
    return {
        "per_queue": {str(q): per_queue[q] for q in sorted(per_queue)},
        "totals": dict(totals),
        "evidence": ev.view(),
        "evidence_counts": dict(ev.counts),
        "malformed_tap_lines": malformed_lines,
        "duplicate_serials": dup_serials,
        "dw_mismatches": dw_mismatches,
        "groups": {"records_with_group": records_with_group,
                   "records_without_group": groups_missing,
                   "distinct_groups": len(groups),
                   "gaps": group_gaps},
        "flip": {"eop_splits": eop_splits,
                 "expected_scan_submits_delta": expected_scan_delta,
                 "records_without_flip_join": flip_join_missing_records,
                 "invalid_flip_joins": flip_join_invalid,
                 "cpu_flips": cpu_flips, "reserve_eop": reserves,
                 "suspend_points": suspends},
        "stub_hits": stub_hits,
        "stub_hits_by_site": dict(stub_by_site),
        "dropped_records": drop_total,
        "gnm_records": gnm_records,
        "incomplete_records": totals["incomplete_records"],
    }


def explain_residual(metric, residual, tap, ends):
    """Assign a signed residual (reference - tap) to named buckets.

    Returns (assignments, unexplained). Positive residuals are
    unbounded-content buckets (indirect contents, missing/dropped/
    stub-bypassed submits): first evidenced bucket takes the whole
    quantity, which is the honest statement -- its true content is
    by construction uncounted by the tap. Negative residuals are
    scan-truncation buckets (the reference stopped early), except
    dispatch_indirect_scan_filter which is quantified by tap ops."""
    ev_counts = tap["evidence_counts"]
    indirect_ops = sum(q["indirect_buffer_ops"] for q in tap["per_queue"].values())
    assignments, unexplained = [], residual
    if residual > 0:
        candidates = [
            ("indirect_buffer_contents", indirect_ops, ev_counts.get("indirect_unreadable", 0)),
            ("tap_words_missing", tap["incomplete_records"], ev_counts.get("tap_words_missing", 0)),
            ("stub_bypass", tap["stub_hits"], tap["stub_hits"]),
            ("tap_dropped_records", tap["dropped_records"], tap["dropped_records"]),
            ("gnm_merge", tap["gnm_records"], ev_counts.get("gnm_merge", 0)),
        ]
        for bucket, weight, evidence_count in candidates:
            if unexplained <= 0:
                break
            if weight > 0 or evidence_count > 0:
                assignments.append({"bucket": bucket, "quantity": unexplained,
                                    "evidence_count": int(evidence_count or weight),
                                    "quantified": False})
                unexplained = 0
    elif residual < 0:
        excess = -residual
        truncation = [
            ("scan_unreadable_truncation", ends.get("unreadable", 0)),
            ("scan_budget_truncation", ends.get("budget", 0)),
            ("scan_malformed_truncation", ends.get("malformed", 0)),
            ("scan_error_truncation", ends.get("error", 0)),
        ]
        for bucket, ref_ends in truncation:
            if excess <= 0:
                break
            if ref_ends > 0:
                assignments.append({"bucket": bucket, "quantity": excess,
                                    "evidence_count": int(ref_ends), "quantified": False})
                excess = 0
        if excess > 0 and metric == "dispatches" and tap["totals"].get("dispatch_indirect_ops", 0) > 0:
            take = min(excess, tap["totals"]["dispatch_indirect_ops"])
            assignments.append({"bucket": "dispatch_indirect_scan_filter",
                                "quantity": take,
                                "evidence_count": tap["totals"]["dispatch_indirect_ops"],
                                "quantified": True})
            excess -= take
        if excess > 0 and ends.get("rewind", 0) > 0 and ev_counts.get("rewind_truncated", 0) > 0:
            assignments.append({"bucket": "rewind_semantics", "quantity": excess,
                                "evidence_count": int(ev_counts["rewind_truncated"]),
                                "quantified": False})
            excess = 0
        unexplained = -excess
    return assignments, unexplained


def build_verdict(tap, reference, allow_stub_bypass=False, allow_drops=False,
                  allow_missing_words=False):
    failures, warnings, comparisons = [], [], []
    scan = reference.get("submit_scan") if reference else None
    dcounters = reference.get("debug_counters") if reference else None
    ends = (scan or {}).get("ends") or {"rewind": 0, "unreadable": 0, "malformed": 0, "budget": 0, "error": 0}

    def compare(metric, tap_value, ref_value, ref_ends=None):
        residual = int(ref_value) - int(tap_value)
        assignments, unexplained = explain_residual(metric, residual, tap, ref_ends or ends)
        comparisons.append({"metric": metric, "tap": int(tap_value),
                            "reference": int(ref_value), "residual_reference_minus_tap": residual,
                            "assignments": assignments, "unexplained": unexplained})
        if unexplained != 0:
            failures.append(f"{metric}: unexplained residual {unexplained} "
                            f"(tap={tap_value} reference={ref_value})")

    if scan is not None:
        compare("draws", tap["totals"]["draws"], scan["draws"])
        compare("dispatches", tap["totals"]["dispatches"], scan["dispatches"])
        expected_submits = tap["totals"]["submits"] + tap["flip"]["expected_scan_submits_delta"]
        residual_submits = int(scan["submissions"]) - expected_submits
        assignments, unexplained = [], residual_submits
        if residual_submits > 0 and tap["stub_hits"] > 0:
            assignments.append({"bucket": "stub_bypass", "quantity": residual_submits,
                                "evidence_count": tap["stub_hits"], "quantified": False})
            unexplained = 0
        elif residual_submits > 0 and tap["dropped_records"] > 0:
            assignments.append({"bucket": "tap_dropped_records", "quantity": residual_submits,
                                "evidence_count": tap["dropped_records"], "quantified": False})
            unexplained = 0
        comparisons.append({"metric": "submissions_scan", "tap": tap["totals"]["submits"],
                            "reference": int(scan["submissions"]),
                            "expected_reference": expected_submits,
                            "eop_split_scan_delta": tap["flip"]["expected_scan_submits_delta"],
                            "residual_reference_minus_tap": int(scan["submissions"]) - tap["totals"]["submits"],
                            "assignments": assignments, "unexplained": unexplained})
        if unexplained != 0:
            hint = (" flip_join missing on "
                    f"{tap['flip']['records_without_flip_join']} record(s)"
                    if tap["flip"]["records_without_flip_join"] else "")
            failures.append(
                f"submissions_scan: unexplained residual {unexplained} "
                f"(tap records={tap['totals']['submits']}, expected scan submissions="
                f"{expected_submits} with EOP-split delta="
                f"{tap['flip']['expected_scan_submits_delta']}, "
                f"reference={scan['submissions']}).{hint}")
        # Scan end-reason cross-check (informational bucket accounting,
        # not a count residual): tap walker truncations vs scan ends.
        for end_name, bucket in (("rewind", "rewind_truncated"),
                                 ("unreadable", "indirect_unreadable"),
                                 ("malformed", "malformed")):
            ref_n = int(ends.get(end_name, 0) or 0)
            tap_n = int(tap["evidence_counts"].get(bucket, 0) or 0)
            if ref_n != tap_n:
                warnings.append(f"scan_end[{end_name}]: reference={ref_n} tap_bucket[{bucket}]={tap_n} "
                                "(end-reason tallies need not match 1:1 -- scan recurses "
                                "indirect buffers the tap cannot dereference)")
    if dcounters is not None:
        if "Draws" in dcounters:
            compare("debug_counters.Draws", tap["totals"]["draws"], dcounters["Draws"])
        if "Dispatches" in dcounters:
            compare("debug_counters.Dispatches", tap["totals"]["dispatches"], dcounters["Dispatches"])
        for key in ("IndirectDraws", "DrawInstances"):
            if key in dcounters:
                if tap["totals"].get("indirect_draw_ops", 0) > 0:
                    warnings.append(f"debug_counters.{key}={dcounters[key]}: indirect expansion "
                                    "(bucket: indirect_expansion, execution-side instance counts; "
                                    "tap counts each indirect op once)")
                else:
                    warnings.append(f"debug_counters.{key}={dcounters[key]} reported but tap has no "
                                    "indirect draw ops (bucket: indirect_expansion_unverified)")
        if "QueueSubmits" in dcounters:
            warnings.append(f"debug_counters.QueueSubmits={dcounters['QueueSubmits']}: host Vulkan "
                            "vkQueueSubmit count (bucket: queue_submits_host_vk_count; not a "
                            "guest-submit comparator, informational only)")
    ref_barriers = (reference or {}).get("barriers")
    if isinstance(ref_barriers, dict):
        tap_barriers = Counter()
        for q in tap["per_queue"].values():
            tap_barriers.update(q["barriers"])
        for kind in sorted(set(tap_barriers) | set(ref_barriers)):
            compare(f"barrier_{kind}", tap_barriers.get(kind, 0), ref_barriers.get(kind, 0))
    else:
        warnings.append("barriers: reference log carries no barrier counter "
                        "(bucket: barrier_reference_unavailable; tap barrier counts are "
                        "walker self-consistency only, per design sec.4)")

    # Hard completeness failures: residuals bucketed above cannot rescue
    # a capture that provably missed submits.
    if tap["stub_hits"] > 0 and not allow_stub_bypass:
        failures.append(f"stub_bypass: tap_bypass_stub_hits={tap['stub_hits']} "
                        f"by_site={tap['stub_hits_by_site'] or 'unknown'} -- submits may have "
                        "bypassed T0 entirely; inventory completeness unprovable "
                        "(--allow-stub-bypass for discovery runs)")
    if tap["dropped_records"] > 0 and not allow_drops:
        failures.append(f"tap_dropped_records={tap['dropped_records']} -- run invalid for gate "
                        "purposes (design sec.5.6; --allow-drops to override)")
    if tap["incomplete_records"] > 0 and not allow_missing_words:
        failures.append(f"tap_words_missing: {tap['incomplete_records']} record(s) carry neither "
                        "words nor ops/counts -- rerun with KYTY_AGC_TAP_WORDS=1 "
                        "(--allow-missing-words to override)")
    if tap["malformed_tap_lines"] > 0:
        failures.append(f"malformed tap JSONL lines={tap['malformed_tap_lines']}")
    if tap["duplicate_serials"]:
        failures.append(f"duplicate tap serials={tap['duplicate_serials']}")
    if tap["dw_mismatches"] > 0:
        failures.append(f"dw_mismatch: {tap['dw_mismatches']} record(s) whose words length != dw")
    if tap["flip"]["invalid_flip_joins"] > 0:
        failures.append(f"flip_join_invalid: {tap['flip']['invalid_flip_joins']} entr(y/ies) "
                        "with offset outside (0,dw] or duplicate token")
    for gap in tap["groups"]["gaps"]:
        failures.append(f"group_gap: group={gap['group']} declared={gap['declared']} "
                        f"records={gap['records']} missing_indexes={gap['missing_indexes']}")
    if tap["groups"]["records_without_group"] and tap["groups"]["records_with_group"]:
        warnings.append(f"T1 groups: {tap['groups']['records_without_group']} record(s) without "
                        "group id alongside grouped records (single submits have group=0 by design)")

    return {
        "gate": "FAIL" if failures else "PASS",
        "reference": reference,
        "tap": tap,
        "comparisons": comparisons,
        "failures": failures,
        "warnings": warnings,
    }


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--tap", required=True, help="T0 tap JSONL")
    ref = p.add_mutually_exclusive_group()
    ref.add_argument("--reference-log", help="run game.log with [kyty-submit-scan] lines")
    ref.add_argument("--reference-json", help="pre-parsed reference counts JSON")
    p.add_argument("--window", choices=("last", "delta"), default="last",
                   help="cumulative-sample window for --reference-log (default last)")
    p.add_argument("--allow-stub-bypass", action="store_true",
                   help="discovery runs only: stub_hits>0 does not fail the gate")
    p.add_argument("--allow-drops", action="store_true", help="dropped tap records do not fail")
    p.add_argument("--allow-missing-words", action="store_true",
                   help="records without words/ops do not fail completeness")
    p.add_argument("--evidence-limit", type=int, default=25)
    p.add_argument("--out", help="verdict JSON path (default stdout)")
    args = p.parse_args(argv)

    try:
        records, malformed = load_tap(args.tap)
        reference = None
        if args.reference_log:
            reference = load_reference_log(args.reference_log, args.window)
            window = reference.pop("_tap_serial_window", None)
            if window is not None:
                lo, hi = window
                records = [r for r in records
                           if isinstance(r.get("serial"), int) and lo < r["serial"] <= hi]
        elif args.reference_json:
            reference = load_reference_json(args.reference_json)
    except (OSError, ValueError) as exc:
        print(f"inventory_gate: {exc}", file=sys.stderr)
        return 2

    tap = analyse_tap(records, malformed, args.evidence_limit)
    verdict = build_verdict(tap, reference, allow_stub_bypass=args.allow_stub_bypass,
                            allow_drops=args.allow_drops,
                            allow_missing_words=args.allow_missing_words)
    if reference is None:
        verdict["warnings"].append(
            "inventory_only: no reference supplied -- verdict covers capture completeness only")
    text = json.dumps(verdict, indent=2, sort_keys=True)
    try:
        if args.out:
            with open(args.out, "w", encoding="utf-8") as handle:
                handle.write(text + "\n")
        else:
            print(text)
    except OSError as exc:
        print(f"inventory_gate: {exc}", file=sys.stderr)
        return 2
    print(f"inventory_gate: {verdict['gate']} "
          f"(submits={tap['totals']['submits']} draws={tap['totals']['draws']} "
          f"dispatches={tap['totals']['dispatches']} barriers={tap['totals']['barriers']} "
          f"stub_hits={tap['stub_hits']})", file=sys.stderr)
    for failure in verdict["failures"]:
        print(f"inventory_gate: FAIL: {failure}", file=sys.stderr)
    return 0 if verdict["gate"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
