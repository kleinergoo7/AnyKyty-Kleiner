#!/usr/bin/env python3
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "precache"))
import store_compat  # noqa: E402


class StoreCompatTest(unittest.TestCase):
    def test_matching_and_stale(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            good = root / "good.shaders"
            bad = root / "bad.shaders"
            good.write_bytes(struct.pack("<Q", 0x1122334455667788) + b"payload")
            bad.write_bytes(struct.pack("<Q", 0x99) + b"payload")
            results = store_compat.check([good, bad], 0x1122334455667788)
            self.assertTrue(results[0]["compatible"])
            self.assertFalse(results[1]["compatible"])
            self.assertEqual(results[1]["action"], "rebuild")

    def test_header_stamp_and_truncation(self):
        with tempfile.TemporaryDirectory() as tmp:
            header = Path(tmp) / "stamp.h"
            header.write_text("#ifndef X\n#define KYTY_SHADER_STORE_STAMP 0xabcULL\n#endif\n")
            self.assertEqual(store_compat.header_stamp(header), 0xABC)
            short = Path(tmp) / "short.shaders"
            short.write_bytes(b"1234")
            with self.assertRaises(ValueError):
                store_compat.read_store_stamp(short)


if __name__ == "__main__":
    unittest.main()
