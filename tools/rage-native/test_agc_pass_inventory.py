#!/usr/bin/env python3
"""Synthetic-stream tests: python3 -m pytest agc_pass_inventory.py test file
or plain: python3 test_agc_pass_inventory.py  (stdlib only)."""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from agc_pass_inventory import FLIP_HEADER, inventory  # noqa: E402


def pkt(opcode, body, count=None):
    # KYTY_PM4(len,op,r): count field = total_dwords - 2 (pm4.h:13)
    total = len(body) + 1 if count is None else count + 1
    return [(3 << 30) | ((total - 2) << 16) | (opcode << 8), *body]


def stream(*parts):
    out = []
    for part in parts:
        out += part
    return out


def test_draw_dispatch_barrier():
    words = stream(
        pkt(0x69, [0x1234, 0xBEEF]),                       # SET_CONTEXT_REG
        pkt(0x2D, [100, 2]),                               # DRAW_INDEX_AUTO
        pkt(0x15, [8, 4, 2, 0x41]),                        # DISPATCH_DIRECT
        pkt(0x43, [0, 0, 0]),                              # SURFACE_SYNC
        pkt(0x49, [0, 0, 0, 0, 0, 0, 0, 0x04000001]),      # RELEASE_MEM (token)
    )
    r = inventory(words)
    assert r["counts"]["draws"] == 1, r
    assert r["counts"]["dispatches"] == 1, r
    assert r["counts"]["barrier_SurfaceSync"] == 1, r
    assert r["counts"]["barrier_ReleaseMem"] == 1, r
    assert r["ops"][0]["kind"] == "RegisterWrite", r


def test_canonical_indirect_and_noncanonical_bucket():
    words = stream(
        pkt(0x24, [0x1000, 0, 0, 0], count=4),   # header must be 0xc0032400
        pkt(0x24, [0]),                          # non-canonical (count=1)
    )
    words[0] = 0xC0032400
    r = inventory(words)
    assert r["counts"]["draws"] == 1, r
    assert r["buckets"]["noncanonical"] == 1, r


def test_flip_marker_indirect_rewind():
    flip = [FLIP_HEADER, 7, 0xFFFFFFFF, 0, 3, 0]
    marker = pkt(0x79, [0x342, 0xC1000000])       # USERDATA2 push marker
    indirect = pkt(0x3F, [0x2000, 0, 16])
    words = stream(flip, marker, indirect, pkt(0x59, [0]), pkt(0x15, [1, 1, 1, 0]))
    r = inventory(words)
    kinds = [o["kind"] for o in r["ops"]]
    assert kinds[0] == "Flip" and r["ops"][0]["handle"] == 7, r
    assert r["ops"][0]["index"] == -1, r
    assert "Marker" in kinds and "IndirectBuffer" in kinds, r
    assert r["buckets"]["indirect_unreadable"] == 1, r
    assert r["buckets"]["rewind_truncated"] == 1, r
    assert r["counts"].get("dispatches", 0) == 0, r  # after REWIND: not counted


def test_conditional_flag():
    words = stream(pkt(0x22, [0x1000, 0]), pkt(0x2D, [3, 0]))
    r = inventory(words)
    assert r["ops"][1]["conditional"] is True, r
    assert r["counts"]["draws"] == 1, r


def test_malformed_truncation():
    r = inventory([0xC0082C00, 1])  # claims 9 dwords, stream has 2
    assert r["buckets"]["malformed"] == 1 and r["counts"].get("draws", 0) == 0, r


if __name__ == "__main__":
    test_draw_dispatch_barrier()
    test_canonical_indirect_and_noncanonical_bucket()
    test_flip_marker_indirect_rewind()
    test_conditional_flag()
    test_malformed_truncation()
    print("agc_pass_inventory: all synthetic tests passed")
    _ = struct  # keep linter honest about the import used in flip decoding
