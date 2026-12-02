#!/usr/bin/env python3
import argparse
from collections import deque
from contextlib import ExitStack, contextmanager
from dataclasses import dataclass, field
import json
import math
import os
from pathlib import Path
import select
import threading
import time
from typing import Optional


REFRESH_MS = 500
SPAN_S = 60
RATE_S = 5
BUDGET_MS = 1000 / 30
CHART_LOW_MS, CHART_HIGH_MS = 5.0, 60000.0
CHART_TICKS = ((10, "10 ms"), (100, "100 ms"), (1000, "1 s"), (10000, "10 s"), (60000, "60 s"))
KIND_ORDER = ("execute", "resolve", "record", "guest", "submit_ahead", "mirror", "compile", "other")
COUNTERS = (
    ("dispatches", "Dispatches"), ("draws", "Draws"), ("skipped", "Skipped"),
    ("fallbacks", "Fallbacks"), ("generic_served", "Generic"), ("null_images", "Null images"),
    ("descriptors_written", "Descriptors"), ("table_slots_resolved", "Table slots"), ("barriers", "Barriers"),
    ("pipelines_missed", "Pipeline misses"), ("waits", "Compile waits"), ("submits", "Queue submits"),
    ("compiles", "BG compiles"), ("game_submits", "Title submits"), ("callbacks", "Callbacks"),
)
EVENTS = (("skipped", "skipped operations"), ("fallbacks", "fallbacks"), ("null_images", "null images"))
THREAD_LABELS = {"guest": "command processor", "submit_ahead": "submit ahead", "other": "game threads"}
STAGE_LABELS = {
    "wait_gpu": "GPU wait", "wait_ops": "operation wait", "wait_copies": "copy wait", "wait_mirror": "mirror wait",
    "wait_label": "label wait", "wait_flip": "flip wait", "queue_lock": "queue lock", "vk_submit": "queue submit",
    "compile_wait": "compile wait", "other": "unclassified", "eop": "end of pipe",
}
WAIT_NAMES = {
    "wait_gpu": "for the GPU", "wait_ops": "for operations", "wait_copies": "for copies",
    "wait_mirror": "for the mirror", "queue_lock": "for the queue lock", "vk_submit": "in vkQueueSubmit",
    "wait_label": "for a label", "wait_flip": "for a flip", "compile_wait": "for compilation",
}
BG, PANEL, EDGE, LINE, TRACK = "#0d0e12", "#18181f", "#27272f", "#3f3f46", "#222229"
INK, MUTED, DIM, DARK = "#f4f4f5", "#a1a1aa", "#71717a", "#0d0e12"
GREEN, ACCENT = "#4ade80", "#f87171"
WORK, WORK_ALT, WAIT, IDLE, BAR = "#60a5fa", "#93c5fd", "#fbbf24", "#3f3f46", "#7d8a9e"
WAIT_STAGES = {"wait_gpu", "wait_ops", "wait_copies", "wait_mirror", "wait_label", "wait_flip", "readback", "label"}
PROBLEM_COUNTERS = {"skipped", "fallbacks", "null_images", "waits", "pipelines_missed"}
FAMILIES = ("Inter", "Segoe UI", "Noto Sans", "DejaVu Sans", "Helvetica", "Arial")
FONT_SIZES = {pixels: {"title": (pixels + 4, "bold"), "text": (pixels, "normal"), "bold": (pixels, "bold"),
                       "big": (pixels + 14, "bold"), "small": (pixels - 1, "normal")} for pixels in (12, 13)}
ELLIPSIS = "…"


def open_trace(path):
    if os.name != "nt":
        return path.open("rb")

    import _winapi
    import msvcrt

    share_read_write_delete = 0x7
    open_existing = 3
    file_attribute_normal = 0x80
    handle = _winapi.CreateFile(str(path), _winapi.GENERIC_READ, share_read_write_delete, 0,
                               open_existing, file_attribute_normal, 0)
    try:
        fd = msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY)
    except OSError:
        _winapi.CloseHandle(handle)
        raise
    return os.fdopen(fd, "rb")


def parse_record(raw):
    try:
        value = json.loads(raw)
    except (ValueError, RecursionError):
        return None
    if not isinstance(value, dict):
        return None
    if isinstance(value.get("meta"), dict):
        return value
    frame = value.get("frame")
    if type(frame) is not int or frame < 0:
        return None
    for field in ("t", "wall_ms"):
        number = value.get(field)
        if type(number) not in (int, float) or not 0 <= number <= 1e15:
            return None
    return value


class FrameTail:
    def __init__(self, path):
        self.path = path
        self.archive = path.with_suffix(".1.jsonl")
        self.identity = None
        self.offset = 0
        self.mtime = None

    def read(self, stream, stat):
        identity = (stat.st_dev, stat.st_ino)
        if self.identity != identity or stat.st_size < self.offset:
            self.identity, self.offset = identity, 0
        self.mtime = stat.st_mtime
        stream.seek(self.offset)
        remaining = stat.st_size - self.offset
        while remaining > 0:
            raw = stream.readline(remaining)
            if not raw.endswith(b"\n"):
                break
            self.offset += len(raw)
            remaining -= len(raw)
            if (record := parse_record(raw)) is not None:
                yield record

    def poll(self):
        with ExitStack() as files:
            active = rotated = None
            active_id = None
            try:
                active = files.enter_context(open_trace(self.path))
                active_stat = os.fstat(active.fileno())
                active_id = (active_stat.st_dev, active_stat.st_ino)
            except OSError:
                active = None
            if active is None or active_id != self.identity:
                try:
                    rotated = files.enter_context(open_trace(self.archive))
                    rotated_stat = os.fstat(rotated.fileno())
                except OSError:
                    rotated = None
            if rotated is not None:
                rotated_id = (rotated_stat.st_dev, rotated_stat.st_ino)
                if rotated_id != active_id and (active_id is not None or self.identity in (None, rotated_id)):
                    yield from self.read(rotated, rotated_stat)
            if active is not None:
                yield from self.read(active, active_stat)


@dataclass(frozen=True)
class FramePoint:
    t: float
    wall_ms: float
    partial: bool
    frame: int = field(default=0, compare=False)
    compile: bool = field(default=False, compare=False)


class FrameFeed:
    def __init__(self):
        self.meta = {}
        self.replay = None
        self.reset()

    def reset(self):
        self.points = deque()
        self.recent = deque()
        self.worst = []
        self.latest = self.gpu = self.gpu_detailed = None
        self.last_present = None
        self.count = 0
        self.recent_ms = 0
        self.walls = []
        self.gpus = []
        self.first_start = None
        self.last_end = None

    def add(self, line):
        if "meta" in line:
            self.meta = line["meta"]
            return
        partial = bool(line.get("partial"))
        if self.last_present is not None:
            frame, t = self.last_present
            if line["frame"] < frame or line["t"] < t:
                self.reset()
            elif line["frame"] == frame:
                if partial or line["t"] == t:
                    return
                self.reset()
        if self.latest and self.latest.get("partial"):
            self.points.pop()

        point = FramePoint(line["t"], line["wall_ms"], partial, line["frame"], waited_on_compile(line))
        self.points.append(point)
        while self.points[0].t < point.t - SPAN_S:
            self.points.popleft()
        start = point.t - point.wall_ms / 1000
        self.first_start = start if self.first_start is None else min(self.first_start, start)
        self.last_end = point.t if self.last_end is None else max(self.last_end, point.t)

        self.latest = {key: value for key, value in line.items() if key != "paths"}
        if not point.partial:
            self.last_present = (line["frame"], line["t"])
            self.count += 1
            self.walls.append(point.wall_ms)
            if isinstance(line.get("gpu_ms"), (int, float)):
                self.gpus.append(line["gpu_ms"])
            self.recent.append(point)
            self.recent_ms += point.wall_ms
            while len(self.recent) > 1 and self.recent[0].t - self.recent[0].wall_ms / 1000 < point.t - RATE_S:
                self.recent_ms -= self.recent.popleft().wall_ms
            if len(self.worst) < 5 or point.wall_ms > self.worst[-1]["wall_ms"]:
                self.worst = sorted([*self.worst, self.latest], key=lambda item: -item["wall_ms"])[:5]

        if gpu := line.get("gpu"):
            self.gpu = (line["frame"], gpu)
            if gpu.get("detailed"):
                self.gpu_detailed = self.gpu

    def run_stats(self):
        walls = self.walls
        seconds = self.last_end - self.first_start if self.last_end is not None else 0.0
        mean_wall = sum(walls) / len(walls) if walls else 0.0
        busy = (sum(self.gpus) / len(self.gpus)) / mean_wall if self.gpus and mean_wall > 0 else None
        open_frames = 1 if self.latest and self.latest.get("partial") else 0
        return RunStats(self.count, open_frames, percentile(walls, 0.5), percentile(walls, 0.9),
                        self.count / seconds if seconds > 0 else None, seconds, busy)

    def snapshot(self, mtime):
        worst = self.worst
        if self.latest and self.latest.get("partial"):
            worst = sorted([*worst, self.latest], key=lambda item: -item["wall_ms"])[:5]
        fps = len(self.recent) * 1000 / self.recent_ms if self.recent_ms > 0 else 0
        return FrameView(self.latest, tuple(self.points), tuple(worst), self.count, fps, self.gpu,
                         self.gpu_detailed, self.meta.get("gpu_every"), mtime, self.run_stats(), self.replay)


def percentile(values, part):
    if not values:
        return None
    ordered = sorted(values)
    rank = part * (len(ordered) - 1)
    low = math.floor(rank)
    high = min(low + 1, len(ordered) - 1)
    return ordered[low] + (ordered[high] - ordered[low]) * (rank - low)


@dataclass(frozen=True)
class RunStats:
    frames: int
    open_frames: int
    median_ms: Optional[float]
    p90_ms: Optional[float]
    fps: Optional[float]
    seconds: float
    gpu_busy: Optional[float]

    def text(self):
        frames = f"{self.frames:,} frames" + (f" (+{self.open_frames} not presented)" if self.open_frames else "")
        median = human_ms(self.median_ms) if self.median_ms is not None else "n/a"
        p90 = human_ms(self.p90_ms) if self.p90_ms is not None else "n/a"
        fps = f"{self.fps:.1f} fps" if self.fps is not None else "n/a fps"
        busy = f"{100 * self.gpu_busy:.1f} %" if self.gpu_busy is not None else "n/a"
        return f"{frames} · median {median} · p90 {p90} · {fps} · run {self.seconds:.1f} s · GPU busy {busy}"


@dataclass(frozen=True)
class FrameView:
    latest: Optional[dict]
    points: tuple[FramePoint, ...]
    worst: tuple[dict, ...]
    count: int
    fps: float
    gpu: Optional[tuple[int, dict]]
    gpu_detailed: Optional[tuple[int, dict]]
    gpu_every: Optional[int]
    mtime: Optional[float]
    run: Optional[RunStats] = None
    replay: Optional[tuple] = None


class LatestView:
    def __init__(self):
        self.lock = threading.Lock()
        self.view = None

    def put(self, view):
        with self.lock:
            self.view = view

    def take(self):
        with self.lock:
            view, self.view = self.view, None
        return view


def recorded_lines(path):
    tail = FrameTail(path)
    try:
        return list(tail.poll()), tail.mtime
    except OSError:
        return [], None


def replay_frames(path, updates, stop, speed=1.0, start=0.0, clock=time.monotonic):
    lines, mtime = recorded_lines(path)
    feed = FrameFeed()
    times = [line["t"] for line in lines if "meta" not in line]
    if not times:
        for line in lines:
            feed.add(line)
        feed.replay = (0.0, 0.0, speed, True)
        updates.put(feed.snapshot(mtime))
        return
    first = min(times)
    end = max(times) - first
    begin = clock()
    index = 0
    while not stop.is_set():
        at = min(end, start + (clock() - begin) * speed)
        while index < len(lines) and ("meta" in lines[index] or lines[index]["t"] - first <= at):
            feed.add(lines[index])
            index += 1
        done = index >= len(lines)
        feed.replay = (at, end, speed, done)
        updates.put(feed.snapshot(mtime))
        if done:
            return
        stop.wait(REFRESH_MS / 1000)


def read_frames(path, updates, stop):
    tail, feed = FrameTail(path), FrameFeed()
    while not stop.is_set():
        changed = False
        last_mtime = tail.mtime
        try:
            for line in tail.poll():
                if stop.is_set():
                    return
                feed.add(line)
                changed = True
        except OSError:
            pass
        if changed or tail.mtime != last_mtime:
            updates.put(feed.snapshot(tail.mtime))
        stop.wait(REFRESH_MS / 1000)


@contextmanager
def watch_process(pid):
    if pid is None:
        yield lambda: True
        return
    if os.name == "nt":
        import _winapi

        synchronize = 0x00100000
        try:
            handle = _winapi.OpenProcess(synchronize, False, pid)
        except OSError as error:
            if error.winerror != 87:
                raise
            yield lambda: False
        else:
            try:
                yield lambda: _winapi.WaitForSingleObject(handle, 0) == _winapi.WAIT_TIMEOUT
            finally:
                _winapi.CloseHandle(handle)
        return

    fd = None
    if hasattr(os, "pidfd_open"):
        try:
            fd = os.pidfd_open(pid)
        except ProcessLookupError:
            yield lambda: False
            return
        except OSError:
            pass
    if fd is not None:
        try:
            poller = select.poll()
            poller.register(fd, select.POLLIN)
            yield lambda: not poller.poll(0)
        finally:
            os.close(fd)
        return

    def alive():
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        except PermissionError:
            pass
        return True

    yield alive


def human_ms(ms):
    if round(ms, 1) >= 1000:
        return f"{ms / 1000:.1f} s"
    return f"{ms:.1f} ms"


def op_name(op, shader):
    return op if not shader or not shader.strip("0") else f"{op} {shader}"


def waited_on_compile(line):
    return bool((line.get("threads") or {}).get("compile_wait", 0) > 0 or line.get("stall_ms", 0) > 0 or line.get("stalls"))


def current_places(line):
    places = []
    for kind, entry in (line.get("now") or {}).items():
        path = entry.get("at", "").split(";")
        if len(path) < 2 or path[-1] in ("idle", "other"):
            continue
        places.append((entry["ms"], kind, path[1:]))
    return sorted(places, key=lambda item: -item[0])


def share(value, total):
    return f"{100 * value / total:.1f} %" if total > 0 else "—"


def words(name):
    return name.replace("_", " ")


def thread_label(kind):
    return THREAD_LABELS.get(kind, words(kind))


def stage_label(stage):
    return STAGE_LABELS.get(stage, words(stage))


def frame_line(line):
    wall = max(line["wall_ms"], 1e-6)
    parts = [f"Frame {line['frame']:,}", human_ms(line["wall_ms"]) + (" (not presented)" if line.get("partial") else "")]
    stages = ranked({key: ms for key, ms in line.get("stages", {}).items() if key not in ("idle", "other")})
    if stages:
        parts.append(f"{stage_label(stages[0][0])} {stages[0][1] / wall:.0%}")
    if waits := top_waits(line, 1):
        ms, kind, name, _, _ = waits[0]
        parts.append(f"{stage_label(name)} in {thread_label(kind)} {human_ms(ms)}")
    return " · ".join(parts)


def stage_phrase(stage):
    if stage in WAIT_NAMES:
        return "waiting " + WAIT_NAMES[stage]
    return "doing unclassified work" if stage == "other" else f"in {words(stage)}"


def ranked(values):
    return sorted(values.items(), key=lambda item: -item[1])


def top_waits(line, count=6):
    waits = []
    for kind, entries in line.get("waits", {}).items():
        for name, wait in entries.items():
            contexts = wait.get("in", {})
            context = max(contexts, key=contexts.get, default=None)
            waits.append((wait["ms"], kind, name, wait["n"], context))
    return sorted(waits, key=lambda item: -item[0])[:count]


def event_count(line, key):
    return sum(item.get("n", 1) for item in line.get(key, [])) + line.get(f"{key}_more", 0)


def explain_frame(line):
    wall = line["wall_ms"]
    duration = human_ms(wall)
    if line.get("partial"):
        intro = f"Frame {line['frame']} has gone {duration} without presenting."
    else:
        intro = f"Frame {line['frame']} took {duration}."
    details = []
    stages = ranked({key: ms for key, ms in line.get("stages", {}).items() if key != "idle"})
    if stages and wall > 0:
        stage, ms = stages[0]
        thread = words(line.get("stage_thread", "execute"))
        details.append(f"The {thread} thread spent {ms / wall:.0%} of the frame {stage_phrase(stage)}.")
    for ms, kind, name, _, where in top_waits(line, 2):
        if wall > 0 and ms / wall >= 0.05:
            context = f" during {words(where)}" if where and where != "other" else ""
            wait = WAIT_NAMES.get(name, f"in {words(name)}")
            details.append(f"The {words(kind)} thread waited {human_ms(ms)} {wait}{context}.")
    if op := line.get("open_op"):
        shader = op.get("shader", "")
        with_shader = f" with shader {shader}" if shader.strip("0") else ""
        details.append(f"A {op['op']}{with_shader} has been open for {human_ms(op['ms'])}.")
    for ms, kind, path in current_places(line)[:2]:
        if ms >= 100:
            details.append(f"At the sample, the {words(kind)} thread had been {stage_phrase(path[-1])} for {human_ms(ms)}.")
    for key, label in EVENTS:
        if total := event_count(line, key):
            first = next(iter(line.get(key, [])), {})
            cause = f" ({first['cause']})" if first.get("cause") else ""
            details.append(f"It logged {total:,} {label}{cause}.")
    if stalls := len(line.get("stalls", [])) + line.get("stalls_more", 0):
        details.append(f"Compilation blocked work {stalls:,} time{'s' if stalls != 1 else ''} "
                       f"for {human_ms(line.get('stall_ms', 0))} in total.")
    return " ".join([intro, *details])


def submit_line(line):
    reasons = ranked(line.get("submits_by") or {})
    parts = [f"{(line.get('counts') or {}).get('submits', 0):,} queue submits"]
    parts.extend(f"{words(reason)} {count:,}" for reason, count in reasons[:3])
    if rest := sum(count for _, count in reasons[3:]):
        parts.append(f"{rest:,} other")
    return " · ".join(parts)


def show_without_focus(root):
    if root.tk.call("tk", "windowingsystem") != "win32":
        root.focusmodel("active")
        root.protocol("WM_TAKE_FOCUS", lambda: None)
        root.deiconify()
        return None

    import ctypes
    from ctypes import wintypes

    user32 = ctypes.WinDLL("user32", use_last_error=True)
    controls = ctypes.WinDLL("comctl32", use_last_error=True)
    result_type = ctypes.c_ssize_t
    subclass_args = (wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
    subclass_proc = ctypes.WINFUNCTYPE(result_type, *subclass_args, ctypes.c_size_t, ctypes.c_size_t)
    controls.DefSubclassProc.argtypes = subclass_args
    controls.DefSubclassProc.restype = result_type
    controls.SetWindowSubclass.argtypes = (wintypes.HWND, subclass_proc, ctypes.c_size_t, ctypes.c_size_t)
    controls.SetWindowSubclass.restype = wintypes.BOOL
    user32.GetWindowLongW.argtypes = (wintypes.HWND, ctypes.c_int)
    user32.GetWindowLongW.restype = wintypes.LONG
    user32.SetWindowLongW.argtypes = (wintypes.HWND, ctypes.c_int, wintypes.LONG)
    user32.SetWindowLongW.restype = wintypes.LONG

    wm_mouseactivate, ma_noactivate = 0x0021, 3

    @subclass_proc
    def handle_message(hwnd, message, wparam, lparam, subclass_id, ref_data):
        if message == wm_mouseactivate:
            return ma_noactivate
        return controls.DefSubclassProc(hwnd, message, wparam, lparam)

    root.lower()
    hwnd = int(root.frame(), 0)
    exstyle_index, no_activate = -20, 0x08000000
    style = user32.GetWindowLongW(hwnd, exstyle_index)
    ctypes.set_last_error(0)
    previous = user32.SetWindowLongW(hwnd, exstyle_index, style | no_activate)
    if not previous and ctypes.get_last_error():
        raise ctypes.WinError(ctypes.get_last_error())
    if not controls.SetWindowSubclass(hwnd, handle_message, 1, 0):
        raise OSError("Cannot install the viewer's no-activation window handler")
    root.state("normal")
    return handle_message


class LiveWindow:
    def __init__(self, tk, root, directory, alive, replay=None, size=None):
        import tkinter.font as tkfont

        self.tk, self.root = tk, root
        self.alive = alive
        self.directory = directory
        self.updates = LatestView()
        self.stop = threading.Event()
        self.view = None
        self.status = None
        self.pending = False
        self.texts = []
        families = set(tkfont.families(root))
        family = next((name for name in FAMILIES if name in families),
                      root.tk.call("font", "actual", "TkDefaultFont", "-family"))
        self.fonts = {key: tkfont.Font(root=root, family=family, size=-pixels, weight=weight)
                      for key, (pixels, weight) in FONT_SIZES[12].items()}
        self.font_px = 12
        self.row = self.fonts["text"].metrics("linespace") + 3
        root.title("Frame Profile Live")
        root.configure(bg=BG, takefocus=False)
        if size is None:
            size = (min(1600, root.winfo_screenwidth() - 80), min(1000, root.winfo_screenheight() - 100))
        root.geometry(f"{size[0]}x{size[1]}")
        root.minsize(min(1100, size[0]), min(660, size[1]))
        self.canvas = tk.Canvas(root, bg=BG, bd=0, highlightthickness=0, takefocus=False, width=size[0], height=size[1])
        self.canvas.pack(fill="both", expand=True)
        self.canvas.bind("<Configure>", lambda event: self.schedule())
        self.focus_handler = show_without_focus(root)
        path = directory / "frames.jsonl"
        if replay is None:
            target, args = read_frames, (path, self.updates, self.stop)
        else:
            target, args = replay_frames, (path, self.updates, self.stop, replay[0], replay[1])
        threading.Thread(target=target, args=args, daemon=True).start()
        self.refresh()

    def measure(self, value, font="text"):
        return self.fonts[font].measure(value)

    def elide(self, value, width, font="text"):
        if width <= 0:
            return ""
        if self.measure(value, font) <= width:
            return value
        words_left = value.split(" ")
        while len(words_left) > 1:
            words_left.pop()
            candidate = " ".join(words_left).rstrip(" ·,;:(") + ELLIPSIS
            if self.measure(candidate, font) <= width:
                return candidate
        cut = len(value)
        while cut > 1 and self.measure(value[:cut] + ELLIPSIS, font) > width:
            cut -= 1
        candidate = value[:cut] + ELLIPSIS
        return candidate if self.measure(candidate, font) <= width else ""

    def field(self, x0, x1, y, value, font="text", color=INK, align="w", tags=()):
        value = self.elide(value, x1 - x0, font)
        if not value:
            return None
        x, anchor = (x0, "w") if align == "w" else ((x1, "e") if align == "e" else ((x0 + x1) / 2, "center"))
        item = self.canvas.create_text(x, y, text=value, anchor=anchor, fill=color, font=self.fonts[font], tags=tags)
        half = self.fonts[font].metrics("linespace") / 2 + 1
        self.texts.append((item, (x0, y - half, x1, y + half)))
        return item

    def schedule(self):
        if not self.pending:
            self.pending = True
            self.root.after_idle(self.redraw)

    def redraw(self):
        self.pending = False
        self.draw()

    def render(self, view):
        self.draw()

    def show_status(self):
        self.schedule()

    def status_of(self, view):
        if view is None:
            return "Waiting for frames.jsonl", MUTED
        prefix = ""
        if view.replay is not None:
            at, end, speed, done = view.replay
            prefix = "Replay finished" if done else f"Replay {speed:g}× · {at:.0f} s of {end:.0f} s"
        line = view.latest
        if line is None:
            if prefix:
                return prefix, MUTED
            return ("Waiting for the first frame", MUTED) if view.mtime is not None else ("Waiting for frames.jsonl", MUTED)
        if line.get("partial"):
            text = f"Frame {line['frame']:,} not presented for {human_ms(line['wall_ms'])}"
            return (f"{prefix} · {text}" if prefix else text), ACCENT
        if prefix:
            return prefix, MUTED
        if view.mtime is not None and time.time() - view.mtime >= 5:
            return "No new frame for at least 5 s", MUTED
        return f"Live · {view.count:,} frames", GREEN

    def refresh(self):
        if not self.alive():
            self.stop.set()
            self.root.destroy()
            return
        view = self.updates.take() or self.view
        if view is not self.view:
            self.view = view
            if view.latest is not None:
                self.render(view)
        status = self.status_of(view)
        if status != self.status:
            self.status = status
            self.show_status()
        self.root.after(REFRESH_MS, self.refresh)

    def size_fonts(self, width, height):
        pixels = 13 if width >= 1600 and height >= 900 else 12
        if pixels != self.font_px:
            self.font_px = pixels
            for key, (size, _) in FONT_SIZES[pixels].items():
                self.fonts[key].configure(size=-size)
        base = self.fonts["text"].metrics("linespace") + 3
        margin, gap = 12, 10
        units = 3 + len(KIND_ORDER) + 2 * 5 + 1
        fixed = 2 * margin + 4 * gap + 28 + 4 * 8 + 3 * 8 + 3 + base * units
        chart = min(max(150, 0.3 * height), 340)
        extra = max(0.0, height - fixed - chart)
        self.row = base + min(extra / units, base * 0.35)

    def layout(self, width, height):
        self.size_fonts(width, height)
        row, margin, gap = self.row, 12, 10
        title = self.row + 8
        header = 22 + row + 6
        threads = title + len(KIND_ORDER) * row + 8
        lists = title + 5 * row + 8
        chart = max(150, height - 2 * margin - header - threads - 2 * lists - 4 * gap)
        inner = width - 2 * margin
        boxes = {"header": (margin, margin, width - margin, margin + header)}
        y = margin + header + gap
        boxes["frame"] = (margin, y, margin + 300, y + chart)
        boxes["chart"] = (margin + 300 + gap, y, width - margin, y + chart)
        y += chart + gap
        threads_w = round(inner * 0.44)
        stages_w = round(inner * 0.27)
        boxes["threads"] = (margin, y, margin + threads_w, y + threads)
        boxes["stages"] = (margin + threads_w + gap, y, margin + threads_w + gap + stages_w, y + threads)
        boxes["counts"] = (margin + threads_w + stages_w + 2 * gap, y, width - margin, y + threads)
        y += threads + gap
        x0 = margin
        for name, part in (("waits", 0.3), ("gpu", 0.26), ("compiles", 0.22), ("memory", 0.22)):
            x1 = x0 + (inner - 3 * gap) * part
            boxes[name] = (round(x0), y, round(x1), y + lists)
            x0 = x1 + gap
        y += lists + gap
        boxes["worst"] = (margin, y, width - margin, y + lists)
        return boxes

    def panel(self, box, title, right=None):
        x0, y0, x1, y1 = box
        self.canvas.create_rectangle(x0, y0, x1, y1, fill=PANEL, outline=EDGE, tags=("frame",))
        title_y = y0 + 6 + self.row / 2
        right_edge = x1 - 10
        if right:
            right_edge = x1 - 10 - self.measure(right, "small") - 12
            self.field(right_edge + 12, x1 - 10, title_y, right, "small", DIM, "e")
        self.field(x0 + 10, right_edge, title_y, title, "bold", MUTED, tags=("static",))
        return x0 + 10, y0 + 8 + self.row, x1 - 10, y1 - 6

    def rows(self, top, count):
        return [top + self.row * index + self.row / 2 for index in range(count)]

    def draw(self):
        canvas = self.canvas
        canvas.delete("all")
        self.texts = []
        width, height = max(canvas.winfo_width(), 200), max(canvas.winfo_height(), 200)
        boxes = self.layout(width, height)
        view = self.view
        line = view.latest if view else None
        self.draw_header(boxes["header"], view)
        self.draw_frame(boxes["frame"], view, line)
        self.draw_chart(boxes["chart"], view)
        self.draw_threads(boxes["threads"], line)
        self.draw_stages(boxes["stages"], line)
        self.draw_counts(boxes["counts"], line)
        self.draw_waits(boxes["waits"], line)
        self.draw_gpu(boxes["gpu"], view)
        self.draw_compiles(boxes["compiles"], line)
        self.draw_memory(boxes["memory"], line)
        self.draw_worst(boxes["worst"], view)

    def draw_header(self, box, view):
        x0, y0, x1, y1 = box
        status, color = self.status or self.status_of(view)
        status_w = min(self.measure(status, "bold") + 2, (x1 - x0) // 2)
        self.field(x1 - status_w, x1, y0 + 11, status, "bold", color, "e")
        self.field(x0, x1 - status_w - 20, y0 + 11, f"Frame profile · {self.directory.name}", "title", INK)
        stats = view.run.text() if view and view.run and (view.run.frames or view.latest) else "Waiting for frames"
        self.field(x0, x1, y0 + 22 + self.row / 2 + 2, stats, "text", MUTED)

    def draw_frame(self, box, view, line):
        x0, top, x1, _ = self.panel(box, "Current frame")
        if line is None:
            self.field(x0, x1, top + 20, "Waiting for frames", "text", DIM)
            return
        partial = line.get("partial")
        problem = partial or waited_on_compile(line)
        self.field(x0, x1, top + 20, human_ms(line["wall_ms"]), "big", ACCENT if problem else INK)
        ys = self.rows(top + 42, 4)
        state = "not presented" if partial else ("waited on a compile" if waited_on_compile(line) else "presented")
        self.field(x0, x1, ys[0], f"Frame {line['frame']:,} at {line['t']:.1f} s · {state}", "text", MUTED)
        if op := line.get("open_op"):
            self.field(x0, x1, ys[1], f"Open {op_name(op['op'], op.get('shader'))} for {human_ms(op['ms'])}")
        if places := current_places(line):
            ms, kind, path = places[0]
            self.field(x0, x1, ys[2], f"Now {stage_label(path[-1])} in {thread_label(kind)} for {human_ms(ms)}")
        if view.count:
            when = f"in the {RATE_S} s before the stall" if partial else f"over the last {RATE_S} s"
            self.field(x0, x1, ys[3], f"{view.fps:.1f} frames/s {when}", "text", MUTED)

    def draw_chart(self, box, view):
        x0, top, x1, y1 = self.panel(box, f"Frame time · last {SPAN_S} s · log scale")
        canvas = self.canvas
        keys = (("frame", BAR), ("waited on a compile", ACCENT), ("33 ms target", None))
        x = x1
        key_y = box[1] + 6 + self.row / 2
        for label, color in reversed(keys):
            x -= self.measure(label, "small") + 26
            if color is None:
                canvas.create_line(x - 4, key_y, x + 12, key_y, fill=MUTED, dash=(4, 3))
            else:
                canvas.create_rectangle(x, key_y - 5, x + 10, key_y + 5, fill=color, outline="")
            self.field(x + 14, x + 14 + self.measure(label, "small") + 2, key_y, label, "small", DIM, tags=("static",))
        axis = max(self.measure(label, "small") for _, label in CHART_TICKS) + 8
        left, right = x0 + axis, x1
        plot_top, bottom = top + 8, y1 - self.row
        low, high = math.log10(CHART_LOW_MS), math.log10(CHART_HIGH_MS)

        def scale(ms):
            value = min(max(math.log10(max(ms, CHART_LOW_MS)), low), high)
            return bottom - (value - low) / (high - low) * (bottom - plot_top)

        for ms, label in CHART_TICKS:
            y = scale(ms)
            canvas.create_line(left, y, right, y, fill=EDGE)
            self.field(x0, left - 6, y, label, "small", DIM, "e", ("static",))
        budget = scale(BUDGET_MS)
        canvas.create_line(left, budget, right, budget, fill=MUTED, dash=(4, 3))
        span = right - left
        for seconds in range(0, SPAN_S + 1, 10):
            x = left + span * (1 - seconds / SPAN_S)
            label = f"−{seconds} s" if seconds else "now"
            half = self.measure(label, "small") / 2 + 2
            if seconds:
                self.field(x - half, x + half, bottom + self.row / 2 + 1, label, "small", DIM, "center", ("static",))
            else:
                self.field(x - 2 * half, x, bottom + self.row / 2 + 1, label, "small", DIM, "e", ("static",))
        points = view.points if view else ()
        if not points:
            return
        start = points[-1].t - SPAN_S
        columns = {}
        for point in points:
            column = int((point.t - start) / SPAN_S * (span - 1))
            worst = columns.get(column)
            if worst is None:
                columns[column] = [point, point.compile or point.partial]
            else:
                if point.wall_ms > worst[0].wall_ms or point.partial:
                    worst[0] = point
                worst[1] = worst[1] or point.compile or point.partial
        for column, (point, problem) in columns.items():
            x = left + column + 1
            canvas.create_line(x, scale(point.wall_ms), x, bottom, fill=ACCENT if problem else BAR, width=2)
            if point.wall_ms > CHART_HIGH_MS:
                self.field(x - 30, x + 30, plot_top - 2, human_ms(point.wall_ms), "small", ACCENT, "center", ("inbar",))

    def draw_threads(self, box, line):
        heads = ("CPU", "of time", "idle")
        x0, top, x1, _ = self.panel(box, "Threads · where their time went")
        fields = self.measure("888.8 ms", "text") + 6, self.measure("100.0 %", "text") + 6, self.measure("100.0 %", "text") + 6
        name_w = self.measure("command processor ×99", "bold") + 8
        right = x1
        columns = []
        for field_w in reversed(fields):
            columns.insert(0, (right - field_w, right))
            right -= field_w + 4
        title_y = box[1] + 6 + self.row / 2
        for (c0, c1), head in zip(columns, heads):
            self.field(c0, c1, title_y, head, "small", DIM, "e", ("static",))
        bar0, bar1 = x0 + name_w, columns[0][0] - 10
        threads = (line or {}).get("by_thread") or {}
        wall = max((line or {}).get("wall_ms", 0), 1e-6)
        for kind, y in zip(KIND_ORDER, self.rows(top, len(KIND_ORDER))):
            entry = threads.get(kind)
            count = entry.get("n", 1) if entry else 0
            name = thread_label(kind) + (f" ×{count}" if count > 1 else "")
            self.field(x0, bar0 - 8, y, name, "bold", INK if entry else DIM, tags=("static",))
            self.canvas.create_rectangle(bar0, y - 6, bar1, y + 6, fill=TRACK, outline="")
            if not entry:
                for (c0, c1) in columns:
                    self.field(c0, c1, y, "—", "text", DIM, "e")
                continue
            total = wall * max(count, 1)
            durations = entry.get("wall", {})
            cpu = entry.get("cpu", 0)
            segments = [(stage_label(stage), ms, stage_fill(stage)) for stage, ms in ranked(durations)
                        if stage not in ("idle", "other")]
            if not durations:
                segments = [("CPU", cpu, WORK)]
            segments.append(("idle", durations.get("idle", 0), IDLE))
            self.segments(bar0, bar1, y, segments, total)
            self.field(*columns[0], y, human_ms(cpu), "text", INK, "e")
            self.field(*columns[1], y, share(cpu, total), "text", MUTED, "e")
            self.field(*columns[2], y, share(durations["idle"], total) if "idle" in durations else "—", "text", MUTED, "e")

    def segments(self, x0, x1, y, segments, total, height=6):
        x = x0
        for label, ms, color in segments:
            if total <= 0 or ms <= 0:
                continue
            end = min(x1, x + (x1 - x0) * ms / total)
            if end - x >= 0.5:
                self.canvas.create_rectangle(x, y - height, max(x + 0.5, end - (1 if end - x > 3 else 0)), y + height,
                                             fill=color, outline="")
                if end - x > 24:
                    self.field(x + 4, end - 3, y, label, "small", MUTED if color == IDLE else DARK, tags=("inbar",))
                x = end

    def draw_stages(self, box, line):
        thread = thread_label((line or {}).get("stage_thread", "execute"))
        x0, top, x1, _ = self.panel(box, f"{thread.capitalize()} stages · share of the frame")
        value_w, share_w = self.measure("888.8 ms") + 6, self.measure("100.0 %") + 6
        name_w = min(self.measure("prepare bindings") + 10, (x1 - x0) * 0.4)
        stages = ranked({key: ms for key, ms in ((line or {}).get("stages") or {}).items() if key not in ("idle", "other")})
        wall = max((line or {}).get("wall_ms", 0), 1e-6)
        bar0, bar1 = x0 + name_w, x1 - value_w - share_w - 14
        for index, y in enumerate(self.rows(top, len(KIND_ORDER))):
            if index >= len(stages):
                continue
            stage, ms = stages[index]
            self.field(x0, bar0 - 6, y, stage_label(stage))
            self.canvas.create_rectangle(bar0, y - 5, bar1, y + 5, fill=TRACK, outline="")
            self.canvas.create_rectangle(bar0, y - 5, bar0 + max(0.5, (bar1 - bar0) * min(ms / wall, 1)), y + 5,
                                         fill=stage_fill(stage), outline="")
            self.field(x1 - value_w - share_w - 4, x1 - share_w - 4, y, human_ms(ms), "text", INK, "e")
            self.field(x1 - share_w, x1, y, share(ms, wall), "text", MUTED, "e")

    def draw_counts(self, box, line):
        x0, top, x1, _ = self.panel(box, "Counts in this frame")
        counts = (line or {}).get("counts") or {}
        half = (x1 - x0 - 16) / 2
        ys = self.rows(top, len(KIND_ORDER))
        for index, (key, name) in enumerate(COUNTERS):
            column, row = divmod(index, len(KIND_ORDER))
            c0 = x0 + column * (half + 16)
            value = counts.get(key)
            problem = value and key in PROBLEM_COUNTERS
            self.field(c0, c0 + half - 60, ys[row], name, "text", MUTED if value is not None else DIM, tags=("static",))
            self.field(c0 + half - 60, c0 + half, ys[row], "—" if value is None else f"{value:,}", "bold",
                       ACCENT if problem else (INK if value is not None else DIM), "e")

    def pairs(self, x0, x1, top, rows):
        for (label, value, color), y in zip(rows, self.rows(top, 5)):
            label_w = min(self.measure(label), (x1 - x0) * 0.4) if label else 0
            value_w = min(self.measure(value) + 2, x1 - x0 - label_w - 12) if value else 0
            if label:
                self.field(x0, x1 - value_w - 12, y, label, "text", MUTED, tags=("static",))
            if value:
                self.field(x1 - value_w, x1, y, value, "text", color, "e")

    def draw_waits(self, box, line):
        x0, top, x1, _ = self.panel(box, "Top waits in this frame")
        wall = max((line or {}).get("wall_ms", 0), 1e-6)
        time_w, share_w = self.measure("888.8 ms") + 4, self.measure("100.0 %") + 4
        name_w = self.measure("operation wait") + 12
        ys = self.rows(top, 5)
        for (ms, kind, name, _, _), y in zip(top_waits(line or {}, 3), ys):
            self.field(x0, x0 + name_w - 8, y, stage_label(name))
            self.field(x0 + name_w, x1 - time_w - share_w - 8, y, thread_label(kind), "text", MUTED)
            self.field(x1 - time_w - share_w - 4, x1 - share_w - 4, y, human_ms(ms), "text", INK, "e")
            self.field(x1 - share_w, x1, y, share(ms, wall), "text", MUTED, "e")
        if line:
            self.field(x0, x1, ys[4], submit_line(line), "text", MUTED)

    def draw_gpu(self, box, view):
        x0, top, x1, _ = self.panel(box, "GPU")
        rows = [("", "", INK)] * 5
        ys = self.rows(top, 5)
        if view and view.gpu:
            frame, gpu = view.gpu
            rows[0] = (f"Busy · frame {frame:,}", f"{human_ms(gpu['busy_ms'])} of {human_ms(gpu['span_ms'])}", INK)
            lost = f" · {gpu['stamps_lost']:,} lost" if gpu.get("stamps_lost") else ""
            rows[1] = ("Command buffers", f"{gpu.get('buffers', 0):,}{lost}", INK)
        elif view:
            rows[0] = ("GPU timestamps disabled" if view.gpu_every == 0 else "Waiting for GPU timestamps", "", DIM)
        if view and view.gpu_detailed:
            frame, gpu = view.gpu_detailed
            busy = gpu.get("busy_ms", 0)
            every = f" · 1 in {view.gpu_every}" if view.gpu_every else ""
            rows[2] = (f"By operation · frame {frame:,}{every}", f"{human_ms(busy)} busy", INK)
            by = [(name, ms) for name, ms in ranked(gpu.get("by", {})) if ms > 0]
            fills = (WORK, WORK_ALT)
            self.segments(x0, x1, ys[3], [(f"{name} {share(ms, busy)}", ms, fills[index % 2])
                                         for index, (name, ms) in enumerate(by)], max(busy, sum(ms for _, ms in by)))
            if top_ops := gpu.get("top"):
                item = top_ops[0]
                rows[4] = (f"Top {op_name(item['op'], item['shader'])} ×{item['n']:,}", human_ms(item["ms"]), INK)
        self.pairs(x0, x1, top, rows)

    def draw_compiles(self, box, line):
        x0, top, x1, _ = self.panel(box, "Compiles and failures")
        if not line:
            return
        compiles = line.get("compiles", {})
        stalls = line.get("stalls", [])
        blocking = len(stalls) + line.get("stalls_more", 0)
        failures = [event_count(line, key) for key, _ in EVENTS]
        rows = [("Blocking compiles", f"{blocking:,} · {human_ms(line.get('stall_ms', 0))}", ACCENT if blocking else INK),
                ("Background compiles", f"{compiles.get('background', 0):,} · {human_ms(compiles.get('driver_ms', 0))}", INK),
                ("Translations", f"{compiles.get('translations', 0):,} · {human_ms(compiles.get('translate_ms', 0))}", INK),
                ("Skipped, fallbacks, null", " · ".join(f"{count:,}" for count in failures), ACCENT if any(failures) else INK),
                ("", "", INK)]
        if stalls:
            item = stalls[0]
            rows[4] = (f"{op_name(item['op'], item['shader'])} · {item['cause']}", human_ms(item["ms"]), ACCENT)
        self.pairs(x0, x1, top, rows)

    def draw_memory(self, box, line):
        x0, top, x1, _ = self.panel(box, "Memory and title")
        if not line:
            return
        memory = line.get("memory", {})
        title = line.get("game", {})
        rss = memory.get("rss_mib")
        rows = [("RAM", mib(rss) if rss is not None else "unavailable", INK),
                ("VRAM", f"{mib(memory.get('vram_mib', 0))} of {mib(memory.get('vram_budget_mib', 0))}", INK),
                ("Mirror", f"{mib(memory.get('mirror_mib', 0))} · +{memory.get('mirror_bound_mib', 0):.1f} MiB", INK),
                ("Pipelines", f"{memory.get('pipelines', 0):,}", INK),
                ("Title", f"{title.get('submits', 0):,} submits · {title.get('flips', 0):,} flips · "
                          f"{title.get('flips_behind', 0):,} behind", INK)]
        self.pairs(x0, x1, top, rows)

    def draw_worst(self, box, view):
        x0, top, x1, _ = self.panel(box, "Five worst frames")
        number_w, time_w = self.measure("Frame 888,888") + 8, self.measure("888.8 ms") + 8
        stage_w = (x1 - x0 - number_w - time_w) * 0.35
        for line, y in zip(view.worst if view else (), self.rows(top, 5)):
            wall = max(line["wall_ms"], 1e-6)
            problem = line.get("partial") or waited_on_compile(line)
            self.field(x0, x0 + number_w - 8, y, f"Frame {line['frame']:,}", "text", MUTED)
            self.field(x0 + number_w, x0 + number_w + time_w - 8, y, human_ms(line["wall_ms"]), "bold",
                       ACCENT if problem else INK, "e")
            c0 = x0 + number_w + time_w + 8
            stages = ranked({key: ms for key, ms in line.get("stages", {}).items() if key not in ("idle", "other")})
            if stages:
                self.field(c0, c0 + stage_w - 8, y, f"{stage_label(stages[0][0])} {share(stages[0][1], wall)}")
            if waits := top_waits(line, 1):
                ms, kind, name, _, _ = waits[0]
                self.field(c0 + stage_w, x1, y, f"{stage_label(name)} in {thread_label(kind)} · {human_ms(ms)}", "text", MUTED)

    def clipped(self):
        width, height = self.canvas.winfo_width(), self.canvas.winfo_height()
        problems = []
        known = set()
        for item, (x0, y0, x1, y1) in self.texts:
            known.add(item)
            box = self.canvas.bbox(item)
            if box is None:
                continue
            if box[0] < x0 - 2 or box[2] > x1 + 2 or box[1] < y0 - 3 or box[3] > y1 + 3 or box[0] < 0 or box[1] < 0 \
                    or box[2] > width or box[3] > height:
                problems.append((self.canvas.itemcget(item, "text"), box, (x0, y0, x1, y1)))
        for item in self.canvas.find_all():
            if self.canvas.type(item) == "text" and item not in known:
                problems.append((self.canvas.itemcget(item, "text"), self.canvas.bbox(item), None))
        return problems

    def skeleton(self):
        return [tuple(round(value, 1) for value in self.canvas.coords(item)) for item in self.canvas.find_withtag("frame")]


def stage_fill(stage):
    if stage == "compile_wait":
        return ACCENT
    if stage in WAIT_STAGES:
        return WAIT
    return WORK


def mib(value):
    return f"{value / 1024:.1f} GiB" if value >= 1024 else f"{value:,} MiB"


def size_argument(text):
    try:
        width, height = (int(part) for part in text.lower().split("x"))
    except ValueError as error:
        raise argparse.ArgumentTypeError("expected WIDTHxHEIGHT, such as 1280x720") from error
    if width < 640 or height < 480:
        raise argparse.ArgumentTypeError("the window must be at least 640x480")
    return width, height


def positive(text):
    value = float(text)
    if not value > 0:
        raise argparse.ArgumentTypeError("must be above zero")
    return value


def main():
    parser = argparse.ArgumentParser(description="View a KYTY_FRAME_PROFILE directory live.")
    parser.add_argument("directory", type=Path, help="directory containing frames.jsonl")
    parser.add_argument("--pid", type=int, help="close when this process exits")
    parser.add_argument("--replay", action="store_true", help="play a recorded run back at the pace it was recorded")
    parser.add_argument("--speed", type=positive, default=1.0, help="replay speed, 1 by default")
    parser.add_argument("--from", dest="start", type=float, default=0.0, metavar="SECONDS",
                        help="start the replay this many seconds into the run")
    parser.add_argument("--size", type=size_argument, metavar="WIDTHxHEIGHT", help="window size")
    args = parser.parse_args()
    max_pid = 0xffffffff if os.name == "nt" else 0x7fffffff
    if args.pid is not None and not 0 < args.pid <= max_pid:
        parser.error("--pid must be a positive process ID")
    try:
        import tkinter as tk
    except ImportError:
        parser.exit(1, "Tkinter is required to open the frame profile window.\n")

    try:
        with watch_process(args.pid) as alive:
            if not alive():
                return
            root = tk.Tk()
            root.withdraw()
            replay = (args.speed, args.start) if args.replay else None
            window = LiveWindow(tk, root, args.directory.resolve(), alive, replay, args.size)
            try:
                root.mainloop()
            finally:
                window.stop.set()
    except (OSError, tk.TclError) as error:
        parser.exit(1, f"Frame profile window: {error}\n")


if __name__ == "__main__":
    main()
