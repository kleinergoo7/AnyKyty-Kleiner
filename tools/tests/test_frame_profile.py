import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ElementTree
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("frame_profile", ROOT / "tools" / "frame-profile.py")
frame_profile = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(frame_profile)

BINARY = os.environ.get("FRAME_PROFILE_TEST_BINARY")

META = {"meta": {"version": 2, "gpu_every": 30, "partial_ms": 2000,
                 "stages": ["other", "idle", "dispatch", "tables", "commit", "submit", "wait", "replay"],
                 "counts": ["dispatches", "draws"], "threads": ["guest", "execute", "record"]}}


def frame(number, wall, stages, partial=False, gpu=None):
    line = {"frame": number, "t": number * 0.033, "wall_ms": wall, "stage_thread": "execute",
            "threads": {"execute": wall * 0.9, "compile_wait": 0.0}, "stages": stages,
            "side": {"record": {"submit": 1.0}}, "counts": {"dispatches": 3, "draws": 0}, "gpu_ms": gpu,
            "paths": {f"execute;{key}" if key != "other" else "execute": value for key, value in stages.items()}}
    line.update({"compiles": {"background": 1, "driver_ms": 2.0, "words": 300},
                 "game": {"submits": 2, "flips": 1, "flip_wait_ms": 0.5, "flips_behind": 1},
                 "memory": {"rss_mib": 900, "vram_mib": 4000, "vram_budget_mib": 15000, "mirror_mib": 10,
                            "pipelines": 40, "mirror_bound_mib": 0.0, "mirror_unbound_mib": 0.0},
                 "stalls": [], "stalls_more": 0, "stall_ms": 0.0, "skipped": [], "skipped_more": 0,
                 "fallbacks": [], "fallbacks_more": 0})
    if partial:
        line["partial"] = True
        line["open_op"] = {"op": "dispatch", "shader": "00000000000000aa", "ms": wall}
    else:
        line["ops"] = [{"op": "dispatch", "shader": "00000000000000aa", "us": wall * 500, "slots": 61000,
                        "descriptors": 3, "barriers": 1}]
    return line


def write(directory, lines):
    path = Path(directory) / "frames.jsonl"
    path.write_text("".join(json.dumps(line) + "\n" for line in lines), encoding="utf-8")
    return path


def run_tool(directory):
    result = subprocess.run([sys.executable, str(ROOT / "tools" / "frame-profile.py"), str(directory)],
                            capture_output=True, text=True, check=False)
    return result


class SyntheticRuns(unittest.TestCase):
    def test_summary_and_flame(self):
        with tempfile.TemporaryDirectory() as directory:
            write(directory, [META,
                              frame(1, 30.0, {"dispatch": 10.0, "tables": 15.0, "idle": 5.0}, gpu=8.0),
                              frame(2, 40.0, {"dispatch": 12.0, "tables": 26.0, "idle": 2.0}),
                              frame(3, 2000.0, {"tables": 1990.0, "dispatch": 10.0}, partial=True),
                              frame(3, 4000.0, {"tables": 3990.0, "dispatch": 10.0}, partial=True)])
            lines = [json.loads(text) for text in (Path(directory) / "frames.jsonl").read_text().splitlines()]
            lines[2]["stalls"] = [{"op": "draw", "shader": "00000000000000bb", "variant": "0000000000000001",
                                   "ms": 1100.0, "cause": "graphics-link generic-unbound:ps"}]
            lines[2]["stall_ms"] = 1100.0
            lines[2]["skipped"] = [{"op": "draw", "shader": "00000000000000cc", "cause": "NoPipeline", "n": 3}]
            write(directory, lines)
            result = run_tool(directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertLess(len(result.stdout.splitlines()), 200)
            summary = json.loads((Path(directory) / "summary.json").read_text())
            self.assertEqual(summary["frames"], 2)
            self.assertEqual(summary["partial_lines"], 2)
            self.assertEqual(summary["unpresented_frames"], [3])
            self.assertEqual(summary["worst"][0]["frame"], 3)
            self.assertTrue(summary["worst"][0]["partial"])
            self.assertEqual(summary["worst"][0]["wall_ms"], 4000.0)
            self.assertEqual(summary["worst"][0]["top_stages"][0][0], "tables")
            self.assertTrue(summary["check"]["ok"])
            self.assertEqual(summary["events"]["stalls"], 1)
            self.assertEqual(summary["events"]["skipped"], 3)
            headline = next(item["summary"] for item in summary["worst"] if item["frame"] == 2)
            self.assertIn("65 % tables", headline)
            self.assertIn("61000 table slots", headline)
            self.assertIn("3 skipped (draw 00000000000000cc: NoPipeline)", headline)
            self.assertIn("1 blocking compile", headline)
            self.assertIn("graphics-link generic-unbound:ps", headline)
            self.assertTrue((Path(directory) / "report.md").exists())
            self.assertEqual(summary["gpu_ms"]["samples"], 1)
            self.assertGreater(summary["stage_shares"]["tables"], 0.9)
            ElementTree.parse(Path(directory) / "flame.svg")
            folded = (Path(directory) / "frames.folded").read_text().splitlines()
            self.assertIn("execute;tables 4031000", folded)

    def test_rejects_a_bad_line(self):
        with tempfile.TemporaryDirectory() as directory:
            bad = frame(1, 10.0, {"dispatch": 10.0})
            del bad["counts"]
            write(directory, [META, bad])
            result = run_tool(directory)
            self.assertEqual(result.returncode, 1)
            self.assertIn("counts", result.stderr)

    def test_tolerates_a_cut_last_line(self):
        with tempfile.TemporaryDirectory() as directory:
            path = write(directory, [META, frame(1, 10.0, {"dispatch": 10.0})])
            with path.open("a", encoding="utf-8") as stream:
                stream.write('{"frame":2,"t":0.1,"wall')
            self.assertEqual(run_tool(directory).returncode, 0)

    def test_builtin_svg_is_xml(self):
        svg = frame_profile.builtin_svg({"execute;dispatch;tables": 900, "execute;idle": 100, "record;submit": 50},
                                        "a <title>")
        root = ElementTree.fromstring(svg)
        self.assertTrue(root.tag.endswith("svg"))


class EngineRun(unittest.TestCase):
    def test_engine_lines(self):
        if BINARY is None:
            self.skipTest("no kyty_shim_frame_profile_tests binary given")
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([BINARY, directory], capture_output=True, text=True, check=False, timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("kyty_shim_frame_profile: ok", result.stdout)
            meta, lines = frame_profile.load(Path(directory) / "frames.jsonl")
            self.assertEqual(meta["partial_ms"], 300)
            self.assertEqual(meta["version"], 2)
            full = [line for line in lines if not line.get("partial")]
            partial = [line for line in lines if line.get("partial")]
            self.assertEqual([line["frame"] for line in full], list(range(1, 12)))
            self.assertGreaterEqual(len(partial), 2)
            self.assertTrue(all(line["frame"] == 11 for line in partial))
            walls = [line["wall_ms"] for line in partial]
            self.assertEqual(walls, sorted(walls))
            self.assertGreater(partial[-1]["stages"].get("tables", 0), 0.5 * partial[-1]["wall_ms"])
            for line in full:
                self.assertEqual(line["stage_thread"], "execute")
                total = sum(line["stages"].values())
                self.assertLess(abs(total - line["wall_ms"]), 0.1 * line["wall_ms"], line)
                self.assertIsNone(line["gpu_ms"])
                self.assertIn("record", line["threads"])
                self.assertIn("record", line["side"])
            first = full[0]
            self.assertEqual(first["counts"]["dispatches"], 4)
            self.assertEqual(first["counts"]["table_slots_resolved"], 400)
            self.assertEqual(first["counts"]["descriptors_written"], 20)
            self.assertGreater(first["stages"]["tables"], 3.0)
            self.assertGreater(first["stages"]["idle"], 1.5)
            self.assertIn("execute;dispatch;prepare_bindings;tables", first["paths"])
            self.assertIn("record;replay;submit", first["paths"])
            self.assertEqual(len(first["ops"]), 4)
            self.assertEqual(first["ops"][0]["op"], "dispatch")
            self.assertEqual(first["ops"][0]["shader"], "0000000000001234")
            self.assertEqual(first["ops"][0]["slots"], 100)
            self.assertEqual(first["ops"][0]["descriptors"], 5)
            self.assertGreater(first["ops"][0]["us"], 1000)
            self.assertEqual(first["game"]["submits"], 1)
            self.assertEqual(first["stalls"][0]["cause"], "compute-wait generic-unbound:cs")
            self.assertEqual(first["skipped"], [{"op": "draw", "shader": "0000000000000077", "cause": "NoPipeline", "n": 2}])
            self.assertEqual(partial[-1]["open_op"]["op"], "dispatch")
            self.assertGreater(partial[-1]["open_op"]["ms"], 300)
            self.assertGreater(full[-1]["wall_ms"], 1000)
            self.assertGreater(full[-1]["stages"]["tables"], 1000)
            tool = run_tool(directory)
            self.assertEqual(tool.returncode, 0, tool.stderr)
            summary = json.loads((Path(directory) / "summary.json").read_text())
            self.assertTrue(summary["check"]["ok"], summary["check"])
            self.assertEqual(summary["worst"][0]["frame"], 11)
            self.assertFalse(summary["worst"][0]["partial"])
            ElementTree.parse(Path(directory) / "flame.svg")


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        BINARY = sys.argv.pop(1)
    unittest.main()
