#!/usr/bin/env python3
"""CPU-only compatibility check for Kyty shader stores.

A store's first eight bytes are the build stamp of the shader sources that produced it.
Recompiler / push-constant / mesh-layout changes alter that stamp, so a warmed store from
an older build must not be reused through KYTY_SHADER_CACHE_STAMP. This tool reads store
headers and compares them with the stamp generated for the current build.
"""
import argparse
import json
import re
import struct
import sys
from pathlib import Path


def read_store_stamp(path):
    with path.open("rb") as stream:
        prefix = stream.read(8)
    if len(prefix) != 8:
        raise ValueError(f"{path}: truncated shader store header")
    return struct.unpack("<Q", prefix)[0]


def header_stamp(path):
    text = path.read_text(encoding="utf-8")
    match = re.search(r"#define\s+KYTY_SHADER_STORE_STAMP\s+(0x[0-9a-fA-F]+)ULL", text)
    if not match:
        raise ValueError(f"{path}: no KYTY_SHADER_STORE_STAMP")
    return int(match.group(1), 16)


def check(stores, expected):
    results = []
    for path in stores:
        try:
            stamp = read_store_stamp(path)
            results.append({
                "path": str(path),
                "stamp": f"0x{stamp:016x}",
                "compatible": stamp == expected,
                "action": "reuse" if stamp == expected else "rebuild",
            })
        except (OSError, ValueError) as error:
            results.append({"path": str(path), "error": str(error), "compatible": False,
                            "action": "rebuild"})
    return results


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stores", type=Path, nargs="+")
    parser.add_argument("--stamp-header", type=Path,
                        help="generated kytyShaderStoreStamp.h (or pass --build-stamp)")
    parser.add_argument("--build-stamp", type=lambda value: int(value, 0),
                        help="expected stamp (overrides --stamp-header)")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args(argv)
    if args.build_stamp is None and args.stamp_header is None:
        parser.error("pass --build-stamp or --stamp-header (no implicit local path)")
    expected = args.build_stamp if args.build_stamp is not None else header_stamp(args.stamp_header)
    results = check(args.stores, expected)
    print(f"build stamp: 0x{expected:016x}")
    for result in results:
        if "error" in result:
            print(f"ERROR   {result['path']}: {result['error']}")
        else:
            print(f"{'OK     ' if result['compatible'] else 'STALE  '} {result['stamp']} {result['path']} -> {result['action']}")
    stale = sum(1 for result in results if not result["compatible"])
    print(f"{len(results) - stale}/{len(results)} compatible; {stale} must be rebuilt")
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps({"build_stamp": f"0x{expected:016x}", "stores": results}, indent=2) + "\n",
                             encoding="utf-8")
        print(f"wrote {args.json}")
    return 0 if stale == 0 else 1


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except (OSError, ValueError) as error:
        print(f"store_compat: {error}", file=sys.stderr)
        sys.exit(2)
