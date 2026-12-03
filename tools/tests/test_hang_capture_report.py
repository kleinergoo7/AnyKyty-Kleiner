import io
import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import hang_capture_report
from hang_capture_report import grid_report, report


def grid_bytes(width, height, depth, words):
    plane = width * height
    values = [0] * (plane * depth)
    for (x, y, z), value in words.items():
        values[z * plane + y * width + x] = value
    return struct.pack(f"<{len(values)}I", *values)


def unpack(data):
    return struct.unpack(f"<{len(data) // 4}I", data)


class HangCaptureReportTests(unittest.TestCase):
    def test_tile_cost_counts_words_and_lights_in_range(self):
        width, height, depth = 2, 1, 4
        data = grid_bytes(width, height, depth, {
            (0, 0, 0): (2 << 16) | 0,
            (0, 0, 1): 0b1011,
            (0, 0, 2): 0b1,
            (0, 0, 3): 0b11,
            (1, 0, 0): 0xFFFFFFFF,
        })
        stats = grid_report(unpack(data), width, height, depth)
        self.assertEqual(stats["tiles"], 1)
        self.assertEqual(stats["worst_tile"][:2], (3, 6))
        self.assertEqual(stats["past_end"], 0)

    def test_range_past_the_last_slice_is_flagged_and_reads_zero(self):
        width, height, depth = 1, 1, 3
        data = grid_bytes(width, height, depth, {(0, 0, 0): (0xFFFF << 16) | 1, (0, 0, 2): 0b111})
        stats = grid_report(unpack(data), width, height, depth)
        self.assertEqual(stats["past_end"], 1)
        self.assertEqual(stats["worst_tile"][:2], (0xFFFF, 3))
        self.assertEqual(stats["buckets"], {65536: 1})

    def test_inverted_range_runs_no_word(self):
        data = grid_bytes(1, 1, 2, {(0, 0, 0): (1 << 16) | 5})
        stats = grid_report(unpack(data), 1, 1, 2)
        self.assertEqual(stats["inverted"], 1)
        self.assertEqual(stats["worst_tile"][:2], (0, 0))

    def test_block_takes_the_widest_range_of_its_tiles(self):
        width, height, depth = 2, 1, 6
        data = grid_bytes(width, height, depth, {
            (0, 0, 0): (1 << 16) | 0,
            (1, 0, 0): (4 << 16) | 4,
            (0, 0, 1): 1,
            (1, 0, 5): 1,
        })
        stats = grid_report(unpack(data), width, height, depth)
        self.assertEqual(stats["worst_block"][:2], (5, 2))

    def test_report_ties_the_unfinished_tick_to_its_draws(self):
        with tempfile.TemporaryDirectory() as directory:
            run = Path(directory)
            capture = run / "hang" / "capture"
            capture.mkdir(parents=True)
            (capture / "d00001-a1b2c3d4e5f60718-heap03.raw").write_bytes(
                grid_bytes(1, 1, 3, {(0, 0, 0): (1 << 16) | 0, (0, 0, 1): 0b11, (0, 0, 2): 0b1}))
            draw = {
                "kind": "draw", "draw": 1, "flip": 600, "frame": 0, "frame_draw": 0, "op": 10, "tick": 42,
                "ps": "a1b2c3d4e5f60718", "vs": "1122334455667788", "captured": True, "indexed": 0, "mesh": 0,
                "index_count": 0, "instances": 1, "indirect_count": 1, "indirect_stride": 16, "depth": "0",
                "targets": [], "user": [], "images": [{
                    "source": "heap", "index": 3, "address": "1000", "serial": 7, "format": "R32Uint",
                    "view_format": "R32Uint", "view_type": "3D", "width": 1, "height": 1, "depth": 3, "levels": 1,
                    "level": 0, "layout": "General", "file": "d00001-a1b2c3d4e5f60718-heap03.raw",
                    "writer": {"dispatch": "00000000000000aa", "ops_ago": 3, "flips_ago": 0, "tick": 42},
                }],
            }
            file = {
                "kind": "file", "file": "d00001-a1b2c3d4e5f60718-heap03.raw", "bytes": 12, "complete": True,
                "settled": False, "image_format": "R32Uint", "width": 1, "height": 1, "depth": 3, "texel_bytes": 4,
                "level": 0, "draw": 1, "what": "image",
            }
            (capture / "capture.jsonl").write_text(json.dumps(draw) + "\n" + json.dumps(file) + "\n")
            (run / "hang" / "stall-x-tick43.txt").write_text(
                "[kyty] snapshot asked for: work ticks, the GPU is at 41, submitted up to 43, next tick 44\n"
                "process 1, x, tick 43 awaited, the GPU is at 41\n")
            out = io.StringIO()
            self.assertEqual(report(run, out), 0)
            text = out.getvalue()
            self.assertIn("listed draws in the unfinished ticks [42]: 1", text)
            self.assertIn("draw 1 ps a1b2c3d4e5f60718 flip 600 tick 42 op 10", text)
            self.assertIn("writer: dispatch 00000000000000aa, 3 ops and 0 flips before, tick 42", text)
            self.assertIn("worst tile 2 words 3 lights", text)

    def test_incomplete_copy_is_not_read(self):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory)
            draw = {
                "kind": "draw", "draw": 2, "flip": 1, "frame": 0, "frame_draw": 0, "op": 1, "tick": 5, "ps": "aa",
                "vs": "bb", "captured": True, "indirect_count": 0,
                "images": [{"source": "heap", "index": 0, "address": "1", "format": "R32Uint", "view_type": "3D",
                            "width": 1, "height": 1, "depth": 1, "file": "g.raw", "writer": None}],
            }
            file = {"kind": "file", "file": "g.raw", "complete": False, "image_format": "R32Uint"}
            (capture / "capture.jsonl").write_text(json.dumps(draw) + "\n" + json.dumps(file) + "\n")
            out = io.StringIO()
            hang_capture_report.report(capture, out)
            self.assertIn("g.raw: incomplete copy, skipped", out.getvalue())
            self.assertIn("writer: no writer seen", out.getvalue())


if __name__ == "__main__":
    unittest.main()
