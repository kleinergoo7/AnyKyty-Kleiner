import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock


SPEC = importlib.util.spec_from_file_location("frame_live", Path(__file__).resolve().parents[1] / "frame-live.py")
frame_live = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(frame_live)


def record(number, when=None, wall=33, **fields):
    return {"frame": number, "t": number if when is None else when, "wall_ms": wall, **fields}


def jsonl(value):
    return json.dumps(value, ensure_ascii=False).encode("utf-8") + b"\n"


class FrameTailTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name) / "frames.jsonl"
        self.archive = self.path.with_suffix(".1.jsonl")
        self.tail = frame_live.FrameTail(self.path)
        self.feed = frame_live.FrameFeed()

    def append(self, data):
        with self.path.open("ab") as stream:
            stream.write(data)

    def poll(self):
        records = list(self.tail.poll())
        for line in records:
            self.feed.add(line)
        return records

    def test_parses_metadata_and_complete_records(self):
        self.assertEqual(self.poll(), [])
        meta = {"meta": {"version": 3, "gpu_every": 0}}
        frame = record(1)
        malformed = b'null\n[1,2]\n{broken}\n\xff\n{"frame":2,"t":NaN,"wall_ms":33}\n'
        self.append(jsonl(meta) + malformed + jsonl(frame).replace(b"\n", b"\r\n"))
        self.assertEqual(self.poll(), [meta, frame])
        self.assertEqual(self.poll(), [])
        self.assertEqual(self.feed.snapshot(self.tail.mtime).gpu_every, 0)

    def test_retains_an_incomplete_line_and_supersedes_partial_frame(self):
        partial = record(2, when=3, wall=2000, partial=True, now={"execute": {"at": "execute;dépôt", "ms": 250}})
        encoded = jsonl(partial)
        split = encoded.index("é".encode()) + 1
        self.append(jsonl(record(1)) + encoded[:split])
        self.assertEqual(self.poll(), [record(1)])
        self.assertEqual(self.poll(), [])
        self.append(encoded[split:-1])
        self.assertEqual(self.poll(), [])
        self.append(b"\n")
        self.assertEqual(self.poll(), [partial])
        update = record(2, when=5, wall=4000, partial=True)
        self.append(jsonl(update))
        self.assertEqual(self.poll(), [update])
        view = self.feed.snapshot(self.tail.mtime)
        self.assertEqual(view.count, 1)
        self.assertEqual(view.worst[0], update)
        self.assertIn("4.0 s without presenting", frame_live.explain_frame(view.latest))

        presented = record(2, when=6, wall=5000)
        self.append(jsonl(presented))
        self.assertEqual(self.poll(), [presented])
        view = self.feed.snapshot(self.tail.mtime)
        self.assertEqual(view.count, 2)
        self.assertEqual(view.points, (frame_live.FramePoint(1, 33, False), frame_live.FramePoint(6, 5000, False)))
        self.assertEqual(view.worst, (presented, record(1)))

    def test_drains_unread_archive_bytes_during_rotation(self):
        self.append(jsonl(record(1)))
        self.assertEqual(self.poll(), [record(1)])
        self.append(jsonl(record(2)) + b'{"frame":3,')
        self.path.replace(self.archive)
        self.path.write_bytes(jsonl({"meta": {"version": 3}}) + jsonl(record(3)))
        self.assertEqual(self.poll(), [record(2), {"meta": {"version": 3}}, record(3)])
        self.assertEqual(self.poll(), [])
        self.assertEqual(self.feed.count, 3)

        self.path.replace(self.archive)
        self.assertEqual(self.poll(), [])
        self.path.write_bytes(jsonl(record(4)))
        self.assertEqual(self.poll(), [record(4)])
        self.assertEqual(self.feed.count, 4)

    def test_open_viewer_handle_allows_the_active_log_to_be_renamed(self):
        data = jsonl(record(1))
        self.path.write_bytes(data)
        with frame_live.open_trace(self.path) as stream:
            self.path.replace(self.archive)
            self.assertEqual(stream.read(), data)
        self.assertEqual(self.archive.read_bytes(), data)

    def test_loads_archive_first_and_resets_on_a_new_session(self):
        self.archive.write_bytes(jsonl(record(9, wall=5000)))
        self.path.write_bytes(jsonl(record(10)))
        self.assertEqual(self.poll(), [record(9, wall=5000), record(10)])
        self.path.write_bytes(jsonl(record(1)))
        self.assertEqual(self.poll(), [record(1)])
        view = self.feed.snapshot(self.tail.mtime)
        self.assertEqual(view.count, 1)
        self.assertEqual(view.worst, (record(1),))

    def test_chart_window_and_worst_frames_survive_a_long_stall(self):
        self.append(b"".join(jsonl(record(i, wall=10 * i)) for i in range(1, 8)))
        self.append(jsonl(record(8, when=80, wall=80000, partial=True)))
        self.poll()
        view = self.feed.snapshot(self.tail.mtime)
        self.assertEqual(view.points, (frame_live.FramePoint(80, 80000, True),))
        self.assertEqual([item["frame"] for item in view.worst], [8, 7, 6, 5, 4])
        self.assertGreater(view.fps, 0)

    def test_present_racing_a_partial_sample_preserves_history(self):
        self.append(jsonl(record(1)) + jsonl(record(3, when=3, wall=2000, partial=True))
                    + jsonl(record(2, when=2.999, wall=2000)))
        self.poll()
        view = self.feed.snapshot(self.tail.mtime)
        self.assertEqual(view.count, 2)
        self.assertEqual(view.latest["frame"], 2)
        self.assertEqual([point.t for point in view.points], [1, 2.999])

    def test_explanation_uses_stage_wait_context_and_counts(self):
        line = record(7, wall=200, stages={"idle": 150, "prepare_bindings": 50},
                      waits={"execute": {"wait_gpu": {"ms": 30, "n": 2, "in": {"readback": 30}}}},
                      null_images_more=2)
        actual = frame_live.explain_frame(line)
        self.assertIn("spent 25% of the frame in prepare bindings", actual)
        self.assertIn("waited 30.0 ms for the GPU during readback", actual)
        self.assertIn("logged 2 null images", actual)

    def test_process_watcher_observes_exit(self):
        with subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"]) as process:
            with frame_live.watch_process(process.pid) as alive:
                try:
                    self.assertTrue(alive())
                finally:
                    process.terminate()
                    process.wait(timeout=10)
                self.assertFalse(alive())


class PublishedViews(frame_live.LatestView):
    def __init__(self):
        super().__init__()
        self.frames = []
        self.published = threading.Condition()

    def put(self, view):
        super().put(view)
        with self.published:
            self.frames.append(view.latest["frame"] if view.latest else None)
            self.published.notify_all()

    def wait_for(self, frame):
        with self.published:
            return self.published.wait_for(lambda: frame in self.frames, timeout=10)


class ReaderHandOffTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.path = Path(temporary.name) / "frames.jsonl"
        patch = mock.patch.object(frame_live, "REFRESH_MS", 10)
        patch.start()
        self.addCleanup(patch.stop)
        self.updates = PublishedViews()
        self.stop = threading.Event()
        self.reader = threading.Thread(target=frame_live.read_frames, args=(self.path, self.updates, self.stop),
                                       daemon=True)
        self.addCleanup(self.reader.join, 5)
        self.addCleanup(self.stop.set)
        self.reader.start()

    def write_batches(self, batches, size=10):
        for batch in range(batches):
            first = batch * size + 1
            with self.path.open("ab") as stream:
                stream.write(b"".join(jsonl(record(frame)) for frame in range(first, first + size)))
            self.assertTrue(self.updates.wait_for(first + size - 1))
        return batches * size

    def window(self, alive=lambda: True):
        window = frame_live.LiveWindow.__new__(frame_live.LiveWindow)
        window.updates, window.stop, window.alive, window.view = self.updates, self.stop, alive, None
        window.root, window.status, window.render = mock.Mock(), None, mock.Mock()
        window.pending = False
        return window

    def assert_reader_ends(self):
        self.reader.join(5)
        self.assertFalse(self.reader.is_alive())

    def test_stalled_viewer_keeps_only_the_newest_snapshot(self):
        newest = self.write_batches(3)
        self.assertGreaterEqual(len(self.updates.frames), 3)
        view = self.updates.take()
        self.assertEqual(view.latest["frame"], newest)
        self.assertEqual(view.count, newest)
        self.assertIsNone(self.updates.take())
        self.stop.set()
        self.assert_reader_ends()

    def test_refresh_after_a_stall_shows_the_latest_lines(self):
        window = self.window()
        newest = self.write_batches(3)
        window.refresh()
        window.render.assert_called_once()
        view = window.render.call_args.args[0]
        self.assertIs(window.view, view)
        self.assertEqual(view.latest["frame"], newest)
        self.assertEqual(view.points[-1], frame_live.FramePoint(newest, 33, False))
        self.assertEqual(window.status, (f"Live · {newest} frames", frame_live.GREEN))
        window.root.after_idle.assert_called_once_with(window.redraw)
        window.root.after.assert_called_with(frame_live.REFRESH_MS, window.refresh)

        window.refresh()
        window.render.assert_called_once()
        self.assertIs(window.view, view)

    def test_viewer_closes_and_reader_ends_when_the_title_exits(self):
        with subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"]) as process:
            with frame_live.watch_process(process.pid) as alive:
                window = self.window(alive)
                try:
                    self.write_batches(1)
                    window.refresh()
                    window.root.destroy.assert_not_called()
                    self.assertFalse(self.stop.is_set())
                finally:
                    process.terminate()
                    process.wait(timeout=10)
                window.refresh()
        self.assertTrue(self.stop.is_set())
        window.root.destroy.assert_called_once_with()
        self.assertEqual(window.root.after.call_count, 1)
        self.assert_reader_ends()


PROFILE_SPEC = importlib.util.spec_from_file_location("frame_profile_tool", Path(__file__).resolve().parents[1] / "frame-profile.py")
frame_profile = importlib.util.module_from_spec(PROFILE_SPEC)
PROFILE_SPEC.loader.exec_module(frame_profile)


def full_record(number, when, wall, **fields):
    line = record(number, when=when, wall=wall, stage_thread="execute", gpu_ms=wall / 2,
                  threads={"execute": wall / 2}, stages={"dispatch": wall * 0.6, "idle": wall * 0.4},
                  by_thread={"execute": {"n": 1, "cpu": wall / 2, "wall": {"dispatch": wall * 0.6, "idle": wall * 0.4}},
                             "compile": {"n": 4, "cpu": wall, "wall": {}}},
                  waits={"execute": {"wait_gpu": {"ms": wall * 0.2, "n": 1, "in": {"readback": wall * 0.2}}}},
                  submits_by={"flush": 3, "label": 2, "eop": 1, "flip": 1}, counts={"dispatches": 2, "submits": 7},
                  paths={"execute;dispatch": wall * 0.6, "execute;idle": wall * 0.4}, gpu=None,
                  compiles={"background": 0, "driver_ms": 0.0, "words": 0}, game={"submits": 1, "flips": 1},
                  memory={"rss_mib": 900, "vram_mib": 4000, "vram_budget_mib": 15000, "mirror_mib": 10, "pipelines": 40,
                          "mirror_bound_mib": 0.0, "mirror_unbound_mib": 0.0},
                  stalls=[], stalls_more=0, stall_ms=0.0, skipped=[], skipped_more=0, fallbacks=[], fallbacks_more=0,
                  null_images=[], null_images_more=0, ops=[])
    line.update(fields)
    return line


class DisplayedNumbers(unittest.TestCase):
    def test_a_zero_shader_shows_only_its_kind(self):
        self.assertEqual(frame_live.op_name("draw", "0000000000000000"), "draw")
        self.assertEqual(frame_live.op_name("copy", ""), "copy")
        self.assertEqual(frame_live.op_name("draw", "1aae1e1b31660ca6"), "draw 1aae1e1b31660ca6")
        line = record(5, wall=2000, partial=True, open_op={"op": "dispatch", "shader": "0000000000000000", "ms": 678.671})
        self.assertIn("A dispatch has been open for 678.7 ms.", frame_live.explain_frame(line))

    def test_units_keep_one_decimal(self):
        self.assertEqual([frame_live.human_ms(ms) for ms in (0.04, 132.4, 999.94, 999.96, 1742.885, 28124.053)],
                         ["0.0 ms", "132.4 ms", "999.9 ms", "1.0 s", "1.7 s", "28.1 s"])

    def test_frame_rate_counts_only_frames_that_started_in_the_window(self):
        feed = frame_live.FrameFeed()
        for number, when, wall in ((523, 42.603, 340.082), (524, 53.094, 10491.262), (525, 54.602, 1507.757),
                                   (526, 56.15, 1548.087), (527, 58.002, 1851.805)):
            feed.add(record(number, when=when, wall=wall))
        feed.add(record(528, when=60.005, wall=2003.566, partial=True))
        view = feed.snapshot(None)
        self.assertAlmostEqual(view.fps, 3000 / (1507.757 + 1548.087 + 1851.805))
        self.assertEqual(f"{view.fps:.1f}", "0.6")
        feed = frame_live.FrameFeed()
        feed.add(record(1, when=30.0, wall=28000.0))
        self.assertAlmostEqual(feed.snapshot(None).fps, 1000 / 28000.0)

    def test_current_places_skip_idle_and_time_outside_stages(self):
        line = record(1, now={"guest": {"at": "guest;wait_label", "ms": 0.589},
                              "execute": {"at": "execute;dispatch;pipeline_lookup;compile_wait", "ms": 638.845},
                              "resolve": {"at": "resolve;idle", "ms": 695.683},
                              "submit_ahead": {"at": "submit_ahead", "ms": 50277.171},
                              "mirror": {"at": "mirror;other", "ms": 693.783}})
        self.assertEqual(frame_live.current_places(line),
                         [(638.845, "execute", ["dispatch", "pipeline_lookup", "compile_wait"]), (0.589, "guest", ["wait_label"])])

    def test_human_labels_replace_raw_names(self):
        self.assertEqual([frame_live.thread_label(kind) for kind in ("guest", "submit_ahead", "other", "execute")],
                         ["command processor", "submit ahead", "game threads", "execute"])
        self.assertEqual([frame_live.stage_label(stage) for stage in ("wait_label", "vk_submit", "compile_wait", "image_heap")],
                         ["label wait", "queue submit", "compile wait", "image heap"])
        line = full_record(3, 1.0, 40.0)
        self.assertEqual(frame_live.submit_line(line), "7 queue submits · flush 3 · label 2 · eop 1 · 1 other")
        self.assertEqual(frame_live.frame_line(line), "Frame 3 · 40.0 ms · dispatch 60% · GPU wait in execute 8.0 ms")

    def test_run_header_matches_the_full_report(self):
        lines = [{"meta": {"version": 3, "gpu_every": 30, "partial_ms": 2000, "stages": ["dispatch", "idle"],
                           "waits": ["wait_gpu"], "contexts": ["readback"], "counts": ["dispatches", "submits"],
                           "threads": ["execute", "compile"]}}]
        when = 0.0
        for number, wall in enumerate((33.0, 34.0, 120.0, 33.5, 2500.0, 33.2, 40.0), start=1):
            when += wall / 1000
            lines.append(full_record(number, round(when, 3), wall))
        lines.append(full_record(8, round(when + 2.0, 3), 2000.0, partial=True, gpu_ms=None))
        feed = frame_live.FrameFeed()
        for line in lines:
            feed.add(line)
        stats = feed.snapshot(None).run
        summary = frame_profile.summarize(lines[0]["meta"], lines[1:])
        self.assertEqual(stats.frames, summary["frames"])
        self.assertEqual(stats.open_frames, len(summary["unpresented_frames"]))
        self.assertAlmostEqual(stats.median_ms, summary["wall_ms"]["p50"], places=3)
        self.assertAlmostEqual(stats.p90_ms, summary["wall_ms"]["p90"], places=3)
        self.assertAlmostEqual(stats.seconds, summary["seconds"], places=3)
        self.assertAlmostEqual(stats.fps, summary["fps"], places=2)
        self.assertAlmostEqual(stats.gpu_busy, summary["gpu_ms"]["mean"] / summary["wall_ms"]["mean"], places=4)
        self.assertEqual(stats.text(), "7 frames (+1 not presented) · median 34.0 ms · p90 1.1 s · 1.5 fps · run 4.8 s · GPU busy 50.0 %")

    def test_replay_follows_the_recorded_pace(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "frames.jsonl"
            path.write_bytes(jsonl({"meta": {"version": 3, "gpu_every": 30}}) +
                             b"".join(jsonl(record(number, when=10.0 + number)) for number in range(1, 6)))
            now = [0.0]
            views = PublishedViews()
            stop = threading.Event()
            waits = []

            def wait(seconds):
                waits.append(seconds)
                now[0] += 1.0
                return False
            stop.wait = wait
            frame_live.replay_frames(path, views, stop, speed=1.0, start=0.0, clock=lambda: now[0])
            self.assertEqual(views.frames, [1, 2, 3, 4, 5])
            last = views.take()
            self.assertEqual(last.replay, (4.0, 4.0, 1.0, True))
            self.assertEqual(last.count, 5)


@unittest.skipUnless((os.environ.get("DISPLAY") or os.name == "nt") and importlib.util.find_spec("_tkinter"), "needs a display and tkinter")
class FixedLayout(unittest.TestCase):
    def test_panels_and_labels_stay_in_place_between_frames(self):
        import tkinter as tk

        root = tk.Tk()
        self.addCleanup(root.destroy)
        root.withdraw()
        with tempfile.TemporaryDirectory() as directory:
            window = frame_live.LiveWindow(tk, root, Path(directory), lambda: True, None, (1280, 720))
            window.stop.set()
            root.update()
            places = []
            for line in (full_record(10, 1.0, 33.0), full_record(11, 3.0, 2000.0, partial=True,
                                                                  now={"execute": {"at": "execute;dispatch", "ms": 900.0}},
                                                                  open_op={"op": "draw", "shader": "00000000000000ab", "ms": 800.0})):
                feed = frame_live.FrameFeed()
                feed.add(line)
                window.view = feed.snapshot(None)
                window.draw()
                root.update()
                static = {}
                for item in window.canvas.find_withtag("static"):
                    static.setdefault(window.canvas.itemcget(item, "text"), set()).add(tuple(window.canvas.coords(item)))
                places.append((window.skeleton(), static))
                self.assertEqual(window.clipped(), [])
            self.assertEqual(places[0][0], places[1][0])
            shared = set(places[0][1]) & set(places[1][1])
            self.assertGreater(len(shared), 40)
            for text in shared:
                self.assertEqual(places[0][1][text], places[1][1][text], text)


if __name__ == "__main__":
    unittest.main()
