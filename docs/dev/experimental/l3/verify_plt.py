#!/usr/bin/env python3
"""Offline byte-verification for ENGINE_FUNCTIONS.md (Workstream A / L3).

Read-only: decodes the 84 AGC PLT stubs in the private guest dump, checks
each stub's jmp target against the GOT slot, counts direct E8 call sites in
the main executable segment, and prints the GOT-bound libSceAgc/Driver
targets. No guest code is executed; no files are written.

Usage: python3 verify_plt.py [/path/to/ps5_dump_gta]
"""
import collections
import os
import struct
import sys

DUMP = sys.argv[1] if len(sys.argv) > 1 else "/mnt/hdd/ps5_dump_gta"
PLT0 = 0x9368D50
GOT0 = 0xA7EB460
N_STUBS = 84


def segments():
    out = []
    for fn in sorted(os.listdir(DUMP)):
        if ".bin" not in fn:
            continue
        lo_s, hi_s = fn.split("_")[1].split("-")
        out.append((int(lo_s, 16), int(hi_s, 16), fn))
    return out


def readva(segs, va, n):
    for lo, hi, fn in segs:
        if lo <= va < hi:
            with open(os.path.join(DUMP, fn), "rb") as f:
                f.seek(va - lo)
                return f.read(n)
    return None


def main():
    segs = segments()
    exe = None
    for lo, hi, fn in segs:
        if lo <= PLT0 < hi and "executable" in fn:
            exe = (lo, fn)
            break
    assert exe, "PLT segment not found"
    base, fn = exe
    data = open(os.path.join(DUMP, fn), "rb").read()

    # 1. PLT stub shape: ff 25 <disp32> 68 <push32> e9 <rel32>, 16 bytes each,
    #    jmp target must be GOT0 + 8*i.
    ok = 0
    for i in range(N_STUBS):
        off = PLT0 - base + i * 16
        b = data[off:off + 16]
        if b[0] == 0xFF and b[1] == 0x25 and b[6] == 0x68 and b[11] == 0xE9:
            disp = struct.unpack_from("<i", b, 2)[0]
            if PLT0 + i * 16 + 6 + disp == GOT0 + i * 8:
                ok += 1
    print(f"PLT stubs verified: {ok}/{N_STUBS}")

    # 2. Direct E8 call sites to any stub (main executable segment only).
    pltset = {PLT0 + i * 16: i for i in range(N_STUBS)}
    cnt = collections.Counter()
    idx = 0
    while True:
        idx = data.find(b"\xe8", idx)
        if idx < 0 or idx + 5 > len(data):
            break
        rel = struct.unpack_from("<i", data, idx + 1)[0]
        tva = base + idx + 5 + rel
        if tva in pltset:
            cnt[pltset[tva]] += 1
        idx += 1
    print(f"E8->PLT sites: {sum(cnt.values())} over {len(cnt)} stubs")
    for i, c in cnt.most_common(5):
        print(f"  stub{i} @0x{PLT0 + i * 16:x}: {c} sites")

    # 3. GOT-bound targets and which segment each lives in.
    got = struct.unpack(f"<{N_STUBS}Q", readva(segs, GOT0, N_STUBS * 8))
    for i in (4, 30, 39, 61, 64):
        seg = next((fn2 for lo, hi, fn2 in segs if lo <= got[i] < hi), "?")
        print(f"stub{i}: plt=0x{PLT0 + i * 16:x} got->0x{got[i]:x} ({seg}) sites={cnt[i]}")

    # 4. Sanity anchor: the known guest abort stub must decode as
    #    mov dword [0], imm32 ; ret  (plan section 12).
    abort = readva(segs, 0x8FD3A40, 13)
    print(f"abort stub @0x8fd3a40: {abort.hex(' ')}")
    assert abort[:7] == bytes.fromhex("c7042500000000")


if __name__ == "__main__":
    main()
