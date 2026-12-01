import importlib.util
import json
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
        window.root, window.status, window.render = mock.Mock(), mock.Mock(), mock.Mock()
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
        window.status.configure.assert_called_with(text=f"Live · {newest} frames", fg=frame_live.GREEN)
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


if __name__ == "__main__":
    unittest.main()
