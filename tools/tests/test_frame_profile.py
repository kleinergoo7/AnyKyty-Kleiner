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

META = {"meta": {"version": 3, "gpu_every": 30, "partial_ms": 2000,
                 "stages": ["other", "idle", "dispatch", "tables", "commit", "submit", "replay", "readback", "wait_gpu",
                            "vk_submit"],
                 "waits": ["wait_gpu", "vk_submit"], "contexts": ["readback"],
                 "counts": ["dispatches", "draws"], "threads": ["guest", "execute", "record"]}}


def frame(number, wall, stages, partial=False, gpu=None):
    line = {"frame": number, "t": number * 0.033, "wall_ms": wall, "stage_thread": "execute",
            "threads": {"execute": wall * 0.9, "record": 1.0, "compile_wait": 0.0}, "stages": stages,
            "by_thread": {"execute": {"n": 1, "cpu": wall * 0.9, "wall": dict(stages)},
                          "record": {"n": 1, "cpu": 1.0, "wall": {"vk_submit": 1.0, "idle": wall - 1.0}}},
            "waits": {"record": {"vk_submit": {"ms": 1.0, "n": 2, "in": {"submit": 1.0}}}},
            "submits_by": {"flush": 2},
            "counts": {"dispatches": 3, "draws": 0}, "gpu_ms": gpu,
            "gpu": None if gpu is None else {"busy_ms": gpu, "span_ms": gpu + 2, "idle_ms": 2.0, "buffers": 4,
                                             "detailed": True, "by": {"dispatch": gpu - 1, "barrier": 1.0},
                                             "top": [{"op": "dispatch", "shader": "00000000000000dd", "ms": gpu - 1,
                                                      "n": 3}]},
            "paths": {f"execute;{key}" if key != "other" else "execute": value for key, value in stages.items()}}
    line.update({"compiles": {"background": 1, "driver_ms": 2.0, "words": 300},
                 "game": {"submits": 2, "flips": 1, "flip_wait_ms": 0.5, "flips_behind": 1},
                 "memory": {"rss_mib": 900, "vram_mib": 4000, "vram_budget_mib": 15000, "mirror_mib": 10,
                            "pipelines": 40, "mirror_bound_mib": 0.0, "mirror_unbound_mib": 0.0},
                 "stalls": [], "stalls_more": 0, "stall_ms": 0.0, "skipped": [], "skipped_more": 0,
                 "fallbacks": [], "fallbacks_more": 0, "null_images": [], "null_images_more": 0})
    if partial:
        line["partial"] = True
        line["open_op"] = {"op": "dispatch", "shader": "00000000000000aa", "ms": wall}
        line["now"] = {"execute": {"at": "execute;readback;wait_gpu", "ms": wall}}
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
            lines = [META,
                     frame(1, 30.0, {"dispatch": 10.0, "tables": 15.0, "idle": 5.0}, gpu=8.0),
                     frame(2, 40.0, {"dispatch": 12.0, "tables": 26.0, "idle": 2.0}),
                     frame(3, 2000.0, {"wait_gpu": 1990.0, "dispatch": 10.0}, partial=True),
                     frame(3, 4000.0, {"wait_gpu": 3990.0, "dispatch": 10.0}, partial=True)]
            lines[2]["stalls"] = [{"op": "draw", "shader": "00000000000000bb", "variant": "0000000000000001",
                                   "ms": 1100.0, "cause": "graphics-link generic-unbound:ps"}]
            lines[2]["stall_ms"] = 1100.0
            lines[2]["skipped"] = [{"op": "draw", "shader": "00000000000000cc", "cause": "NoPipeline", "n": 3}]
            lines[2]["null_images"] = [{"op": "other", "shader": "00000000000000ee", "cause": "incompatible view",
                                        "detail": "R8G8B8A8Unorm as R32Uint", "n": 4}]
            lines[4]["waits"]["execute"] = {"wait_gpu": {"ms": 3990.0, "n": 1, "in": {"readback": 3990.0}}}
            write(directory, lines)
            result = run_tool(directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertLess(len(result.stdout.splitlines()), 200)
            summary = json.loads((Path(directory) / "summary.json").read_text())
            self.assertEqual(summary["frames"], 2)
            self.assertEqual(summary["partial_lines"], 2)
            self.assertEqual(summary["unpresented_frames"], [3])
            worst = summary["worst"][0]
            self.assertEqual(worst["frame"], 3)
            self.assertTrue(worst["partial"])
            self.assertEqual(worst["wall_ms"], 4000.0)
            self.assertEqual(worst["top_stages"][0][0], "wait_gpu")
            self.assertIn("execute wait_gpu 4.0 s in readback (1x)", worst["summary"])
            self.assertIn("execute now in execute;readback;wait_gpu for 4.0 s", worst["summary"])
            self.assertTrue(summary["check"]["ok"])
            self.assertEqual(summary["events"]["stalls"], 1)
            self.assertEqual(summary["events"]["skipped"], 3)
            self.assertEqual(summary["events"]["null_images"], 4)
            self.assertEqual(summary["rendering"], {"status": "failed", "failure_frames": [2]})
            self.assertIn("rendering: failed", result.stdout.splitlines()[0])
            self.assertEqual(summary["failures"], {"total": 7, "causes": [
                {"kind": "null-image", "cause": "incompatible view", "format": "R8G8B8A8Unorm as R32Uint", "count": 4},
                {"kind": "draw", "cause": "NoPipeline", "format": "n/a", "count": 3},
            ]})
            report = (Path(directory) / "report.md").read_text()
            self.assertIn("rendering: failed (3 skipped operations, 4 null images); "
                          "FPS does not demonstrate a rendering improvement", report.splitlines()[1])
            self.assertEqual(report.count("3 skipped operations, 4 null images"), 1)
            self.assertIn("failure x4: null-image | incompatible view | R8G8B8A8Unorm as R32Uint", report)
            self.assertIn("failure x3: draw | NoPipeline | n/a", report)
            headline = next(item["summary"] for item in summary["worst"] if item["frame"] == 2)
            self.assertIn("65 % tables", headline)
            self.assertIn("61000 table slots", headline)
            self.assertIn("3 skipped operations failed (draw 00000000000000cc: NoPipeline)", headline)
            self.assertIn("4 null image binds failed (other 00000000000000ee: incompatible view R8G8B8A8Unorm as R32Uint)", headline)
            self.assertIn("1 blocking compile", headline)
            self.assertIn("graphics-link generic-unbound:ps", headline)
            self.assertIn("2 submits (2 flush)", headline)
            self.assertTrue((Path(directory) / "report.md").exists())
            self.assertEqual(summary["gpu_ms"]["samples"], 1)
            self.assertEqual(summary["gpu_ms"]["detailed_frames"], 1)
            self.assertEqual(summary["gpu_ms"]["top"][0], ["dispatch 00000000000000dd", 7.0, 3])
            self.assertEqual(summary["totals"]["waits"]["execute.wait_gpu"]["in"], {"readback": 3990.0})
            self.assertEqual(summary["totals"]["submits_by"], {"flush": 6})
            self.assertIn("execute", summary["totals"]["by_thread"])
            self.assertGreater(summary["stage_shares"]["wait_gpu"], 0.9)
            self.assertIn("where the frames went, by thread", result.stdout)
            ElementTree.parse(Path(directory) / "flame.svg")
            folded = (Path(directory) / "frames.folded").read_text().splitlines()
            self.assertIn("execute;wait_gpu 3990000", folded)

    def test_game_translations_are_summed_next_to_the_compiles(self):
        with tempfile.TemporaryDirectory() as directory:
            lines = [META,
                     frame(1, 30.0, {"dispatch": 30.0}),
                     frame(2, 5600.0, {"dispatch": 5600.0}),
                     frame(3, 6100.0, {"dispatch": 6100.0})]
            lines[1]["compiles"].pop("translations", None)
            lines[2]["compiles"].update({"translations": 1, "translate_ms": 5590.25})
            lines[3]["compiles"].update({"translations": 2, "translate_ms": 6080.5})
            write(directory, lines)
            result = run_tool(directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            summary = json.loads((Path(directory) / "summary.json").read_text())
            self.assertEqual(summary["compiles"], {"background": 3, "driver_ms": 6.0, "words": 900,
                                                   "translations": 3, "translate_ms": 11670.75})
            report = (Path(directory) / "report.md").read_text()
            self.assertIn("DEFECT: 3 shader translations in the game (11670.75 ms)", report)
            self.assertIn("translations 3 (11670.75 ms)", result.stdout)

    def test_runs_without_translations_count_none(self):
        summary = frame_profile.summarize(META["meta"], [frame(1, 10.0, {"dispatch": 10.0})])
        self.assertEqual(summary["compiles"]["translations"], 0)
        self.assertEqual(summary["compiles"]["translate_ms"], 0.0)

    def test_rendering_failures_include_overflow_and_unpresented_frames(self):
        for key in ("skipped", "null_images"):
            for source in ("overflow", "tally", "counter"):
                with self.subTest(key=key, source=source):
                    line = frame(1, 10.0, {"dispatch": 10.0}, partial=True)
                    if source == "overflow":
                        line[f"{key}_more"] = 2
                    elif source == "tally":
                        line[key] = [{"op": "draw", "shader": "00000000000000cc", "cause": "missing", "n": 2}]
                        line["counts"][key] = 2
                    else:
                        line["counts"][key] = 2
                    summary = frame_profile.summarize(META["meta"], [line])
                    self.assertTrue(summary["check"]["ok"])
                    self.assertEqual(summary["rendering"], {"status": "failed", "failure_frames": [1]})
                    self.assertEqual(summary["events"][key], 2)

    def test_compute_compile_defects_fail_the_verdict_with_their_programs(self):
        with tempfile.TemporaryDirectory() as directory:
            cause = "DEFECT: compute pipeline compiled after startup"
            lines = [META, frame(1, 10.0, {"dispatch": 10.0}), frame(2, 10.0, {"dispatch": 10.0}),
                     frame(3, 10.0, {"dispatch": 10.0})]
            lines[1]["defects"] = [{"op": "dispatch", "shader": "00000000000000aa", "cause": cause, "n": 2},
                                   {"op": "dispatch", "shader": "00000000000000bb", "cause": cause, "n": 1}]
            lines[1]["defects_more"] = 0
            lines[3]["defects"] = [{"op": "dispatch", "shader": "00000000000000aa", "cause": cause, "n": 1}]
            lines[3]["defects_more"] = 1
            write(directory, lines)
            result = run_tool(directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            summary = json.loads((Path(directory) / "summary.json").read_text())
            self.assertEqual(summary["rendering"], {"status": "failed", "failure_frames": [1, 3]})
            self.assertEqual(summary["events"]["defects"], 5)
            self.assertEqual(summary["events"]["skipped"], 0)
            self.assertEqual(summary["compute_compile_defects"],
                             {"count": 5, "programs": ["00000000000000aa", "00000000000000bb"]})
            self.assertIn({"kind": "compute-compile", "cause": cause, "format": "00000000000000aa", "count": 3},
                          summary["failures"]["causes"])
            self.assertIn({"kind": "compute-compile", "cause": "detail-unavailable", "format": "n/a", "count": 1},
                          summary["failures"]["causes"])
            first = result.stdout.splitlines()[0]
            self.assertIn("rendering: failed (0 skipped operations, 0 null images, 5 compute compiles after startup)", first)
            self.assertIn("DEFECT: 5 compute pipeline compiles after startup, programs 00000000000000aa, 00000000000000bb",
                          result.stdout)
            headline = next(item["summary"] for item in summary["worst"] if item["frame"] == 1)
            self.assertIn("3 compute compiles after startup (dispatch 00000000000000aa: " + cause + ")", headline)
        line = frame(1, 10.0, {"dispatch": 10.0})
        line["counts"]["compute_compile_defects"] = 2
        meta = {**META["meta"], "counts": META["meta"]["counts"] + ["compute_compile_defects"]}
        summary = frame_profile.summarize(meta, [line])
        self.assertEqual(summary["rendering"], {"status": "failed", "failure_frames": [1]})
        self.assertEqual(summary["totals"]["counts"]["compute_compile_defects"], 2)
        self.assertEqual(summary["compute_compile_defects"], {"count": 2, "programs": []})

    def test_graphics_compile_defects_fail_the_verdict_apart_from_compute(self):
        with tempfile.TemporaryDirectory() as directory:
            fs = "DEFECT: graphics fs compiled after the first draw"
            compute = "DEFECT: compute pipeline compiled after startup"
            defect_counts = ["compute_compile_defects", "graphics_compile_defects"]
            lines = [{"meta": {**META["meta"], "counts": META["meta"]["counts"] + defect_counts}},
                     frame(1, 10.0, {"dispatch": 10.0}), frame(2, 10.0, {"dispatch": 10.0}), frame(3, 10.0, {"dispatch": 10.0})]
            for line in lines[1:]:
                line["counts"].update(dict.fromkeys(defect_counts, 0))
            lines[1]["defects"] = [{"op": "draw", "shader": "00000000000000cc", "cause": fs, "n": 2},
                                   {"op": "dispatch", "shader": "00000000000000aa", "cause": compute, "n": 1}]
            lines[1]["defects_more"] = 0
            lines[1]["counts"]["graphics_compile_defects"] = 3
            lines[1]["counts"]["compute_compile_defects"] = 1
            lines[3]["defects"] = [{"op": "draw", "shader": "00000000000000dd", "cause": fs, "n": 1}]
            lines[3]["defects_more"] = 0
            lines[3]["counts"]["graphics_compile_defects"] = 1
            write(directory, lines)
            result = run_tool(directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            summary = json.loads((Path(directory) / "summary.json").read_text())
            self.assertEqual(summary["rendering"], {"status": "failed", "failure_frames": [1, 3]})
            self.assertEqual(summary["events"]["graphics_defects"], 4)
            self.assertEqual(summary["events"]["defects"], 1)
            self.assertEqual(summary["events"]["skipped"], 0)
            self.assertEqual(summary["graphics_compile_defects"],
                             {"count": 4, "programs": ["00000000000000cc", "00000000000000dd"]})
            self.assertEqual(summary["compute_compile_defects"], {"count": 1, "programs": ["00000000000000aa"]})
            self.assertIn({"kind": "graphics-compile", "cause": "detail-unavailable", "format": "n/a", "count": 1},
                          summary["failures"]["causes"])
            first = result.stdout.splitlines()[0]
            self.assertIn("rendering: failed (0 skipped operations, 0 null images, 1 compute compiles after startup, "
                          "4 graphics compiles after the first draw)", first)
            self.assertIn("DEFECT: 4 graphics compiles after the first draw, programs 00000000000000cc, 00000000000000dd",
                          result.stdout)
            headline = next(item["summary"] for item in summary["worst"] if item["frame"] == 1)
            self.assertIn("3 graphics compiles after the first draw (draw 00000000000000cc: " + fs + ")", headline)
            self.assertIn("1 compute compiles after startup (dispatch 00000000000000aa: " + compute + ")", headline)
        line = frame(1, 10.0, {"dispatch": 10.0})
        line["counts"]["graphics_compile_defects"] = 2
        meta = {**META["meta"], "counts": META["meta"]["counts"] + ["graphics_compile_defects"]}
        summary = frame_profile.summarize(meta, [line])
        self.assertEqual(summary["rendering"], {"status": "failed", "failure_frames": [1]})
        self.assertEqual(summary["totals"]["counts"]["graphics_compile_defects"], 2)
        self.assertEqual(summary["graphics_compile_defects"], {"count": 2, "programs": []})
        self.assertEqual(summary["compute_compile_defects"], {"count": 0, "programs": []})

    def test_rendering_status_distinguishes_missing_evidence_and_fallbacks(self):
        line = frame(1, 10.0, {"dispatch": 10.0})
        line["fallbacks_more"] = 2
        for lines, status in (([], "unverified"), ([line], "no_failures_observed"),
                              ([frame(1, 10.0, {"dispatch": 10.0}, partial=True)], "unverified")):
            with self.subTest(status=status, frames=len(lines)):
                summary = frame_profile.summarize(META["meta"], lines)
                self.assertEqual(summary["rendering"], {"status": status, "failure_frames": []})

    def test_draws_without_a_framebuffer_are_not_a_failure(self):
        meta = {"meta": {**META["meta"], "counts": ["dispatches", "draws", "unbound_draws"]}}
        line = frame(1, 10.0, {"dispatch": 10.0})
        line["counts"]["unbound_draws"] = 46956
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "frames.jsonl"
            path.write_text(json.dumps(meta) + "\n" + json.dumps(line) + "\n", encoding="utf-8")
            result = run_tool(directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            summary = json.loads((Path(directory) / "summary.json").read_text())
            self.assertEqual(summary["rendering"], {"status": "no_failures_observed", "failure_frames": []})
            report = (Path(directory) / "report.md").read_text()
            self.assertNotIn("rendering: failed", report)
            self.assertIn("46956 draws without a bound framebuffer or pixel shader (not failures", report)

    def test_legacy_null_notice_counts_once_and_shutdown_skip_retains_provenance(self):
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            bad = frame(3, 10.0, {"dispatch": 10.0})
            null = {"op": "other", "shader": "0000000000000000", "n": 2}
            bad["null_images"] = [{**null, "cause": "conversion declined", "detail": "R16Unorm as R16Unorm"}]
            bad["fallbacks"] = [{**null, "cause": "bindless table texture bound as null image"}]
            bad["skipped"] = [{**null, "op": "draw", "cause": "unknown", "n": 4}]
            earlier = frame(1, 10.0, {"dispatch": 10.0})
            earlier["skipped"] = [{**null, "op": "draw", "cause": "unknown", "n": 1}]
            clean = frame(2, 10.0, {"dispatch": 10.0})
            partial = frame(3, 5.0, {"dispatch": 5.0}, partial=True)
            path = write(directory, [META, earlier, clean, partial, bad])
            (directory / "autopilot.log").write_text("2020-01-01T00:00:00Z arrêt (SIGTERM)\n")
            (directory / "stderr.log").write_text("[kyty] GPU teardown: device idle\n")
            meta, lines = frame_profile.load(path)
            summary = frame_profile.summarize(meta, lines)
            self.assertEqual(summary["events"]["fallbacks"], 0)
            self.assertEqual(summary["failures"], {"total": 7, "causes": [
                {"kind": "draw", "cause": "compile-cancelled (inferred)", "format": "n/a", "count": 4},
                {"kind": "null-image", "cause": "conversion declined", "format": "R16Unorm as R16Unorm", "count": 2},
                {"kind": "draw", "cause": "cause-unrecorded", "format": "n/a", "count": 1},
            ]})

    def test_reads_the_rotated_file_first(self):
        with tempfile.TemporaryDirectory() as directory:
            older = Path(directory) / "frames.1.jsonl"
            older.write_text(json.dumps(META) + "\n" + json.dumps(frame(1, 10.0, {"dispatch": 10.0})) + "\n")
            write(directory, [META, frame(2, 12.0, {"dispatch": 12.0})])
            meta, lines = frame_profile.load(Path(directory) / "frames.jsonl")
            self.assertEqual([line["frame"] for line in lines], [1, 2])

    def test_reads_a_version_2_run(self):
        with tempfile.TemporaryDirectory() as directory:
            old = frame(1, 10.0, {"dispatch": 10.0})
            for key in ("by_thread", "waits", "submits_by", "gpu", "null_images", "null_images_more"):
                del old[key]
            old["side"] = {"record": {"submit": 1.0}}
            meta = json.loads(json.dumps(META))
            meta["meta"]["version"] = 2
            write(directory, [meta, old])
            result = run_tool(directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            summary = json.loads((Path(directory) / "summary.json").read_text())
            self.assertIn("record", summary["totals"]["by_thread"])
            self.assertEqual(summary["rendering"], {"status": "unverified", "failure_frames": []})

    def test_rejects_a_bad_line(self):
        with tempfile.TemporaryDirectory() as directory:
            bad = frame(1, 10.0, {"dispatch": 10.0})
            del bad["counts"]
            write(directory, [META, bad])
            result = run_tool(directory)
            self.assertEqual(result.returncode, 1)
            self.assertIn("counts", result.stderr)

    def test_rejects_an_unknown_wait(self):
        with tempfile.TemporaryDirectory() as directory:
            bad = frame(1, 10.0, {"dispatch": 10.0})
            bad["waits"]["execute"] = {"wait_forever": {"ms": 1.0, "n": 1, "in": {}}}
            write(directory, [META, bad])
            result = run_tool(directory)
            self.assertEqual(result.returncode, 1)
            self.assertIn("wait_forever", result.stderr)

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
            native = ElementTree.parse(Path(directory) / "flame.svg").getroot()
            self.assertTrue(native.tag.endswith("svg"))
            self.assertIn("wait_gpu", (Path(directory) / "flame.svg").read_text())
            self.assertIn("frames in", (Path(directory) / "report.md").read_text())
            native_stacks = {}
            for text in (Path(directory) / "frames.folded").read_text().splitlines():
                path, value = text.rsplit(" ", 1)
                native_stacks[path] = int(value)
            python_stacks = frame_profile.folded(lines)
            self.assertEqual(sorted(native_stacks), sorted(python_stacks))
            for path, value in python_stacks.items():
                self.assertAlmostEqual(native_stacks[path], value, delta=60, msg=path)
            self.assertEqual(meta["partial_ms"], 300)
            self.assertEqual(meta["version"], 3)
            self.assertIn("wait_gpu", meta["waits"])
            self.assertIn("readback", meta["contexts"])
            full = [line for line in lines if not line.get("partial")]
            partial = [line for line in lines if line.get("partial")]
            self.assertEqual([line["frame"] for line in full], list(range(1, 25)))
            stuck = [line for line in partial if line["frame"] == 11]
            waiting = [line for line in partial if line["frame"] == 12]
            self.assertGreaterEqual(len(stuck), 2)
            self.assertGreaterEqual(len(waiting), 1)
            self.assertEqual(len(partial), len(stuck) + len(waiting))
            walls = [line["wall_ms"] for line in stuck]
            self.assertEqual(walls, sorted(walls))
            self.assertGreater(stuck[-1]["stages"].get("tables", 0), 0.5 * stuck[-1]["wall_ms"])
            self.assertEqual(stuck[-1]["open_op"]["op"], "dispatch")
            self.assertGreater(stuck[-1]["open_op"]["ms"], 300)
            self.assertEqual(stuck[-1]["now"]["execute"]["at"], "execute;dispatch;prepare_bindings;tables")
            self.assertEqual(waiting[-1]["now"]["execute"]["at"], "execute;readback;wait_gpu")
            self.assertGreater(waiting[-1]["now"]["execute"]["ms"], 250)
            self.assertGreater(waiting[-1]["waits"]["execute"]["wait_gpu"]["in"]["readback"], 250)
            for line in full:
                self.assertEqual(line["stage_thread"], "execute")
                total = sum(line["stages"].values())
                self.assertLess(abs(total - line["wall_ms"]), 0.1 * line["wall_ms"], line)
                self.assertIn("record", line["threads"])
                self.assertIn("record", line["by_thread"])
                if line["by_thread"]["record"]["wall"].get("vk_submit", 0) > 0:
                    self.assertIn("vk_submit", line["waits"].get("record", {}), line["frame"])
            self.assertTrue(any(line["by_thread"]["record"]["wall"].get("vk_submit", 0) > 0 for line in full))
            first = full[0]
            self.assertIsNone(first["gpu_ms"])
            self.assertEqual(first["counts"]["dispatches"], 4)
            self.assertEqual(first["counts"]["table_slots_resolved"], 400)
            self.assertEqual(first["counts"]["descriptors_written"], 20)
            self.assertEqual(first["counts"]["null_images"], 3)
            self.assertEqual(first["counts"]["compute_compile_defects"], 1)
            self.assertEqual(first["counts"]["graphics_compile_defects"], 1)
            self.assertCountEqual(first["defects"], [
                {"op": "dispatch", "shader": "00000000000000aa", "cause": "DEFECT: compute pipeline compiled after startup",
                 "n": 1},
                {"op": "draw", "shader": "00000000000000bb", "cause": "DEFECT: graphics fs compiled after the first draw",
                 "n": 1}])
            self.assertEqual(first["counts"]["host_import_queries"], 2)
            self.assertEqual(first["counts"]["host_import_requested_bytes"], 128 << 20)
            self.assertEqual(first["counts"]["host_import_fallbacks"], 1)
            self.assertEqual(first["counts"]["host_import_fallback_bytes"], 64 << 20)
            if sys.platform in ("linux", "win32"):
                self.assertIsInstance(first["memory"]["rss_mib"], int)
            if sys.platform == "win32":
                self.assertIsInstance(first["memory"]["private_commit_mib"], int)
            self.assertGreater(first["stages"]["tables"], 3.0)
            self.assertGreater(first["stages"]["idle"], 1.5)
            self.assertIn("execute;dispatch;prepare_bindings;tables", first["paths"])
            self.assertIn("record;replay;submit;vk_submit", first["paths"])
            self.assertEqual(first["waits"]["execute"]["wait_gpu"]["n"], 1)
            self.assertGreater(first["waits"]["execute"]["wait_gpu"]["in"]["readback"], 2.5)
            self.assertEqual(first["submits_by"], {"flip": 2, "readback": 1})
            self.assertEqual(len(first["ops"]), 4)
            self.assertEqual(first["ops"][0]["op"], "dispatch")
            self.assertEqual(first["ops"][0]["shader"], "0000000000001234")
            self.assertEqual(first["ops"][0]["slots"], 100)
            self.assertEqual(first["ops"][0]["descriptors"], 5)
            self.assertGreater(first["ops"][0]["us"], 1000)
            self.assertEqual(first["game"]["submits"], 1)
            self.assertEqual(first["stalls"][0]["cause"], "compute-wait generic-unbound:cs")
            self.assertEqual(first["counts"]["skipped"], 3)
            self.assertEqual(first["counts"]["unbound_draws"], 5)
            self.assertEqual(first["skipped"], [
                {"op": "draw", "shader": "0000000000000077", "cause": "no-pipeline",
                 "status": "failure", "format": "n/a", "n": 2},
                {"op": "dispatch", "shader": "0000000000000078", "cause": "compile-cancelled",
                 "status": "failure", "format": "n/a", "n": 1},
            ])
            self.assertEqual(first["fallbacks"][0]["n"], 5000)
            self.assertEqual(first["fallbacks_more"], 0)
            self.assertEqual(first["null_images"], [{"op": "other", "shader": "0000000000000099", "cause": "incompatible view",
                                                     "detail": "R8G8B8A8Unorm as R32Uint",
                                                     "status": "failure", "format": "R8G8B8A8Unorm as R32Uint", "n": 3}])
            self.assertNotIn("events_lost", first)
            self.assertTrue(all(not line["fallbacks"] for line in full[1:]))
            detailed, plain = full[1]["gpu"], full[2]["gpu"]
            self.assertEqual(full[1]["gpu_ms"], 5.0)
            self.assertTrue(detailed["detailed"])
            self.assertEqual(detailed["top"], [{"op": "dispatch", "shader": "000000000000abcd", "ms": 3.5, "n": 2}])
            self.assertEqual(detailed["idle_ms"], 1.0)
            self.assertFalse(plain["detailed"])
            self.assertNotIn("top", plain)
            self.assertEqual(full[-1]["gpu_missing"], "timeout")
            self.assertGreater(full[10]["wall_ms"], 1000)
            self.assertGreater(full[10]["stages"]["tables"], 1000)
            churn = [line for line in full if line["frame"] in range(13, 23)]
            self.assertEqual([line["counts"]["game_submits"] for line in churn], [30] * 10)
            self.assertTrue(all(line["by_thread"]["other"]["n"] == 30 for line in churn))
            self.assertTrue(all(line["waits"]["other"]["wait_flip"]["n"] == 30 for line in churn))
            resolve = full[22]["by_thread"]["resolve"]
            self.assertEqual(resolve["n"], 1)
            self.assertGreater(resolve["wall"]["resolve"], 2.5)
            self.assertEqual(full[22]["counts"]["callbacks"], 1)
            tool = run_tool(directory)
            self.assertEqual(tool.returncode, 0, tool.stderr)
            summary = json.loads((Path(directory) / "summary.json").read_text())
            self.assertTrue(summary["check"]["ok"], summary["check"])
            self.assertEqual(summary["worst"][0]["frame"], 11)
            self.assertFalse(summary["worst"][0]["partial"])
            self.assertIn("execute.wait_gpu", summary["totals"]["waits"])
            ElementTree.parse(Path(directory) / "flame.svg")


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        BINARY = sys.argv.pop(1)
    unittest.main()
