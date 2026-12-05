import json
import tempfile
import unittest
from pathlib import Path

from anykyty_launcher.fps import (parse_frame_profile, parse_log_text,
                                   parse_report, summary_line)


class FpsTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)

    def tearDown(self):
        self.temp.cleanup()

    def test_report_presentation_fps(self):
        report = {
            "run": {"stage": "presents", "exit": "clean", "exitCode": 0,
                    "framesPresented": 600, "averageFps": 59.9,
                    "fpsWindowSeconds": 10.0,
                    "frameMs": {"p50": 16.0, "p90": 18.0, "p99": 20.0}},
            "game": {"titleId": "GAME00000"},
            "shaders": {"compiled": 12, "failed": 1, "cacheHits": 3},
        }
        parsed = parse_report(report)
        self.assertAlmostEqual(parsed.presentation_fps, 59.9)
        self.assertEqual(parsed.frames_presented, 600)
        self.assertEqual(parsed.shaders_compiled, 12)
        self.assertIn("presented-frame", parsed.presentation_source)

    def test_report_falls_back_to_frames_and_window(self):
        parsed = parse_report({"run": {"framesPresented": 60, "fpsWindowSeconds": 2.0,
                                       "averageFps": None}})
        self.assertAlmostEqual(parsed.presentation_fps, 30.0)

    def test_frame_profile_jsonl_rendered_fps(self):
        path = self.root / "frames.jsonl"
        lines = [
            {"frame": 1, "t": 0.0, "wall_ms": 16.0},
            {"frame": 2, "t": 0.5, "wall_ms": 16.0},
            {"frame": 3, "t": 1.0, "wall_ms": 16.0},
            {"partial": True},
        ]
        path.write_text("\n".join(json.dumps(line) for line in lines) + "\n", encoding="utf-8")
        parsed = parse_frame_profile(path)
        self.assertEqual(parsed.frames, 3)
        self.assertAlmostEqual(parsed.seconds, 1.0)
        self.assertAlmostEqual(parsed.rendered_fps, 3.0)
        self.assertEqual(parsed.partial_lines, 1)

    def test_frame_profile_summary(self):
        folder = self.root / "profile"
        folder.mkdir()
        (folder / "summary.json").write_text(json.dumps({
            "fps": 42.5, "frames": 425, "seconds": 10.0,
            "rendering": {"status": "no_failures_observed"},
        }), encoding="utf-8")
        parsed = parse_frame_profile(folder)
        self.assertAlmostEqual(parsed.rendered_fps, 42.5)
        self.assertEqual(parsed.status, "no_failures_observed")

    def test_log_samples_are_kept_separate(self):
        text = (
            "Example | FPS: 60.00 (120)\n"
            "rendered_fps = 31.5\n"
            "{\"ev\":\"present\",\"fps\":59.5}\n"
            "{\"ev\":\"flip\",\"fps\":30.0}\n"
            "shader compilation started\n"
        )
        parsed = parse_log_text(text)
        self.assertAlmostEqual(parsed.presentation_fps, 59.5)
        self.assertAlmostEqual(parsed.rendered_fps, 30.0)
        self.assertGreaterEqual(parsed.shader_activity, 1)

    def test_missing_and_invalid_values(self):
        self.assertIsNone(parse_report({"run": {"averageFps": "nan"}}).presentation_fps)
        parsed = parse_report({"run": {"averageFps": float("nan")}})
        self.assertIsNone(parsed.presentation_fps)
        self.assertIsNone(parse_frame_profile(None).rendered_fps)
        self.assertIn("not available", summary_line(None, None))

    def test_summary_line_names_both_measures(self):
        report = parse_report({"run": {"averageFps": 60.0, "framesPresented": 60,
                                       "fpsWindowSeconds": 1.0}})
        frame = parse_frame_profile([{"t": 0.0}, {"t": 1.0}])
        line = summary_line(frame, report)
        self.assertIn("Rendered FPS", line)
        self.assertIn("Presentation FPS", line)


if __name__ == "__main__":
    unittest.main()
