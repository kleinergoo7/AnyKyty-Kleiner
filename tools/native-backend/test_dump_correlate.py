#!/usr/bin/env python3
"""Synthetic tests for dump_correlate.py (stdlib only).

Run: python3 tools/native-backend/test_dump_correlate.py
  or python3 -m pytest tools/native-backend/test_dump_correlate.py
  or python3 -m unittest discover -s tools/native-backend -p 'test_dump_correlate.py'

All fixtures are synthetic filenames/JSONL built in memory (or a temp
dir for the CLI test); no dump segment file is ever created or read.
"""
import json
import os
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dump_correlate import (SegmentIndex, correlate, load_inventory,  # noqa: E402
                            parse_segment_filename)


def pkt(opcode, body):
    total = len(body) + 1
    return [(3 << 30) | ((total - 2) << 16) | (opcode << 8), *body]


def words_hex(words):
    return " ".join("%08x" % w for w in words)


# Synthetic dump index: executable (2 contiguous segments, like the real
# 0x400000..0xEBC8000 span), libSceAgc.sprx, a duplicate capture of the
# first executable range, an __aux_ lookalike, and one bad name.
NAMES = [
    "0000_000000400000-000008000000_p5_executable.bin",
    "0001_000008000000-00000EBC8000_p3_executable.bin",
    "0278_0008005A0000-0008005B0000_p5_libSceAgc.sprx.bin",
    "9000_000000400000-000008000000_p5_executable.bin",   # duplicate VA range
    "9001_000010000000-000010001000_p3__aux_.bin",
    "not-a-segment.bin",
]
EXE_PC = 0x401234          # inside executable segment 0 (and its duplicate)
AGC_PC = 0x8005A0100        # inside libSceAgc.sprx (0x8005A0000-0x8005B0000)
HOST_PC = 0x7F0000000000    # host-shim-shaped PC: in no dump segment


def index():
    return SegmentIndex(NAMES)


def one(records, inv=(), **kw):
    out, summary = correlate(records, index(), inv, **kw)
    assert len(out) == 1
    return out[0], summary


class TestSegmentParsing(unittest.TestCase):
    def test_parse_executable_and_sprx_and_aux(self):
        seg = parse_segment_filename(NAMES[0])
        self.assertEqual((seg["start"], seg["end"], seg["module"]),
                         (0x400000, 0x8000000, "executable"))
        seg = parse_segment_filename(NAMES[2])
        self.assertEqual(seg["module"], "libSceAgc.sprx")  # dots survive
        seg = parse_segment_filename(NAMES[4])
        self.assertEqual(seg["module"], "_aux_")  # one '_' is the separator
        self.assertIsNone(parse_segment_filename("not-a-segment.bin"))
        self.assertIsNone(parse_segment_filename("0000_2-1_p5_executable.bin"))

    def test_lookup_duplicates_and_malformed_count(self):
        idx = index()
        self.assertEqual(idx.malformed, 1)
        hits = idx.lookup(EXE_PC)
        self.assertEqual({s["idx"] for s in hits}, {0, 9000})
        self.assertEqual(idx.classify(AGC_PC)[0], "libSceAgc")
        self.assertEqual(idx.classify(0xDEAD0000)[0], "unmapped")
        self.assertEqual(idx.lookup(None), [])


class TestCallerJoin(unittest.TestCase):
    def test_caller_in_executable_with_duplicate_range(self):
        rec, summary = one([{"serial": 1, "queue": 0, "addr": 0x1000000000,
                             "dw": 4, "caller_pc": EXE_PC}])
        self.assertTrue(rec["caller"]["in_executable"])
        self.assertEqual(rec["caller"]["class"], "executable")
        self.assertEqual(rec["caller"]["pc"], hex(EXE_PC))
        self.assertIn("caller_in_executable", rec["join_status"])
        self.assertIn("duplicate_dump_range", rec["join_status"])
        self.assertEqual(len(rec["caller"]["segments"]), 2)
        self.assertTrue(all(s["offset"] is not None for s in rec["caller"]["segments"]))
        self.assertEqual(summary["caller_classes"], {"executable": 1})

    def test_caller_in_libSceAgc_is_not_executable(self):
        rec, _ = one([{"serial": 1, "queue": 0, "addr": 0x1000, "dw": 1,
                       "caller_pc": AGC_PC}])
        self.assertEqual(rec["caller"]["class"], "libSceAgc")
        self.assertFalse(rec["caller"]["in_executable"])
        self.assertIn("caller_in_libSceAgc", rec["join_status"])

    def test_host_pc_falls_back_to_dump_resident_stack_frame(self):
        # The known WIP failure mode: T0 return address is a host-shim PC.
        rec, _ = one([{"serial": 1, "queue": 0, "addr": 0x1000, "dw": 1,
                       "caller_pc": HOST_PC,
                       "caller_stack": [HOST_PC, HOST_PC + 16, EXE_PC]}])
        self.assertEqual(rec["caller"]["pc"], hex(EXE_PC))
        self.assertEqual(rec["caller"]["source"], "caller_stack[2]")
        self.assertIn("caller_from_stack", rec["join_status"])
        self.assertTrue(rec["caller"]["in_executable"])

    def test_unmapped_and_missing_callers_are_flagged(self):
        out, summary = correlate([
            {"serial": 1, "queue": 0, "addr": 1, "dw": 1, "caller_pc": 0xDEAD0000},
            {"serial": 2, "queue": 0, "addr": 1, "dw": 1},
        ], index())
        self.assertIn("caller_unmapped", out[0]["join_status"])
        self.assertIn("caller_missing", out[1]["join_status"])
        self.assertEqual(summary["caller_classes"], {"unmapped": 1, "missing": 1})

    def test_hex_string_fields_and_duplicate_serial(self):
        out, _ = correlate([
            {"serial": "0x9", "queue": 0, "addr": "0x1000", "dw": 1, "caller_pc": hex(EXE_PC)},
            {"serial": 9, "queue": 0, "addr": "0x1000", "dw": 1, "caller_pc": hex(EXE_PC)},
        ], index())
        self.assertEqual(out[0]["serial"], 9)
        self.assertEqual(out[0]["addr"], "0x1000")
        self.assertIn("duplicate_tap_serial", out[1]["join_status"])


class TestInventoryJoinAndSignature(unittest.TestCase):
    def test_join_by_serial_and_explicit_signature_wins(self):
        inv = [{"serial": 7, "counts": {"draws": 3, "dispatches": 1},
                "buckets": {}, "ops": [{"kind": "Draw"}], "pass_signature": "sig-abc"}]
        rec, _ = one([{"serial": 7, "queue": 0, "addr": 1, "dw": 9,
                       "caller_pc": EXE_PC}], inv)
        self.assertEqual(rec["pass_signature"], "sig-abc")
        self.assertEqual(rec["pass_signature_source"], "inventory.pass_signature")
        self.assertEqual(rec["inventory"]["counts"]["draws"], 3)
        self.assertIn("inventory_joined", rec["join_status"])

    def test_shadow_hash_and_derived_signature_precedence(self):
        rec, _ = one([{"serial": 1, "queue": 0, "addr": 1, "dw": 1,
                       "caller_pc": EXE_PC, "shadow_hash": 0x1234}])
        self.assertEqual(rec["pass_signature"], "shadow:4660")
        inv = [{"serial": 2, "counts": {"draws": 1}, "buckets": {},
                "ops": [{"kind": "Draw"}]}]
        rec, _ = one([{"serial": 2, "queue": 0, "addr": 1, "dw": 1,
                       "caller_pc": EXE_PC}], inv)
        self.assertTrue(rec["pass_signature"].startswith("derived-sha256:"))
        rec, _ = one([{"serial": 3, "queue": 0, "addr": 1, "dw": 1,
                       "caller_pc": EXE_PC}])
        self.assertIsNone(rec["pass_signature"])
        self.assertIn("pass_signature_unavailable", rec["join_status"])

    def test_positional_join_is_flagged_weak(self):
        inv = [{"counts": {"draws": 2}, "buckets": {}, "ops": []}]  # no serial
        rec, summary = one([{"serial": 5, "queue": 0, "addr": 1, "dw": 1,
                             "caller_pc": EXE_PC}], inv)
        self.assertIn("inventory_joined_positional_weak", rec["join_status"])
        self.assertEqual(rec["inventory"]["counts"], {"draws": 2})
        self.assertEqual(summary["inventory_positional_unjoined"], 0)

    def test_tap_words_walked_by_sibling_inventory(self):
        words = pkt(0x2D, [100, 2]) + pkt(0x15, [8, 4, 2, 0x41])  # draw_auto+dispatch
        rec, _ = one([{"serial": 1, "queue": 0, "addr": 1, "dw": len(words),
                       "caller_pc": EXE_PC, "words": words_hex(words)}])
        self.assertIn("inventory_from_tap_words", rec["join_status"])
        self.assertEqual(rec["inventory"]["counts"].get("draws"), 1)
        self.assertEqual(rec["inventory"]["counts"].get("dispatches"), 1)
        def keys(obj):
            if isinstance(obj, dict):
                for k, v in obj.items():
                    yield k
                    yield from keys(v)
            elif isinstance(obj, list):
                for v in obj:
                    yield from keys(v)
        self.assertNotIn("words", set(keys(rec)))  # guest bytes never echoed

    def test_load_inventory_forms(self):
        with tempfile.TemporaryDirectory() as td:
            for name, text, expect in [
                ("a.jsonl", '{"serial":1,"counts":{"draws":1}}\n', 1),
                ("b.json", '{"records":[{"serial":1},{"serial":2}]}', 2),
                ("c.json", '{"counts":{"draws":1},"ops":[]}', 1),
            ]:
                path = os.path.join(td, name)
                with open(path, "w") as fh:
                    fh.write(text)
                records, malformed = load_inventory(path)
                self.assertEqual(len(records), expect, name)
                self.assertEqual(malformed, 0, name)


class TestCandidatesAndExtensions(unittest.TestCase):
    def test_repeated_signature_caller_group_is_candidate_only(self):
        taps = [{"serial": n, "queue": 0, "addr": 1, "dw": 1,
                 "caller_pc": EXE_PC, "pass_signature": "sig-x",
                 "frame": 40 + n} for n in (1, 2)]
        taps.append({"serial": 3, "queue": 0, "addr": 1, "dw": 1,
                     "caller_pc": EXE_PC, "pass_signature": "sig-y"})
        out, summary = correlate(taps, index())
        cands = summary["candidate_repeated_groups"]
        self.assertEqual(len(cands), 1)
        self.assertEqual(cands[0]["count"], 2)
        self.assertEqual(cands[0]["evidence"], "repeated_in_single_input_only")
        self.assertEqual(len(out), 3)

    def test_breadcrumbs_and_frame_index_join(self):
        bc = [{"tap_serial": 4, "submission": 991, "tick": 55, "kind": "Draw"}]
        fr = [{"frame": 12, "m2_dir": "private/capture-12"}]
        rec, _ = one([{"serial": 4, "queue": 0, "addr": 1, "dw": 1,
                       "caller_pc": EXE_PC, "frame": 12}], (),
                     breadcrumbs=bc, frame_index=fr)
        self.assertEqual(rec["breadcrumbs"]["submission"], 991)
        self.assertEqual(rec["frame_index"]["m2_dir"], "private/capture-12")
        self.assertEqual(rec["m2_frame"], 12)

    def test_drop_counters_summed_or_reported_absent(self):
        _, summary = one([{"serial": 1, "queue": 0, "addr": 1, "dw": 1,
                           "caller_pc": EXE_PC,
                           "drops": {"queue_full": 2, "truncated_words": 1}}])
        self.assertEqual(summary["drop_counters_observed"],
                         {"queue_full": 2, "truncated_words": 1})
        _, summary = one([{"serial": 1, "queue": 0, "addr": 1, "dw": 1,
                           "caller_pc": EXE_PC}])
        self.assertIn("note", summary["drop_counters_observed"])


class TestCli(unittest.TestCase):
    def test_end_to_end_cli_with_malformed_line_counted(self):
        with tempfile.TemporaryDirectory() as td:
            dumpdir = os.path.join(td, "dump")
            os.mkdir(dumpdir)
            for name in NAMES:
                open(os.path.join(dumpdir, name), "wb").close()
            tap = os.path.join(td, "tap.jsonl")
            with open(tap, "w") as fh:
                fh.write(json.dumps({"serial": 1, "queue": 0, "addr": 4096,
                                     "dw": 2, "caller_pc": EXE_PC,
                                     "pass_signature": "sig-cli"}) + "\n")
                fh.write("{not json\n")  # malformed: counted, not fatal
            inv = os.path.join(td, "inv.json")
            with open(inv, "w") as fh:
                json.dump({"records": [{"serial": 1, "counts": {"draws": 1},
                                        "buckets": {}, "ops": [{"kind": "Draw"}]}]}, fh)
            out_path = os.path.join(td, "out.jsonl")
            sum_path = os.path.join(td, "summary.json")
            script = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                  "dump_correlate.py")
            proc = subprocess.run(
                [sys.executable, script, "--tap", tap, "--dump-dir", dumpdir,
                 "--inventory", inv, "--out", out_path,
                 "--summary-out", sum_path],
                capture_output=True, text=True, timeout=60)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            with open(out_path) as fh:
                records = [json.loads(l) for l in fh if l.strip()]
            self.assertEqual(len(records), 1)
            self.assertEqual(records[0]["pass_signature"], "sig-cli")
            self.assertTrue(records[0]["caller"]["in_executable"])
            with open(sum_path) as fh:
                summary = json.load(fh)
            self.assertEqual(summary["malformed_lines"]["tap"], 1)
            self.assertEqual(summary["total_submits"], 1)

    def test_cli_missing_input_is_exit_2(self):
        script = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                              "dump_correlate.py")
        proc = subprocess.run([sys.executable, script, "--tap", "/nonexistent/x.jsonl",
                               "--dump-dir", "/nonexistent"],
                              capture_output=True, text=True, timeout=60)
        self.assertEqual(proc.returncode, 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
