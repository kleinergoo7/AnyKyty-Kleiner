#!/usr/bin/env python3
"""Generate XXH3 parity TSV for the C++ identity probe.

Reads the shared catalog entries in ``rust-catalog/tests/vectors.json``
(regenerate those first with ``rust-catalog/tools/gen_vectors.py``) and
emits ``tools/native-backend/xxh3_entry_vectors.tsv``: one row per entry
with every identity input hex-encoded (UTF-8 bytes) plus the expected
module/pipeline/catalog keys from the Python XXH3 implementation.

Then compile and run the C++ probe, which independently reconstructs
the ManifestModuleIdentity/ManifestPipelineIdentity byte layouts:

  clang -O2 -I3rdparty/xxHash -c 3rdparty/xxHash/xxhash.c -o /tmp/xxhash.o
  clang++ -O2 -I3rdparty/xxHash \
    tools/native-backend/rust-catalog/tools/xxh3_parity_vectors.cpp \
    /tmp/xxhash.o -o /tmp/xxh3_parity_vectors
  /tmp/xxh3_parity_vectors tools/native-backend/xxh3_entry_vectors.tsv \
      > /tmp/cpp_keys.txt
  python3 tools/native-backend/gen_xxh3_vectors.py --check /tmp/cpp_keys.txt

Exit 0 iff every C++ key matches the Python/Rust expectation.
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))

from shader_catalog import STAGE_CODES, STAGE_SLOTS, CatalogEntry  # noqa: E402

VECTORS = ROOT / "tools/native-backend/rust-catalog/tests/vectors.json"
TSV = HERE / "xxh3_entry_vectors.tsv"
HEADER = ("idx\tstage_code\tguest_hex\tback_hex\tud\tcursor\tplain\tprlib\t"
          "variant_hex\tpipeline_hex\tscope_hex\tfloat_hex\tdevice_hex\t"
          "stamp_hex\tunused\tstage_hex\tslot\texpected_module\t"
          "expected_pipeline\texpected_catalog")


def hexb(text: str) -> str:
    return text.encode().hex()


def rows():
    vectors = json.loads(VECTORS.read_text())
    out = []
    for idx, item in enumerate(vectors["entries"]):
        e = CatalogEntry(**item["entry"])
        slot = STAGE_SLOTS.get(e.stage, -1)
        out.append("\t".join(str(c) for c in [
            idx, STAGE_CODES.get(e.stage, 0), e.guest_hash,
            e.guest_back_hash, e.user_data_count & 0xFFFFFFFF,
            e.push_data_cursor & 0xFFFFFFFF,
            1 if e.plain_pixel else 0,
            1 if e.pre_rasterization_library else 0,
            hexb(e.variant), hexb(e.pipeline), hexb(e.scope_title),
            hexb(e.float_modes), hexb(e.device_digest),
            hexb(e.compiler_stamp), "", hexb(e.stage), slot,
            item["module_key"], item["pipeline_key"], item["catalog_key"],
        ]))
    return out


def check(path: str) -> int:
    expected = {}
    for line in TSV.read_text().splitlines()[1:]:
        f = line.split("\t")
        expected[int(f[0])] = (f[17], f[18], f[19])
    got = {}
    for line in Path(path).read_text().splitlines():
        if not line.strip():
            continue
        f = line.split()
        got[int(f[0])] = (f[1], f[2], f[3])
    bad = 0
    for idx in sorted(expected):
        if got.get(idx) != expected[idx]:
            print(f"MISMATCH idx={idx}: cpp={got.get(idx)} expected={expected[idx]}")
            bad += 1
    if bad:
        print(f"FAIL: {bad}/{len(expected)} entries differ")
        return 1
    print(f"OK: C++ XXH3 parity for all {len(expected)} entries")
    return 0


def main() -> int:
    if len(sys.argv) == 3 and sys.argv[1] == "--check":
        return check(sys.argv[2])
    data = rows()
    TSV.write_text(HEADER + "\n" + "\n".join(data) + "\n")
    print(f"wrote {TSV} ({len(data)} entries)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
