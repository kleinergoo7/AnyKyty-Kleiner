#!/usr/bin/env python3
"""Synthetic tests for inventory_gate.py (stdlib only).

Plain: python3 test_inventory_gate.py   (or pytest).
No guest/game data: all streams are hand-built dwords.
"""
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import inventory_gate as gate  # noqa: E402


def pkt(opcode, body, count=None):
    total = len(body) + 1 if count is None else count + 1
    return [(3 << 30) | ((total - 2) << 16) | (opcode << 8), *body]


def words_hex(words):
    return " ".join(f"{w:08x}" for w in words)


def run_gate(tap_records, reference=None, log_text=None, extra_args=()):
    with tempfile.TemporaryDirectory() as tmp:
        tap_path = os.path.join(tmp, "tap.jsonl")
        with open(tap_path, "w") as fh:
            for rec in tap_records:
                fh.write(rec if isinstance(rec, str) else json.dumps(rec))
                fh.write("\n")
        argv = ["--tap", tap_path, "--out", os.path.join(tmp, "verdict.json"), *extra_args]
        out_path = argv[argv.index("--out") + 1]
        if log_text is not None:
            log_path = os.path.join(tmp, "game.log")
            with open(log_path, "w") as fh:
                fh.write(log_text)
            argv += ["--reference-log", log_path]
        elif reference is not None:
            ref_path = os.path.join(tmp, "ref.json")
            with open(ref_path, "w") as fh:
                json.dump(reference, fh)
            argv += ["--reference-json", ref_path]
        rc = gate.main(argv)
        with open(out_path) as fh:
            verdict = json.load(fh)
        return rc, verdict


def basic_stream():
    return (pkt(0x2D, [100, 2])                      # DRAW_INDEX_AUTO
            + pkt(0x15, [8, 4, 2, 0x41])             # DISPATCH_DIRECT
            + pkt(0x43, [0, 0, 0]))                  # SURFACE_SYNC barrier


def basic_record(serial=1, queue=0):
    words = basic_stream()
    return {"serial": serial, "queue": queue, "addr": 4096, "dw": len(words),
            "caller_pc": 0, "words": words_hex(words), "flip_join": [], "group": 0}


def test_exact_pass():
    ref = {"submissions": 1, "draws": 1, "dispatches": 1,
           "ends": {"rewind": 0, "unreadable": 0, "malformed": 0, "budget": 0, "error": 0}}
    rc, v = run_gate([basic_record()], reference=ref)
    assert rc == 0 and v["gate"] == "PASS", v
    assert v["tap"]["per_queue"]["0"]["barriers"] == {"SurfaceSync": 1}, v["tap"]
    assert all(c["unexplained"] == 0 for c in v["comparisons"]), v["comparisons"]


def test_eop_split_submits_pass_and_unjoined_fail():
    # draw, RELEASE_MEM (8 dw, token packet), draw; split point end = after release.
    release = pkt(0x49, [0, 0, 0, 0, 0, 0, 0, 0x04000001])
    words = pkt(0x2D, [3, 0]) + release + pkt(0x2D, [3, 0])
    joined = {"serial": 1, "queue": 0, "addr": 8192, "dw": len(words),
              "words": words_hex(words),
              "flip_join": [{"token": 0x04000001, "offset_dw": 3 + len(release),
                             "handle": 7, "index": 2, "mode": 1, "argument": 0}]}
    # 1 tap submit -> 2 nonempty guest segments + 1 synthesized flip packet = 3 scan submits
    ref = {"submissions": 3, "draws": 2, "dispatches": 0, "ends": {}}
    rc, v = run_gate([joined], reference=ref)
    assert rc == 0 and v["gate"] == "PASS", v
    assert v["tap"]["flip"]["eop_splits"] == 1 and v["tap"]["flip"]["expected_scan_submits_delta"] == 2
    unjoined = dict(joined)
    del unjoined["flip_join"]
    rc, v = run_gate([unjoined], reference=ref)
    assert rc == 1 and v["gate"] == "FAIL", v
    assert any("submissions_scan" in f for f in v["failures"]), v["failures"]


def test_indirect_contents_bucket_and_unexplained_fail():
    words = pkt(0x2D, [3, 0]) + pkt(0x3F, [0x2000, 0, 16])   # draw + INDIRECT_BUFFER
    rec = {"serial": 1, "queue": 0, "addr": 4096, "dw": len(words),
           "words": words_hex(words), "flip_join": []}
    # scan recurses the indirect buffer and finds 2 more draws the tap cannot see
    rc, v = run_gate([rec], reference={"submissions": 1, "draws": 3, "dispatches": 0, "ends": {}})
    assert rc == 0 and v["gate"] == "PASS", v
    draw_cmp = [c for c in v["comparisons"] if c["metric"] == "draws"][0]
    assert draw_cmp["assignments"][0]["bucket"] == "indirect_buffer_contents", draw_cmp
    # same +2 with no indirect evidence: unexplained
    plain = basic_record()
    rc, v = run_gate([plain], reference={"submissions": 1, "draws": 3, "dispatches": 1, "ends": {}})
    assert rc == 1 and any("draws" in f for f in v["failures"]), v


def test_scan_unreadable_truncation_bucket():
    words = pkt(0x2D, [3, 0]) + pkt(0x2D, [3, 0]) + pkt(0x2D, [3, 0])
    rec = {"serial": 1, "queue": 0, "addr": 4096, "dw": len(words),
           "words": words_hex(words), "flip_join": []}
    ref = {"submissions": 1, "draws": 1, "dispatches": 0, "ends": {"unreadable": 1}}
    rc, v = run_gate([rec], reference=ref)
    assert rc == 0 and v["gate"] == "PASS", v


def test_stub_bypass_hard_fails_unless_allowed():
    records = [basic_record(),
               {"type": "stub", "site": "sceAgcDriverSubmitMultiCommandBuffersDirect", "stub_hits": 2}]
    ref = {"submissions": 1, "draws": 1, "dispatches": 1, "ends": {}}
    rc, v = run_gate(records, reference=ref)
    assert rc == 1 and v["tap"]["stub_hits"] == 2, v
    assert any("stub_bypass" in f for f in v["failures"]), v["failures"]
    rc, v = run_gate(records, reference=ref, extra_args=["--allow-stub-bypass"])
    assert rc == 0 and v["gate"] == "PASS", v


def test_missing_words_and_dw_mismatch_fail():
    rec = {"serial": 1, "queue": 0, "addr": 4096, "dw": 12, "flip_join": []}
    rc, v = run_gate([rec], reference={"submissions": 1, "draws": 0, "dispatches": 0, "ends": {}})
    assert rc == 1 and v["tap"]["incomplete_records"] == 1, v
    bad = basic_record()
    bad["dw"] = 999
    rc, v = run_gate([bad], reference={"submissions": 1, "draws": 1, "dispatches": 1, "ends": {}})
    assert rc == 1 and any("dw_mismatch" in f for f in v["failures"]), v


def test_group_gap_fails():
    words = basic_stream()
    recs = []
    for i in (0, 2):  # declared count=3, index 1 never arrives
        rec = basic_record(serial=i + 1)
        rec["group"] = {"id": 9, "index": i, "count": 3}
        recs.append(rec)
    rc, v = run_gate(recs, reference={"submissions": 2, "draws": 2, "dispatches": 2, "ends": {}})
    assert rc == 1 and any("group_gap" in f for f in v["failures"]), v
    assert v["tap"]["groups"]["distinct_groups"] == 1


def test_barrier_reference_mismatch():
    ref = {"submissions": 1, "draws": 1, "dispatches": 1, "ends": {},
           "barriers": {"SurfaceSync": 3}}
    rc, v = run_gate([basic_record()], reference=ref)
    assert rc == 1 and any("barrier_SurfaceSync" in f for f in v["failures"]), v


def test_log_parsing_window_delta():
    line1 = ("[kyty-submit-scan] submissions 100; draws 10, dispatches 2; sent to translation: "
             "draws 3, dispatches 1; seen before 9; queue full 0; ray tracing library programs 0; "
             "indirect draws with a draw index 0; scans ended by rewind 99, unreadable memory 0, "
             "unknown packets 0, budget 0, errors 0; translation errors 0\n")
    line2 = ("[kyty-submit-scan] submissions 101; draws 11, dispatches 3; sent to translation: "
             "draws 4, dispatches 2; seen before 10; queue full 0; ray tracing library programs 0; "
             "indirect draws with a draw index 0; scans ended by rewind 100, unreadable memory 0, "
             "unknown packets 0, budget 0, errors 0; translation errors 0\n")
    # serial aligns with cumulative scan submissions (tap from run start)
    rc, v = run_gate([basic_record(serial=101)], log_text=line1 + line2, extra_args=["--window", "delta"])
    assert rc == 0 and v["gate"] == "PASS", v
    assert v["reference"]["submit_scan"]["draws"] == 1, v["reference"]
    # generic DebugCounters-style line also parses as secondary reference
    scan = gate.parse_debug_counters_line("counters Draws=1209 Dispatches=7 QueueSubmits=42")
    assert scan == {"Draws": 1209, "Dispatches": 7, "QueueSubmits": 42}, scan
    assert gate.parse_submit_scan_line("noise") is None


def test_per_queue_split():
    rec_g = basic_record(serial=1, queue=0)
    words = pkt(0x15, [1, 1, 1, 0]) + pkt(0x15, [2, 2, 2, 0])
    rec_c = {"serial": 2, "queue": 32, "addr": 8192, "dw": len(words),
             "words": words_hex(words), "flip_join": []}
    ref = {"submissions": 2, "draws": 1, "dispatches": 3, "ends": {}}
    rc, v = run_gate([rec_g, rec_c], reference=ref)
    assert rc == 0 and v["gate"] == "PASS", v
    assert v["tap"]["per_queue"]["32"]["dispatches"] == 2, v["tap"]["per_queue"]


def test_ops_stamped_record():
    rec = {"serial": 5, "queue": 0, "addr": 1, "dw": 20, "flip_join": [],
           "ops": [{"kind": "Draw", "offset_dw": 0},
                   {"kind": "Barrier", "barrier": "SurfaceSync", "offset_dw": 3}],
           "counts": {"draws": 1, "barrier_SurfaceSync": 1}}
    rc, v = run_gate([rec], reference={"submissions": 1, "draws": 1, "dispatches": 0, "ends": {}})
    assert rc == 0 and v["gate"] == "PASS", v


if __name__ == "__main__":
    for fn in (test_exact_pass, test_eop_split_submits_pass_and_unjoined_fail,
               test_indirect_contents_bucket_and_unexplained_fail,
               test_scan_unreadable_truncation_bucket,
               test_stub_bypass_hard_fails_unless_allowed,
               test_missing_words_and_dw_mismatch_fail,
               test_group_gap_fails, test_barrier_reference_mismatch,
               test_log_parsing_window_delta, test_per_queue_split,
               test_ops_stamped_record):
        fn()
    print("inventory_gate: all synthetic tests passed")
