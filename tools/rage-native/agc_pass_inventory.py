#!/usr/bin/env python3
"""Offline AGC pass-inventory prototype (Workstream B, Phase 1).

Implements the counting rules of docs/dev/experimental/AGC_TAP_DESIGN.md
sections 3-4 over a raw little-endian dword stream, or re-aggregates tap
JSONL produced by a future runtime hook. Stdlib only; never executes guest
or Windows binaries. Indirect buffers are recorded, not dereferenced:
without guest memory they land in the `indirect_unreadable` bucket, exactly
like submitScan's Unreadable outcome for GPU-written buffers.
"""
import argparse
import json
import struct
import sys
from collections import Counter

# Opcode -> kind (Execution/include/Pm4Opcodes.hpp; handlers pm4Handlers.cpp)
DRAW_CANONICAL = {  # opcode: canonical header (submitScan.cpp filter)
    0x24: 0xC0032400, 0x25: 0xC0032500, 0x2C: 0xC0082C00, 0x38: 0xC0083800,
}
DRAW_PLAIN = {0x27, 0x35, 0x3A, 0x2D}          # index/auto forms, counted direct
DISPATCH_DIRECT, DISPATCH_INDIRECT = 0x15, 0x16
BARRIERS = {0x58: "AcquireMem", 0x43: "SurfaceSync", 0x46: "EventWrite",
            0x47: "EventWriteEop", 0x48: "EventWriteEos", 0x49: "ReleaseMem",
            0x39: "MemSemaphore", 0x28: "ContextControl", 0x42: "PfpSyncMe"}
COPIES = {0x40, 0x41, 0x50, 0x37}
INDIRECT_BUFFER, COND_EXEC, REWIND = 0x3F, 0x22, 0x59
SET_PREDICATION, WAIT_REG_MEM = 0x20, 0x3C
FLIP_HEADER, FLIP_WORDS = 0xC004105C, 6       # VideoOutput.hpp:18
WAIT_RENDER_HEADER, WAIT_RENDER_WORDS = 0xC0021018, 4
USERDATA2 = 0x342  # SQ_THREAD_TRACE_USERDATA_2 payload tag (EntryPackets.cpp)
MARKER_TAGS = {0xC1000000: "push", 0xC0000000: "set", 0xC2000000: "pop"}
REG_OPS = {0x69, 0x76, 0x79, 0x7A, 0x68, 0x11, 0x12, 0x63, 0x64, 0x9F, 0x51}


def packet_words(hdr):
    """EntryPure.cpp PacketWords()."""
    if (hdr >> 30) == 2 or hdr == 0xFFFF1000:
        return 1
    return ((hdr >> 16) & 0x3FFF) + 2


def inventory(words, queue=0):
    ops, buckets = [], Counter()
    counts = Counter(draws=0, dispatches=0)
    conditional = False
    pos, end = 0, len(words)
    while pos < end:
        hdr = words[pos]
        if hdr == FLIP_HEADER and pos + FLIP_WORDS <= end:
            ops.append({"kind": "Flip", "offset_dw": pos,
                        "handle": words[pos + 1], "index": struct.unpack("<i", struct.pack("<I", words[pos + 2]))[0],
                        "provenance": "immediate"})
            pos += FLIP_WORDS
            continue
        if hdr == WAIT_RENDER_HEADER and pos + WAIT_RENDER_WORDS <= end:
            ops.append({"kind": "WaitRendering", "offset_dw": pos,
                        "handle": words[pos + 1], "provenance": "immediate"})
            pos += WAIT_RENDER_WORDS
            continue
        if (hdr >> 30) != 3:
            buckets["malformed"] += 1
            buckets["malformed_offset_dw"] = pos
            break
        length = packet_words(hdr)
        if length < 2 or pos + length > end:
            buckets["malformed"] += 1
            buckets["malformed_offset_dw"] = pos
            break
        opcode, body = (hdr >> 8) & 0xFF, words[pos + 1:pos + length]
        op = {"offset_dw": pos, "opcode": hex(opcode), "conditional": conditional,
              "provenance": "immediate"}
        if opcode == REWIND:
            buckets["rewind_truncated"] += 1
            buckets["rewind_offset_dw"] = pos
            break
        elif opcode == COND_EXEC or opcode == SET_PREDICATION:
            conditional = True
            op["kind"] = "CondExec" if opcode == COND_EXEC else "SetPredication"
        elif opcode in DRAW_CANONICAL:
            if hdr == DRAW_CANONICAL[opcode]:
                op["kind"] = "DrawIndirect" if opcode in (0x24, 0x2C) else "DrawIndexIndirect"
                op["args"] = [hex(x) for x in body[:4]]
                op["provenance"] = "symbolic-args"
                counts["draws"] += 1
            else:
                op["kind"] = "DrawNonCanonical"
                buckets["noncanonical"] += 1
        elif opcode in DRAW_PLAIN:
            op["kind"] = "Draw"
            counts["draws"] += 1
        elif opcode == DISPATCH_DIRECT and len(body) == 4:
            op.update(kind="Dispatch", thread_groups=body[:3], mode=body[3])
            counts["dispatches"] += 1
        elif opcode == DISPATCH_INDIRECT:
            op.update(kind="DispatchIndirect", provenance="symbolic-args",
                      args=[hex(x) for x in body])
            counts["dispatches"] += 1
        elif opcode in BARRIERS:
            op["kind"] = "Barrier"
            op["barrier"] = BARRIERS[opcode]
            counts[f"barrier_{BARRIERS[opcode]}"] += 1
        elif opcode in COPIES:
            op["kind"] = "Copy"
        elif opcode == INDIRECT_BUFFER:
            op["kind"] = "IndirectBuffer"
            op["body_dwords"] = len(body)
            op["provenance"] = "unresolved"
            buckets["indirect_unreadable"] += 1
        elif opcode == 0x79 and body and body[0] == USERDATA2 and len(body) >= 2:
            tag = body[1] & 0xFFFF0000
            kind = MARKER_TAGS.get(tag)
            if kind:
                op["kind"] = "Marker"
                op["marker"] = kind
            else:
                op["kind"] = "InternalData"
        elif opcode in REG_OPS:
            op["kind"] = "RegisterWrite"
            op["reg"] = hex(body[0]) if body else None
        else:
            op["kind"] = f"Opcode{opcode:02X}"
        ops.append(op)
        pos += length
    return {"queue": queue, "dw": end, "counts": dict(counts),
            "buckets": dict(buckets), "ops": ops}


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    src = p.add_mutually_exclusive_group(required=True)
    src.add_argument("--bin", help="raw little-endian dword stream")
    src.add_argument("--tap-jsonl", help="future runtime tap output (design sec.3 schema)")
    p.add_argument("--queue", type=int, default=0)
    p.add_argument("--reference", action="append", default=[],
                   help="expected count key=value, e.g. draws=12 (repeatable)")
    args = p.parse_args(argv)

    if args.tap_jsonl:
        records = [json.loads(l) for l in open(args.tap_jsonl) if l.strip()]
        totals = Counter()
        for r in records:
            totals.update(r.get("counts", {}))
        out = {"records": records, "totals": dict(totals)}
    else:
        data = open(args.bin, "rb").read()
        if len(data) % 4:
            sys.exit(f"{args.bin}: size {len(data)} is not a multiple of 4")
        words = list(struct.unpack(f"<{len(data)//4}I", data))
        out = inventory(words, queue=args.queue)

    failures = []
    if args.reference:
        have = out.get("counts") or out.get("totals", {})
        for item in args.reference:
            key, _, val = item.partition("=")
            if have.get(key, 0) != int(val):
                failures.append(f"{key}: tap={have.get(key,0)} reference={val}")
    print(json.dumps(out, indent=2))
    if failures:
        print("MISMATCH: " + "; ".join(failures), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
