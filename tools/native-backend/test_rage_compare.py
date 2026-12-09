import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import rage_compare as rc


def ppm(path, w, h, fn):
    out = bytearray()
    for y in range(h):
        for x in range(w):
            out += bytes(fn(x, y))
    Path(path).write_bytes(f"P6\n{w} {h}\n255\n".encode() + bytes(out))


def run(tmp, ref, cand, **kw):
    entry = {"reference": str(ref), "candidate": str(cand), "state": "warm",
             "scene_kind": "composite", "claim": "correctness", **kw}
    return rc.build_run(entry, tmp, rc.DEFAULT_MIN_SSIM, rc.DEFAULT_MAX_DIFF)


class CompareTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(); self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def test_identical_passes_gate(self):
        ppm(self.root/"a.ppm", 32, 24, lambda x, y: (x*7 % 256, y*11 % 256, 128))
        ppm(self.root/"b.ppm", 32, 24, lambda x, y: (x*7 % 256, y*11 % 256, 128))
        r = run(self.root, self.root/"a.ppm", self.root/"b.ppm")
        self.assertEqual(r["verdict"], "PASS", r["issues"])
        self.assertAlmostEqual(r["metrics"]["ssim"], 1.0, places=6)
        self.assertEqual(r["metrics"]["max_channel_diff"], 0)

    def test_small_noise_within_gate_but_big_diff_fails(self):
        ppm(self.root/"a.ppm", 32, 24, lambda x, y: (100, 100, 100))
        ppm(self.root/"b.ppm", 32, 24, lambda x, y: (102, 100, 100))
        r = run(self.root, self.root/"a.ppm", self.root/"b.ppm")
        self.assertEqual(r["metrics"]["max_channel_diff"], 2)
        self.assertEqual(r["verdict"], "PASS", r["issues"])
        ppm(self.root/"c.ppm", 32, 24, lambda x, y: (200, 100, 100))
        r = run(self.root, self.root/"a.ppm", self.root/"c.ppm")
        self.assertEqual(r["verdict"], "FAIL")

    def test_dimension_mismatch_is_error(self):
        ppm(self.root/"a.ppm", 16, 16, lambda x, y: (0, 0, 0))
        ppm(self.root/"b.ppm", 8, 16, lambda x, y: (0, 0, 0))
        with self.assertRaises(ValueError):
            run(self.root, self.root/"a.ppm", self.root/"b.ppm")

    def test_loading_fps_rejected_as_gameplay(self):
        ppm(self.root/"a.ppm", 16, 16, lambda x, y: (10, 20, 30))
        ppm(self.root/"b.ppm", 16, 16, lambda x, y: (10, 20, 30))
        r = run(self.root, self.root/"a.ppm", self.root/"b.ppm",
                scene_kind="loading", claim="gameplay", fps=24.0, fps_kind="gameplay")
        self.assertEqual(r["verdict"], "INVALID")
        self.assertTrue(any("REJECTED" in i for i in r["issues"]))
        self.assertEqual(rc.overall_exit([r]), 2)

    def test_gameplay_claim_needs_input_and_window_evidence(self):
        ppm(self.root/"a.ppm", 16, 16, lambda x, y: (10, 20, 30))
        ppm(self.root/"b.ppm", 16, 16, lambda x, y: (10, 20, 30))
        r = run(self.root, self.root/"a.ppm", self.root/"b.ppm",
                scene_kind="gameplay", claim="gameplay", fps=4.0, fps_kind="gameplay")
        self.assertEqual(r["verdict"], "INVALID")
        r = run(self.root, self.root/"a.ppm", self.root/"b.ppm",
                scene_kind="gameplay", claim="gameplay", fps=4.0, fps_kind="gameplay",
                input_evidence="pad.timeline", window_targeted=True)
        self.assertEqual(r["verdict"], "PASS", r["issues"])

    @unittest.skipIf(rc.__dict__.get("_no_numpy"), "n/a")
    def test_replay_json_without_ssim_is_inconclusive(self):
        src = self.root/"replay.json"
        src.write_text(json.dumps({"frames_compared": 2, "pixels_identical": 1.0,
                                    "max_channel_diff": 0, "fps": 100.0}), encoding="utf-8")
        r = rc.build_run({"type": "replay_json", "replay_json": "replay.json",
                          "state": "warm", "scene_kind": "composite"},
                         self.root, rc.DEFAULT_MIN_SSIM, rc.DEFAULT_MAX_DIFF)
        self.assertEqual(r["verdict"], "INCONCLUSIVE")
        self.assertEqual(rc.overall_exit([r]), 1)

    def test_late_compiles_fail_and_missing_state_invalid(self):
        ppm(self.root/"a.ppm", 16, 16, lambda x, y: (1, 2, 3))
        ppm(self.root/"b.ppm", 16, 16, lambda x, y: (1, 2, 3))
        r = run(self.root, self.root/"a.ppm", self.root/"b.ppm", late_compiles=3)
        self.assertEqual(r["verdict"], "FAIL")
        r = run(self.root, self.root/"a.ppm", self.root/"b.ppm", state=None)
        self.assertEqual(r["verdict"], "INVALID")

    def test_report_separates_states(self):
        ppm(self.root/"a.ppm", 16, 16, lambda x, y: (50, 60, 70))
        ppm(self.root/"b.ppm", 16, 16, lambda x, y: (50, 60, 70))
        runs = [run(self.root, self.root/"a.ppm", self.root/"b.ppm", state="cold"),
                run(self.root, self.root/"a.ppm", self.root/"b.ppm", state="steady")]
        text = rc.render_report("t", runs, rc.DEFAULT_MIN_SSIM, rc.DEFAULT_MAX_DIFF)
        self.assertIn("| cold |", text); self.assertIn("| steady |", text)
        self.assertEqual(rc.overall_exit(runs), 0)


if __name__ == "__main__":
    unittest.main()
