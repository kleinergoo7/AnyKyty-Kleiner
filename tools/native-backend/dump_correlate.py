#!/usr/bin/env python3
"""Offline dump/tap correlator prototype (Workstream K5).

Design: docs/dev/experimental/DUMP_CAPTURE_DESIGN.md (spec:
DUMP_CAPTURE_PLAN.md). Read-only and offline: it never copies, opens for
writing, or executes dump segment files; the dump is indexed from segment
*filenames* only (`<idx>_<VA-start>-<VA-end>_p<prot>_<module>.bin`), so
indexing is O(names) with bounded memory regardless of dump size.

Inputs
------
(a) T0 tap JSONL -- one record per submit. Accepted schemas:
    * current WIP tap (KytyShim EntryGpu.cpp TapSubmit):
      {"serial":N,"queue":N,"addr":N,"dw":N,"caller_pc":N[,"words":".."]}
    * AGC_TAP_DESIGN sec.3 schema: adds group/frame/pass_signature/
      shadow_hash/ops/buckets. Integers may be decimal JSON numbers or
      "0x.." strings.
    Optional extension fields understood here: caller_stack (bounded PC
    list, first dump-resident frame wins -- see design sec.3 on why the
    raw T0 return address is a host-shim PC), caller_pc_source, frame /
    m2_frame, m2_submit_ordinal, breadcrumbs / breadcrumb_submission.
(b) Dump segment index: --dump-dir DIR (listdir only) or --segment-list
    FILE (one filename per line, e.g. `ls` output kept elsewhere; the
    dump itself is never copied to produce it).
(c) Optional PM4 inventory from agc_pass_inventory.py: JSONL, a single
    inventory object, or {"records":[...]}. Joined by tap serial when
    present; positional join (flagged weak) otherwise. If a tap record
    carries `words` and no inventory record joins it, the sibling
    agc_pass_inventory.inventory() walker is reused when importable --
    the same counting rules, never a reimplementation here.

Optional extension inputs (design sec.4): --breadcrumbs JSONL joined by
serial/tap_serial; --frame-index JSONL joined by frame/m2_frame.

Output: one JSON object per submit (JSONL) plus a summary object
(--summary-out FILE, else stderr). Output contains only addresses,
counts and hashes -- never guest bytes (tap `words` stay in the private
input; only derived op kinds/counts are emitted).

Join status flags are explicit and never silent, e.g.
caller_in_executable, caller_in_libSceAgc, caller_in_other_dump_segment,
caller_unmapped, caller_missing, caller_from_stack, inventory_joined,
inventory_joined_positional_weak, inventory_missing, duplicate_tap_serial,
duplicate_dump_range, pass_signature_unavailable.

Exit codes: 0 ok; 2 usage/input errors (missing/unreadable inputs).
Malformed input *lines* are counted in the summary, not fatal.
Stdlib only.
"""
import argparse
import bisect
import hashlib
import json
import os
import re
import sys
from collections import Counter, defaultdict

SEGMENT_RE = re.compile(
    r"^(?P<idx>\d+)_(?P<start>[0-9A-Fa-f]+)-(?P<end>[0-9A-Fa-f]+)"
    r"_p(?P<prot>\d+)_(?P<module>.+)\.bin$"
)
EXECUTABLE_MODULE = "executable"
LIBAGC_PREFIX = "libSceAgc"


def hx(value):
    return None if value is None else hex(int(value))


def parse_int(value):
    """Accept int, decimal string, or 0x-prefixed string; else None."""
    if value is None or isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value
    if isinstance(value, float) and value.is_integer():
        return int(value)
    if isinstance(value, str):
        text = value.strip()
        if not text:
            return None
        try:
            return int(text, 16) if text.lower().startswith("0x") else int(text, 10)
        except ValueError:
            return None
    return None


def parse_segment_filename(name):
    """'<idx>_<VA-start>-<VA-end>_p<prot>_<module>.bin' -> dict or None."""
    match = SEGMENT_RE.match(os.path.basename(name))
    if not match:
        return None
    start, end = int(match["start"], 16), int(match["end"], 16)
    if end <= start:
        return None
    return {
        "idx": int(match["idx"]),
        "start": start,
        "end": end,
        "prot": int(match["prot"]),
        "module": match["module"],
        "file": os.path.basename(name),
    }


class SegmentIndex:
    """Filename-parsed VA map: disjoint union components -> member segments.

    Overlapping/duplicate captures of the same VA range (the dump has
    thousands) all stay listed as members; lookup filters members that
    actually contain the PC. No segment file is ever opened.
    """

    def __init__(self, names, executable_modules=(EXECUTABLE_MODULE,)):
        self.executable_modules = tuple(executable_modules)
        self.malformed = 0
        segments = []
        for name in names:
            seg = parse_segment_filename(name)
            if seg is None:
                self.malformed += 1
            else:
                segments.append(seg)
        self.segments = sorted(segments, key=lambda s: (s["start"], s["end"]))
        self._components = []  # (start, end, [member,...]) disjoint, sorted
        for seg in self.segments:
            if self._components and seg["start"] < self._components[-1][1]:
                start, end, members = self._components[-1]
                members.append(seg)
                self._components[-1] = (start, max(end, seg["end"]), members)
            elif self._components and seg["start"] == self._components[-1][1]:
                start, end, members = self._components[-1]
                members.append(seg)
                self._components[-1] = (start, seg["end"], members)
            else:
                self._components.append((seg["start"], seg["end"], [seg]))
        self._starts = [c[0] for c in self._components]

    @classmethod
    def from_dir(cls, directory, **kw):
        return cls(sorted(os.listdir(directory)), **kw)

    @classmethod
    def from_list_file(cls, path, **kw):
        with open(path, encoding="utf-8", errors="replace") as handle:
            return cls([line.strip() for line in handle if line.strip()], **kw)

    def lookup(self, pc):
        """All segments containing pc (possibly several: duplicate ranges)."""
        if pc is None:
            return []
        pos = bisect.bisect_right(self._starts, pc) - 1
        if pos < 0:
            return []
        _, end, members = self._components[pos]
        if pc >= end:
            return []
        return [s for s in members if s["start"] <= pc < s["end"]]

    def is_executable(self, seg):
        return seg["module"] in self.executable_modules

    def classify(self, pc):
        """-> (class, segments) with class in executable/libSceAgc/other/unmapped."""
        segs = self.lookup(pc)
        if not segs:
            return "unmapped", segs
        if any(self.is_executable(s) for s in segs):
            return "executable", segs
        if any(s["module"].startswith(LIBAGC_PREFIX) for s in segs):
            return "libSceAgc", segs
        return "other_dump_segment", segs


def _valid_words(value):
    """Tap `words`: WIP space-separated hex string, or a list of ints."""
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


def _walker_inventory(words, queue):
    """Reuse sibling agc_pass_inventory.inventory() when importable."""
    try:
        here = os.path.dirname(os.path.abspath(__file__))
        if here not in sys.path:
            sys.path.insert(0, here)
        from agc_pass_inventory import inventory  # noqa: PLC0415
    except Exception:
        return None
    try:
        return inventory(words, queue=queue or 0)
    except Exception:
        return None


def derive_pass_signature(queue, inv):
    """Offline grouping signature when none was stamped at capture time.

    sha256 over queue + counts + op-kind sequence + marker kinds. This is
    a correlator-side grouping key only; the runtime pass signature
    (AGC_TAP_DESIGN sec.3: marker stack + CB/DB shadow hash + op kinds,
    FNV-1a via FrameContentHash) always takes precedence when present.
    """
    if inv is None:
        return None
    ops = inv.get("ops") or []
    markers = [o.get("marker") for o in ops if o.get("kind") == "Marker"]
    canon = json.dumps({
        "queue": queue,
        "counts": inv.get("counts") or {},
        "op_kinds": [o.get("kind") for o in ops],
        "markers": markers,
    }, sort_keys=True, separators=(",", ":"))
    return "derived-sha256:" + hashlib.sha256(canon.encode()).hexdigest()[:16]


def load_jsonl(path):
    """-> (records, malformed_count). Blank lines skipped."""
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


def load_inventory(path):
    """PM4 inventory in JSONL, single-object, or {"records":[...]} form."""
    with open(path, encoding="utf-8", errors="replace") as handle:
        text = handle.read()
    try:
        obj = json.loads(text)
        if isinstance(obj, dict):
            if isinstance(obj.get("records"), list):
                return [r for r in obj["records"] if isinstance(r, dict)], 0
            return [obj], 0
        if isinstance(obj, list):
            return [r for r in obj if isinstance(r, dict)], 0
        return [], 1
    except ValueError:
        return load_jsonl(path)


def _join_key(record, names):
    for name in names:
        if record.get(name) is not None:
            return parse_int(record.get(name))
    return None


def correlate(tap_records, index, inventory_records=(), breadcrumbs=(), frame_index=()):
    """Join tap records to dump segments and inventory; -> (records, summary)."""
    inv_by_serial, inv_positional = {}, []
    for rec in inventory_records or ():
        serial = _join_key(rec, ("serial", "tap_serial"))
        if serial is not None:
            inv_by_serial.setdefault(serial, rec)
        else:
            inv_positional.append(rec)
    bc_by_serial = {}
    for rec in breadcrumbs or ():
        serial = _join_key(rec, ("tap_serial", "serial"))
        if serial is not None:
            bc_by_serial.setdefault(serial, rec)
    frame_by_id = {}
    for rec in frame_index or ():
        frame = _join_key(rec, ("frame", "m2_frame"))
        if frame is not None:
            frame_by_id.setdefault(frame, rec)

    out, seen_serials = [], Counter()
    positional_used = 0
    for pos, raw in enumerate(tap_records):
        serial = _join_key(raw, ("serial", "tap_serial"))
        flags = []
        if serial is None:
            flags.append("serial_missing")
        elif serial in seen_serials:
            flags.append("duplicate_tap_serial")
        if serial is not None:
            seen_serials[serial] += 1
        queue = parse_int(raw.get("queue"))
        addr = parse_int(raw.get("addr") if raw.get("addr") is not None else raw.get("address"))
        dw = parse_int(raw.get("dw") if raw.get("dw") is not None else raw.get("dw_num"))
        caller_pc = parse_int(raw.get("caller_pc"))
        caller_source = raw.get("caller_pc_source") or "tap.caller_pc"
        stack = raw.get("caller_stack") or raw.get("stack") or []
        stack_pcs = [parse_int(p) for p in stack] if isinstance(stack, list) else []
        stack_pcs = [p for p in stack_pcs if p is not None]

        # Caller resolution: preferred PC first; if it does not land in any
        # dump segment (the known failure mode of a host-shim return
        # address), fall back to the first dump-resident stack frame.
        cls, segs = index.classify(caller_pc) if caller_pc is not None else ("missing", [])
        guest_pc, guest_source = caller_pc, caller_source
        if cls in ("unmapped", "missing"):
            for depth, pc in enumerate(stack_pcs):
                scls, ssegs = index.classify(pc)
                if scls != "unmapped":
                    guest_pc, guest_source, cls, segs = pc, f"caller_stack[{depth}]", scls, ssegs
                    flags.append("caller_from_stack")
                    break

        def seg_view(seg):
            return {"idx": seg["idx"], "start": hx(seg["start"]), "end": hx(seg["end"]),
                    "prot": seg["prot"], "module": seg["module"], "file": seg["file"],
                    "offset": hx(guest_pc - seg["start"]) if guest_pc is not None else None}

        caller = {
            "pc": hx(guest_pc),
            "reported_pc": hx(caller_pc),
            "source": guest_source,
            "class": cls,
            "in_executable": cls == "executable",
            "segments": [seg_view(s) for s in segs],
            "modules": sorted({s["module"] for s in segs}),
        }
        if cls == "executable":
            flags.append("caller_in_executable")
        elif cls == "libSceAgc":
            flags.append("caller_in_libSceAgc")
        elif cls == "other_dump_segment":
            flags.append("caller_in_other_dump_segment")
        elif cls == "missing":
            flags.append("caller_missing")
        else:
            flags.append("caller_unmapped")
        if len(segs) > 1:
            flags.append("duplicate_dump_range")

        # Inventory join: by serial, then positional (flagged), then
        # walker over in-record words.
        inv, inv_status = None, "inventory_missing"
        if serial is not None and serial in inv_by_serial:
            inv, inv_status = inv_by_serial[serial], "inventory_joined"
        elif positional_used < len(inv_positional):
            inv = inv_positional[positional_used]
            positional_used += 1
            inv_status = "inventory_joined_positional_weak"
        elif raw.get("words") is not None:
            words = _valid_words(raw.get("words"))
            walked = _walker_inventory(words, queue) if words is not None else None
            if walked is not None:
                inv, inv_status = walked, "inventory_from_tap_words"
            else:
                flags.append("tap_words_unparseable_or_walker_unavailable")
        flags.append(inv_status)

        signature, sig_source = None, None
        if raw.get("pass_signature"):
            signature, sig_source = str(raw["pass_signature"]), "tap.pass_signature"
        elif (inv or {}).get("pass_signature"):
            signature, sig_source = str(inv["pass_signature"]), "inventory.pass_signature"
        elif raw.get("shadow_hash") is not None:
            signature, sig_source = f"shadow:{raw['shadow_hash']}", "tap.shadow_hash"
        elif (inv or {}).get("shadow_hash") is not None:
            signature, sig_source = f"shadow:{inv['shadow_hash']}", "inventory.shadow_hash"
        elif inv is not None:
            signature = derive_pass_signature(queue, inv)
            sig_source = "derived" if signature else None
        if signature is None:
            flags.append("pass_signature_unavailable")

        frame = _join_key(raw, ("frame", "m2_frame"))
        if frame is None and inv is not None:
            frame = _join_key(inv, ("frame", "m2_frame"))
        bc = None
        if serial is not None and serial in bc_by_serial:
            bc = bc_by_serial[serial]
        elif isinstance(raw.get("breadcrumbs"), (dict, list)):
            bc = raw["breadcrumbs"]
        frame_rec = frame_by_id.get(frame) if frame is not None else None

        inv_view = None
        if inv is not None:
            inv_view = {
                "counts": inv.get("counts") or {},
                "buckets": inv.get("buckets") or {},
                "op_kinds": [o.get("kind") for o in (inv.get("ops") or [])
                             if isinstance(o, dict)],
                "join": inv_status,
            }
        record = {
            "serial": serial,
            "tap_serial": serial,
            "queue": queue,
            "addr": hx(addr),
            "dw": dw,
            "group": parse_int(raw.get("group")),
            "frame": frame,
            "m2_frame": frame,
            "m2_submit_ordinal": parse_int(raw.get("m2_submit_ordinal")),
            "caller": caller,
            "pass_signature": signature,
            "pass_signature_source": sig_source,
            "shadow_hash": raw.get("shadow_hash", (inv or {}).get("shadow_hash")),
            "inventory": inv_view,
            "breadcrumbs": bc,
            "frame_index": frame_rec,
            "join_status": flags,
            "_pos": pos,
        }
        out.append(record)

    # Repeated (pass_signature, guest caller PC) groups inside this one
    # input: candidate evidence only. Promotion additionally needs >=2
    # independent runs + replay equivalence (INTERCEPTION_MAP sec.2);
    # nothing here is labelled proven.
    groups = defaultdict(list)
    for rec in out:
        if rec["pass_signature"] and rec["caller"]["in_executable"]:
            groups[(rec["pass_signature"], rec["caller"]["pc"])].append(rec)
    candidates = []
    for (sig, pc), members in sorted(groups.items()):
        if len(members) >= 2:
            candidates.append({
                "pass_signature": sig,
                "caller_pc": pc,
                "count": len(members),
                "serials": [m["serial"] for m in members],
                "frames": [m["frame"] for m in members],
                "evidence": "repeated_in_single_input_only",
            })
    sig_callers = defaultdict(set)
    for rec in out:
        if rec["pass_signature"] and rec["caller"]["pc"]:
            sig_callers[rec["pass_signature"]].add(rec["caller"]["pc"])

    flag_counts = Counter()
    for rec in out:
        flag_counts.update(rec["join_status"])
    summary = {
        "total_submits": len(out),
        "caller_classes": dict(Counter(r["caller"]["class"] for r in out)),
        "join_status_counts": dict(flag_counts),
        "distinct_pass_signatures": len(sig_callers),
        "pass_signatures_with_multiple_callers": {
            sig: sorted(pcs) for sig, pcs in sorted(sig_callers.items()) if len(pcs) > 1
        },
        "candidate_repeated_groups": candidates,
        "inventory_records": len(list(inventory_records or ())),
        "inventory_positional_unjoined": len(inv_positional) - positional_used,
        "dump_segments": len(index.segments),
        "dump_segment_names_malformed": index.malformed,
        "drop_counters_observed": _drop_totals(tap_records),
    }
    for rec in out:
        del rec["_pos"]
    return out, summary


def _drop_totals(tap_records):
    """Sum any per-record `drops` counters; absence is reported, not hidden."""
    totals = Counter()
    present = False
    for raw in tap_records:
        drops = raw.get("drops")
        if isinstance(drops, dict):
            present = True
            for key, val in drops.items():
                parsed = parse_int(val)
                if parsed is not None:
                    totals[key] += parsed
    return dict(totals) if present else {"note": "no per-record drop counters in tap input"}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--tap", required=True, help="T0 tap JSONL")
    dump = parser.add_mutually_exclusive_group(required=True)
    dump.add_argument("--dump-dir", help="dump dir (filenames only; never read/copied)")
    dump.add_argument("--segment-list", help="file with one segment filename per line")
    parser.add_argument("--inventory", help="optional agc_pass_inventory.py output")
    parser.add_argument("--breadcrumbs", help="optional breadcrumbs JSONL (extension)")
    parser.add_argument("--frame-index", help="optional M2 frame index JSONL (extension)")
    parser.add_argument("--executable-module", action="append",
                        help="module name treated as the guest executable (repeatable)")
    parser.add_argument("--out", help="output JSONL path (default stdout)")
    parser.add_argument("--summary-out", help="summary JSON path (default stderr)")
    args = parser.parse_args(argv)

    try:
        tap_records, tap_malformed = load_jsonl(args.tap)
        if args.dump_dir:
            index = SegmentIndex.from_dir(args.dump_dir,
                                          executable_modules=args.executable_module or (EXECUTABLE_MODULE,))
        else:
            index = SegmentIndex.from_list_file(args.segment_list,
                                                executable_modules=args.executable_module or (EXECUTABLE_MODULE,))
        inventory_records, inv_malformed = ([], 0)
        if args.inventory:
            inventory_records, inv_malformed = load_inventory(args.inventory)
        breadcrumbs, bc_malformed = load_jsonl(args.breadcrumbs) if args.breadcrumbs else ([], 0)
        frame_index, fr_malformed = load_jsonl(args.frame_index) if args.frame_index else ([], 0)
    except (OSError, ValueError) as exc:
        print(f"dump_correlate: {exc}", file=sys.stderr)
        return 2

    records, summary = correlate(tap_records, index, inventory_records,
                                  breadcrumbs, frame_index)
    summary["malformed_lines"] = {
        "tap": tap_malformed, "inventory": inv_malformed,
        "breadcrumbs": bc_malformed, "frame_index": fr_malformed,
    }
    try:
        out_handle = open(args.out, "w", encoding="utf-8") if args.out else sys.stdout
        try:
            for rec in records:
                out_handle.write(json.dumps(rec, sort_keys=True) + "\n")
        finally:
            if args.out:
                out_handle.close()
        summary_text = json.dumps(summary, indent=2, sort_keys=True)
        if args.summary_out:
            with open(args.summary_out, "w", encoding="utf-8") as handle:
                handle.write(summary_text + "\n")
        else:
            print(summary_text, file=sys.stderr)
    except OSError as exc:
        print(f"dump_correlate: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
