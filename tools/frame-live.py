#!/usr/bin/env python3
import argparse
from collections import deque
from contextlib import ExitStack, contextmanager
from dataclasses import dataclass
import json
import os
from pathlib import Path
import select
import threading
import time
from typing import Optional
import zlib


REFRESH_MS = 500
SPAN_S = 60
BUDGET_MS = 1000 / 30
KIND_ORDER = ("execute", "resolve", "record", "guest", "submit_ahead", "mirror", "compile", "other")
COUNTERS = (
    ("dispatches", "Dispatches"), ("draws", "Draws"), ("skipped", "Skipped"),
    ("fallbacks", "Fallbacks"), ("generic_served", "Generic"), ("null_images", "Null images"),
    ("descriptors_written", "Descriptors"), ("table_slots_resolved", "Table slots"), ("barriers", "Barriers"),
    ("pipelines_missed", "Pipeline misses"), ("waits", "Compile waits"), ("submits", "Queue submits"),
    ("compiles", "BG compiles"), ("game_submits", "Title submits"), ("callbacks", "Callbacks"),
)
EVENTS = (("skipped", "skipped operations"), ("fallbacks", "fallbacks"), ("null_images", "null images"))
WAIT_NAMES = {
    "wait_gpu": "for the GPU", "wait_ops": "for operations", "wait_copies": "for copies",
    "wait_mirror": "for the mirror", "queue_lock": "for the queue lock", "vk_submit": "in vkQueueSubmit",
    "wait_label": "for a label", "wait_flip": "for a flip", "compile_wait": "for compilation",
}
BG, PANEL, EDGE = "#101722", "#192331", "#314053"
INK, MUTED = "#edf3fa", "#a7b9cc"
BLUE, GREEN, AMBER, RED = "#76c9ff", "#79e2b2", "#ffd074", "#ff8e95"
PALETTE = (BLUE, GREEN, AMBER, "#c0a2ff", "#81e0e2", "#ffaa80", "#a7c3ff", "#f6a7cc")
GPU_COLORS = dict(zip(("dispatch", "draw", "copy", "barrier", "pass", "other"), PALETTE))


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


class FrameFeed:
    def __init__(self):
        self.meta = {}
        self.reset()

    def reset(self):
        self.points = deque()
        self.recent = deque()
        self.worst = []
        self.latest = self.gpu = self.gpu_detailed = None
        self.last_present = None
        self.count = 0
        self.recent_ms = 0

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

        point = FramePoint(line["t"], line["wall_ms"], partial)
        self.points.append(point)
        while self.points[0].t < point.t - SPAN_S:
            self.points.popleft()

        self.latest = {key: value for key, value in line.items() if key != "paths"}
        if not point.partial:
            self.last_present = (line["frame"], line["t"])
            self.count += 1
            self.recent.append(point)
            self.recent_ms += point.wall_ms
            while self.recent[0].t < point.t - 5:
                self.recent_ms -= self.recent.popleft().wall_ms
            if len(self.worst) < 5 or point.wall_ms > self.worst[-1]["wall_ms"]:
                self.worst = sorted([*self.worst, self.latest], key=lambda item: -item["wall_ms"])[:5]

        if gpu := line.get("gpu"):
            self.gpu = (line["frame"], gpu)
            if gpu.get("detailed"):
                self.gpu_detailed = self.gpu

    def snapshot(self, mtime):
        worst = self.worst
        if self.latest and self.latest.get("partial"):
            worst = sorted([*worst, self.latest], key=lambda item: -item["wall_ms"])[:5]
        fps = len(self.recent) * 1000 / self.recent_ms if self.recent_ms > 0 else 0
        return FrameView(self.latest, tuple(self.points), tuple(worst), self.count, fps, self.gpu,
                         self.gpu_detailed, self.meta.get("gpu_every"), mtime)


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
    if ms >= 1000:
        return f"{ms / 1000:.1f} s"
    return f"{ms:.1f} ms" if ms < 100 else f"{ms:.0f} ms"


def words(name):
    return name.replace("_", " ")


def stage_phrase(stage):
    if stage in WAIT_NAMES:
        return "waiting " + WAIT_NAMES[stage]
    return "doing unclassified work" if stage == "other" else f"in {words(stage)}"


def stage_color(name):
    return PALETTE[zlib.crc32(name.encode("utf-8")) % len(PALETTE)]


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
        details.append(f"A {op['op']} with shader {op['shader']} has been open for {human_ms(op['ms'])}.")
    locations = sorted(line.get("now", {}).items(), key=lambda item: -item[1]["ms"])
    for kind, entry in locations[:2]:
        if entry["ms"] >= 100:
            activity = stage_phrase(entry["at"].split(";")[-1])
            details.append(f"At the sample, the {words(kind)} thread had been {activity} for {human_ms(entry['ms'])}.")
    for key, label in EVENTS:
        if total := event_count(line, key):
            first = next(iter(line.get(key, [])), {})
            cause = f" ({first['cause']})" if first.get("cause") else ""
            details.append(f"It logged {total:,} {label}{cause}.")
    if stalls := len(line.get("stalls", [])) + line.get("stalls_more", 0):
        details.append(f"Compilation blocked work {stalls:,} time{'s' if stalls != 1 else ''} "
                       f"for {human_ms(line.get('stall_ms', 0))} in total.")
    return " ".join([intro, *details])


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
    def __init__(self, tk, root, directory, alive):
        self.tk, self.root = tk, root
        self.alive = alive
        self.updates = LatestView()
        self.stop = threading.Event()
        self.view = None
        self.family = root.tk.call("font", "actual", "TkDefaultFont", "-family")
        root.title("Frame Profile Live")
        root.configure(bg=BG, takefocus=False)
        width = min(1360, root.winfo_screenwidth() - 80)
        height = min(1380, root.winfo_screenheight() - 100)
        root.geometry(f"{width}x{height}")
        root.minsize(min(860, width), 390)
        self.build(directory)
        self.focus_handler = show_without_focus(root)
        threading.Thread(target=read_frames, args=(directory / "frames.jsonl", self.updates, self.stop),
                         daemon=True).start()
        self.refresh()

    def font(self, size, bold=False):
        return (self.family, size, "bold" if bold else "normal")

    def label(self, parent, text="", color=INK, size=10, bold=False, bg=PANEL, wrap=True):
        label = self.tk.Label(parent, text=text, fg=color, bg=bg, font=self.font(size, bold),
                              anchor="w", justify="left", bd=0, takefocus=False)
        if wrap:
            label.bind("<Configure>", lambda event: label.configure(wraplength=event.width))
        return label

    def card(self, row, title, grow=False, column=None, weight=1):
        card = self.tk.Frame(row, bg=PANEL, highlightthickness=1, highlightbackground=EDGE)
        if column is None:
            card.pack(side="left", fill="both", expand=grow, padx=5)
        else:
            row.columnconfigure(column, weight=weight, uniform="cards")
            card.grid(row=0, column=column, sticky="nsew", padx=5)
        self.label(card, title, BLUE, 10, True).pack(fill="x", padx=13, pady=(10, 7))
        return card

    def row(self):
        row = self.tk.Frame(self.content, bg=BG)
        row.pack(fill="x", padx=12, pady=(0, 10))
        return row

    def canvas(self, card, height, draw):
        canvas = self.tk.Canvas(card, bg=PANEL, height=height, width=1, bd=0, highlightthickness=0, takefocus=False)
        canvas.pack(fill="x", padx=13, pady=(0, 10))
        canvas.bind("<Configure>", lambda event: draw(canvas))
        return canvas

    def body(self, card):
        body = self.label(card, "Waiting for frame data", MUTED)
        body.pack(fill="x", padx=13, pady=(0, 12))
        return body

    def build(self, directory):
        tk, root = self.tk, self.root
        header = tk.Frame(root, bg=BG)
        header.pack(fill="x", padx=17, pady=14)
        self.status = self.label(header, "Waiting for frames.jsonl", MUTED, 10, True, bg=BG, wrap=False)
        self.status.pack(side="right")
        self.label(header, "Frame Profile Live", INK, 17, True, bg=BG).pack(side="left", fill="x")
        self.label(header, directory.name, MUTED, bg=BG).pack(side="left", padx=16, fill="x", expand=True)

        page = tk.Canvas(root, bg=BG, bd=0, highlightthickness=0, takefocus=False)
        scroll = tk.Scrollbar(root, command=page.yview, takefocus=False, bg=EDGE, troughcolor=BG)
        scroll.pack(side="right", fill="y")
        page.pack(side="left", fill="both", expand=True)
        page.configure(yscrollcommand=scroll.set)
        self.content = tk.Frame(page, bg=BG)
        item = page.create_window(0, 0, anchor="nw", window=self.content)
        self.content.bind("<Configure>", lambda event: page.configure(scrollregion=page.bbox(item)))
        page.bind("<Configure>", lambda event: page.itemconfigure(item, width=event.width))
        def wheel(event):
            if event.delta:
                direction = -1 if event.delta > 0 else 1
                page.yview_scroll(direction * max(1, abs(event.delta) // 120), "units")

        root.bind("<MouseWheel>", wheel)
        root.bind("<Button-4>", lambda event: page.yview_scroll(-1, "units"))
        root.bind("<Button-5>", lambda event: page.yview_scroll(1, "units"))

        row = self.row()
        current = self.card(row, "Current frame")
        self.big = self.label(current, "—", MUTED, 32, True)
        self.big.pack(fill="x", padx=13)
        self.frame_details = self.body(current)
        self.frame_details.configure(width=25)
        self.rate = self.label(current, "", MUTED, 12, True)
        self.rate.pack(fill="x", padx=13, pady=(0, 12))
        self.chart = self.canvas(self.card(row, "Frame time · last 60 s", grow=True), 145, self.draw_chart)

        row = self.row()
        self.threads = self.canvas(self.card(row, "Where the frame went · by thread, then by stage", grow=True),
                                   235, self.draw_threads)
        counts = self.card(row, "Counts in this frame")
        grid = tk.Frame(counts, bg=PANEL)
        grid.pack(fill="both", expand=True, padx=9, pady=(0, 10))
        self.counters = {}
        for index, (key, name) in enumerate(COUNTERS):
            cell = tk.Frame(grid, bg=PANEL, width=84, height=43)
            cell.grid(row=index // 3, column=index % 3, sticky="nsew", padx=4, pady=1)
            cell.pack_propagate(False)
            value = self.label(cell, "—", INK, 13, True, wrap=False)
            value.pack(fill="x")
            self.label(cell, name, MUTED, 8, wrap=False).pack(fill="x")
            self.counters[key] = value

        row = self.row()
        self.waits = self.body(self.card(row, "Named waits and current thread locations", column=0, weight=4))
        self.submits = self.body(self.card(row, "Why queue submits left", column=1, weight=2))
        gpu = self.card(row, "GPU", column=2, weight=4)
        self.gpu = self.body(gpu)
        self.gpu_chart = self.canvas(gpu, 17, self.draw_gpu)
        self.gpu_ops = self.body(gpu)

        row = self.row()
        self.compiles = self.body(self.card(row, "Compilations, fallbacks and null images", column=0))
        self.memory = self.body(self.card(row, "Memory and title activity", column=1))
        self.worst = self.body(self.card(self.row(), "Five worst frames", grow=True))
        for label, width in ((self.waits, 36), (self.submits, 22), (self.gpu, 31),
                             (self.compiles, 42), (self.memory, 36), (self.worst, 50)):
            label.configure(width=width)

    def draw_chart(self, canvas):
        canvas.delete("all")
        width, height = canvas.winfo_width(), canvas.winfo_height()
        points = self.view.points if self.view else ()
        if not points:
            canvas.create_text(width / 2, height / 2, text="Waiting for frames", fill=MUTED, font=self.font(10))
            return

        left, top, bottom = 58, 11, height - 21
        span = width - left - 20
        if span <= 0:
            return
        walls = sorted(point.wall_ms for point in points)
        high = max(2 * BUDGET_MS, walls[int(0.98 * (len(walls) - 1))] * 1.15)

        def scale(ms):
            return bottom - min(ms, high) / high * (bottom - top)

        for fraction in (0, 0.25, 0.5, 0.75, 1):
            ms = fraction * high
            y = scale(ms)
            canvas.create_line(left, y, left + span, y, fill=EDGE)
            axis_label = f"{ms / 1000:.1f} s" if ms >= 1000 else f"{ms:.0f} ms"
            canvas.create_text(left - 5, y, anchor="e", text=axis_label,
                               fill=MUTED, font=self.font(8))

        start = points[-1].t - SPAN_S
        columns = {}
        for point in points:
            x = int((point.t - start) / SPAN_S * span)
            previous = columns.get(x)
            if previous is None or point.partial or point.wall_ms > previous.wall_ms:
                columns[x] = point
        for x, point in columns.items():
            end = left + x
            color = self.frame_color(point.wall_ms, point.partial, BLUE)
            canvas.create_line(end, scale(point.wall_ms), end, bottom, fill=color, width=2)
        budget = scale(BUDGET_MS)
        canvas.create_line(left, budget, left + span, budget, dash=(4, 3), fill=GREEN)
        canvas.create_text(left + span - 4, budget - 8, anchor="e", text="33 ms target", fill=GREEN, font=self.font(8))
        for seconds in range(0, SPAN_S + 1, 10):
            x = left + span * (1 - seconds / SPAN_S)
            canvas.create_text(x, bottom + 11, text=f"−{seconds} s" if seconds else "now",
                               fill=MUTED, font=self.font(8))

    def draw_threads(self, canvas):
        canvas.delete("all")
        line = self.view.latest if self.view else None
        if line is None:
            canvas.create_text(0, 12, text="Waiting for thread samples", anchor="w", fill=MUTED, font=self.font(10))
            return
        width = canvas.winfo_width()
        left, right = 125, width - 155
        if right <= left:
            return
        wall = max(line["wall_ms"], 1e-6)
        threads = line.get("by_thread", {})
        stages = ranked(line.get("stages", {}))[:6]
        kinds = sorted(threads, key=lambda name: KIND_ORDER.index(name) if name in KIND_ORDER else len(KIND_ORDER))
        height = 19
        canvas.configure(height=max(105, (len(kinds) + len(stages) + 1) * height + 5))
        y = height / 2

        def text(x, value, anchor="w", color=INK, bold=False):
            canvas.create_text(x, y, text=value, anchor=anchor, fill=color, font=self.font(9, bold))

        for name in kinds:
            entry = threads[name]
            count = entry.get("n", 1)
            total = wall * max(count, 1)
            durations = entry.get("wall", {})
            text(0, f"{words(name)} ×{count}" if count > 1 else words(name), bold=True)
            canvas.create_rectangle(left, y - 6, right, y + 6, fill=EDGE, outline="")
            x = left
            for stage, ms in ranked(durations):
                if stage == "idle":
                    continue
                edge = min(right, x + (right - left) * ms / total)
                if edge - x >= 0.5:
                    canvas.create_rectangle(x, y - 6, edge, y + 6, fill=stage_color(stage), outline="")
                    name_text = words(stage)
                    if edge - x > 10 + 7 * len(name_text):
                        text(x + 3, name_text, color=BG, bold=True)
                    x = edge
            idle = durations.get("idle", 0) / total
            text(width, f"CPU {human_ms(entry.get('cpu', 0))} · {idle:.0%} idle", "e", MUTED)
            y += height
        text(0, f"{words(line.get('stage_thread', 'execute')).capitalize()} thread stages", color=BLUE, bold=True)
        y += height
        for stage, ms in stages:
            text(0, words(stage))
            edge = left + (right - left) * min(ms / wall, 1)
            canvas.create_rectangle(left, y - 5, edge, y + 5, fill=stage_color(stage), outline="")
            text(width, f"{human_ms(ms)} · {ms / wall:.0%}", "e")
            y += height

    def draw_gpu(self, canvas):
        canvas.delete("all")
        detailed = self.view.gpu_detailed if self.view else None
        if not detailed:
            return
        _, gpu = detailed
        categories = ranked(gpu.get("by", {}))
        total = sum(ms for _, ms in categories)
        if total <= 0:
            return
        width = canvas.winfo_width()
        x = 0
        for name, ms in categories:
            end = x + width * ms / total
            color = GPU_COLORS.get(name, MUTED)
            canvas.create_rectangle(x, 1, end, 16, fill=color, outline="")
            if end - x > 10 + 8 * len(name):
                canvas.create_text(x + 4, 8, anchor="w", text=name, fill=BG, font=self.font(8, True))
            x = end

    @staticmethod
    def frame_color(ms, partial, normal=GREEN):
        if partial or ms > 2 * BUDGET_MS:
            return RED
        return AMBER if ms > BUDGET_MS else normal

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
        if view and view.latest:
            line = view.latest
            if line.get("partial"):
                status = f"Frame {line['frame']} not presented for {line['wall_ms'] / 1000:.1f} s"
                self.status.configure(text=status, fg=RED)
            elif view.mtime is not None and time.time() - view.mtime >= 5:
                self.status.configure(text="No new frame for at least 5 s", fg=MUTED)
            else:
                self.status.configure(text=f"Live · {view.count:,} frames", fg=GREEN)
        elif view and view.mtime is not None:
            self.status.configure(text="Waiting for the first frame", fg=MUTED)
        self.root.after(REFRESH_MS, self.refresh)

    def render(self, view):
        line = view.latest
        wall = line["wall_ms"]
        partial = line.get("partial")
        self.big.configure(text=human_ms(wall), fg=self.frame_color(wall, partial))
        detail = f"Frame {line['frame']:,} at {line['t']:.1f} s"
        if op := line.get("open_op"):
            detail += f"\nIn {op['op']} {op['shader']} for {human_ms(op['ms'])}"
        self.frame_details.configure(text=detail)
        rate = f"{view.fps:.1f} frames/s" + (" before the stall" if partial and view.count else "")
        self.rate.configure(text=rate if view.count else "Waiting for a present")

        counts = line.get("counts", {})
        for key, widget in self.counters.items():
            value = counts.get(key, 0)
            color = RED if value and key in ("skipped", "fallbacks", "waits", "null_images") else INK
            widget.configure(text=f"{value:,}", fg=color)

        rows = [f"{words(kind)} now in {entry['at'].replace(';', ' › ')} for {human_ms(entry['ms'])}"
                for kind, entry in line.get("now", {}).items()]
        for ms, kind, name, count, where in top_waits(line):
            row = f"{words(kind)} · {name} · {human_ms(ms)} ({ms / max(wall, 1e-6):.0%}) ×{count:,}"
            rows.append(row + (f" in {words(where)}" if where else ""))
        self.waits.configure(text="\n".join(rows) if rows else "No named waits in this frame", fg=INK)

        reasons = line.get("submits_by", {})
        rows = [f"{sum(reasons.values()):,} recording-side submits · {counts.get('submits', 0):,} vkQueueSubmit"]
        rows.extend(f"{words(reason)}  {count:,}" for reason, count in ranked(reasons))
        self.submits.configure(text="\n".join(rows), fg=INK)

        if view.gpu:
            frame, gpu = view.gpu
            text = (f"Frame {frame:,} · {gpu['busy_ms']:.1f} ms busy of {gpu['span_ms']:.1f} ms\n"
                    f"{gpu.get('idle_ms', 0):.1f} ms idle · {gpu.get('buffers', 0):,} command buffers")
            if gpu.get("stamps_lost"):
                text += f" · {gpu['stamps_lost']:,} stamps lost"
        else:
            text = "GPU timestamps disabled" if view.gpu_every == 0 else "Waiting for GPU timestamps"
        self.gpu.configure(text=text, fg=INK)
        if view.gpu_detailed:
            frame, gpu = view.gpu_detailed
            rows = [" · ".join(f"{name} {ms:.1f} ms" for name, ms in ranked(gpu.get("by", {}))),
                    f"Top operations · frame {frame:,}"]
            rows.extend(f"{item['op']} {item['shader']} ×{item['n']:,} · {item['ms']:.2f} ms"
                        for item in gpu.get("top", [])[:5])
            self.gpu_ops.configure(text="\n".join(filter(None, rows)), fg=INK)
        else:
            self.gpu_ops.configure(text="No detailed GPU sample", fg=MUTED)

        self.compiles.configure(text=self.compile_text(line), fg=INK)
        self.memory.configure(text=self.memory_text(line), fg=INK)
        self.worst.configure(text="\n\n".join(map(explain_frame, view.worst)), fg=INK)
        self.draw_chart(self.chart)
        self.draw_threads(self.threads)
        self.draw_gpu(self.gpu_chart)

    @staticmethod
    def compile_text(line):
        compiles = line.get("compiles", {})
        stalls = line.get("stalls", [])
        rows = [f"Background · {compiles.get('background', 0):,} compiles, "
                f"{compiles.get('driver_ms', 0):.1f} ms in the driver, {compiles.get('words', 0):,} words",
                f"Blocking · {len(stalls) + line.get('stalls_more', 0):,} compiles, "
                f"{human_ms(line.get('stall_ms', 0))}",
                f"Translations · {compiles.get('translations', 0):,}, {human_ms(compiles.get('translate_ms', 0))}"]
        rows.extend(f"  {item['op']} {item['shader']} · {human_ms(item['ms'])} · {item['cause']}" for item in stalls[:4])
        for key, name in EVENTS:
            rows.append(f"{name.capitalize()} · {event_count(line, key):,}")
            for item in line.get(key, [])[:3]:
                detail = f" · {item['detail']}" if item.get("detail") else ""
                rows.append(f"  {item['op']} {item['shader']} ×{item.get('n', 1):,} · {item['cause']}{detail}")
        return "\n".join(rows)

    @staticmethod
    def memory_text(line):
        memory = line.get("memory", {})
        title = line.get("game", {})
        rss = memory.get("rss_mib")
        ram = f"RAM {rss:,} MiB" if rss is not None else "RAM unavailable"
        if (commit := memory.get("private_commit_mib")) is not None:
            ram += f" · Private commit {commit:,} MiB"
        rows = [
            ram,
            f"VRAM {memory.get('vram_mib', 0):,} / {memory.get('vram_budget_mib', 0):,} MiB",
            f"Mirror {memory.get('mirror_mib', 0):,} MiB resident · "
            f"+{memory.get('mirror_bound_mib', 0):.1f} / −{memory.get('mirror_unbound_mib', 0):.1f} MiB",
            f"Pipelines {memory.get('pipelines', 0):,}",
            f"Title · submits {title.get('submits', 0):,} · flips {title.get('flips', 0):,} · "
            f"flip wait {human_ms(title.get('flip_wait_ms', 0))} · flips behind {title.get('flips_behind', 0):,}",
        ]
        if cpu := [f"{words(kind)} {human_ms(ms)}" for kind, ms in ranked(line.get("threads", {})) if ms >= 0.5]:
            rows.append("CPU · " + " · ".join(cpu))
        return "\n".join(rows)


def main():
    parser = argparse.ArgumentParser(description="View a KYTY_FRAME_PROFILE directory live.")
    parser.add_argument("directory", type=Path, help="directory containing frames.jsonl")
    parser.add_argument("--pid", type=int, help="close when this process exits")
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
            window = LiveWindow(tk, root, args.directory.resolve(), alive)
            try:
                root.mainloop()
            finally:
                window.stop.set()
    except (OSError, tk.TclError) as error:
        parser.exit(1, f"Frame profile window: {error}\n")


if __name__ == "__main__":
    main()
