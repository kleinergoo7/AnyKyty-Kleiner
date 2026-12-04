import collections
import ctypes
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

import title_run
from native_title_fixture import write_package

SKIP = 77
TITLE_ID = "TEST00001"
RUN_SECONDS = 300
DELAYED_FIRST_FLIP_VBLANKS = 1_000_000
TERMINATED_EXIT_CODE = 3
WINDOW_SECONDS = 120
PRESENT_SECONDS = 120
PRESENTED_FRAMES = 30
FRAME_COUNT = re.compile(r"\| FPS: [0-9.]+ \(([0-9]+)\)$")
END_SECONDS = 60
CANCEL_SECONDS = 15
RELEASE_SECONDS = 10
STILL_ACTIVE = 259
LIBRARIES = ("libc.prx", "libkernel.prx", "libSceVideoOut.prx", "libSceAgcDriver.prx")
LAYER_INSERTED = 'Insert instance layer "VK_LAYER_KHRONOS_validation"'
LAYER_MISSING = "was not found but was requested by env var VK_INSTANCE_LAYERS"
VALIDATION_ERROR = re.compile(r"Validation Error: \[ (\S+) \]")
RUN_LOGS = ("stdout.log", "stderr.log")


class Failure(Exception):
    pass


def require(condition, message):
    if not condition:
        raise Failure(message)


class Windows:
    def __init__(self):
        from ctypes import wintypes

        self.wintypes = wintypes
        self.kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        self.user32 = ctypes.WinDLL("user32", use_last_error=True)
        self.kernel32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
        self.kernel32.CreateToolhelp32Snapshot.argtypes = (wintypes.DWORD, wintypes.DWORD)
        self.kernel32.OpenProcess.restype = wintypes.HANDLE
        self.kernel32.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
        self.kernel32.CloseHandle.argtypes = (wintypes.HANDLE,)
        self.kernel32.TerminateProcess.argtypes = (wintypes.HANDLE, wintypes.UINT)
        self.kernel32.QueryFullProcessImageNameW.argtypes = (wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD))
        self.kernel32.CreateFileW.restype = wintypes.HANDLE
        self.kernel32.CreateFileW.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
        self.kernel32.GetConsoleWindow.restype = wintypes.HWND
        self.kernel32.GetConsoleProcessList.argtypes = (ctypes.POINTER(wintypes.DWORD), wintypes.DWORD)
        self.kernel32.GetExitCodeProcess.argtypes = (wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD))
        self.user32.ShowWindow.argtypes = (wintypes.HWND, ctypes.c_int)
        self.user32.PostMessageW.argtypes = (wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
        self.user32.GetWindowThreadProcessId.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.DWORD))
        self.user32.IsWindowVisible.argtypes = (wintypes.HWND,)
        self.user32.GetWindowTextW.argtypes = (wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
        self.window_callback = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
        self.user32.EnumWindows.argtypes = (self.window_callback, wintypes.LPARAM)

        class ProcessEntry(ctypes.Structure):
            _fields_ = [("size", wintypes.DWORD), ("usage", wintypes.DWORD), ("process", wintypes.DWORD), ("heap", ctypes.c_size_t),
                        ("module", wintypes.DWORD), ("threads", wintypes.DWORD), ("parent", wintypes.DWORD), ("priority", wintypes.LONG),
                        ("flags", wintypes.DWORD), ("executable", wintypes.WCHAR * 260)]

        self.ProcessEntry = ProcessEntry
        self.kernel32.Process32FirstW.argtypes = (wintypes.HANDLE, ctypes.POINTER(ProcessEntry))
        self.kernel32.Process32NextW.argtypes = (wintypes.HANDLE, ctypes.POINTER(ProcessEntry))

    def image(self, process):
        handle = self.kernel32.OpenProcess(0x1000, False, process)
        if not handle:
            return None
        try:
            size = self.wintypes.DWORD(32768)
            buffer = ctypes.create_unicode_buffer(size.value)
            if not self.kernel32.QueryFullProcessImageNameW(handle, 0, buffer, ctypes.byref(size)):
                return None
            return os.path.normcase(os.path.realpath(buffer.value))
        finally:
            self.kernel32.CloseHandle(handle)

    def processes_under(self, directory):
        prefix = os.path.normcase(os.path.realpath(directory)) + os.sep
        snapshot = self.kernel32.CreateToolhelp32Snapshot(2, 0)
        require(snapshot and snapshot != self.wintypes.HANDLE(-1).value, f"cannot list processes: error {ctypes.get_last_error()}")
        found = []
        try:
            entry = self.ProcessEntry()
            entry.size = ctypes.sizeof(entry)
            more = self.kernel32.Process32FirstW(snapshot, ctypes.byref(entry))
            while more:
                image = self.image(entry.process)
                if image is not None and image.startswith(prefix):
                    found.append((entry.process, image))
                more = self.kernel32.Process32NextW(snapshot, ctypes.byref(entry))
        finally:
            self.kernel32.CloseHandle(snapshot)
        return found

    def visible_windows(self, process):
        found = []

        def visit(window, _):
            owner = self.wintypes.DWORD()
            self.user32.GetWindowThreadProcessId(window, ctypes.byref(owner))
            if owner.value == process and self.user32.IsWindowVisible(window):
                found.append(window)
            return True

        self.user32.EnumWindows(self.window_callback(visit), 0)
        return found

    def title(self, window):
        buffer = ctypes.create_unicode_buffer(512)
        self.user32.GetWindowTextW(window, buffer, len(buffer))
        return buffer.value

    def frames_shown(self, windows):
        counts = [int(match.group(1)) for window in windows if (match := FRAME_COUNT.search(self.title(window)))]
        return max(counts, default=0)

    def close(self, window):
        require(self.user32.PostMessageW(window, 0x0010, 0, 0), f"cannot post WM_CLOSE: error {ctypes.get_last_error()}")

    def terminate(self, process, code):
        handle = self.kernel32.OpenProcess(0x0001, False, process)
        require(handle, f"cannot open process {process} for termination: error {ctypes.get_last_error()}")
        try:
            require(self.kernel32.TerminateProcess(handle, code), f"cannot terminate process {process}: error {ctypes.get_last_error()}")
        finally:
            self.kernel32.CloseHandle(handle)

    def watch(self, process):
        handle = self.kernel32.OpenProcess(0x00101000, False, process)
        require(handle, f"cannot open process {process}: error {ctypes.get_last_error()}")
        return handle

    def exit_code(self, handle):
        code = self.wintypes.DWORD()
        require(self.kernel32.GetExitCodeProcess(handle, ctypes.byref(code)), f"cannot read an exit code: error {ctypes.get_last_error()}")
        return None if code.value == STILL_ACTIVE else code.value

    def console_processes(self):
        ids = (self.wintypes.DWORD * 4096)()
        count = self.kernel32.GetConsoleProcessList(ids, len(ids))
        require(0 < count <= len(ids), f"cannot list the processes attached to the console: error {ctypes.get_last_error()}")
        return set(ids[:count])

    def open_exclusively(self, path):
        handle = self.kernel32.CreateFileW(str(path), 0x80000000, 0, None, 3, 0x02000000, None)
        if handle == self.wintypes.HANDLE(-1).value:
            return ctypes.get_last_error()
        self.kernel32.CloseHandle(handle)
        return 0

    def ensure_console(self):
        if self.kernel32.GetConsoleWindow():
            return
        if self.kernel32.AllocConsole():
            window = self.kernel32.GetConsoleWindow()
            if window:
                self.user32.ShowWindow(window, 0)


def vulkan_devices():
    try:
        vulkan = ctypes.WinDLL("vulkan-1")
    except OSError:
        return 0

    class ApplicationInfo(ctypes.Structure):
        _fields_ = [("type", ctypes.c_int), ("next", ctypes.c_void_p), ("name", ctypes.c_char_p), ("version", ctypes.c_uint32),
                    ("engine", ctypes.c_char_p), ("engine_version", ctypes.c_uint32), ("api", ctypes.c_uint32)]

    class InstanceCreateInfo(ctypes.Structure):
        _fields_ = [("type", ctypes.c_int), ("next", ctypes.c_void_p), ("flags", ctypes.c_uint32), ("application", ctypes.POINTER(ApplicationInfo)),
                    ("layer_count", ctypes.c_uint32), ("layers", ctypes.c_void_p), ("extension_count", ctypes.c_uint32), ("extensions", ctypes.c_void_p)]

    vulkan.vkCreateInstance.restype = ctypes.c_int
    vulkan.vkCreateInstance.argtypes = (ctypes.POINTER(InstanceCreateInfo), ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p))
    vulkan.vkEnumeratePhysicalDevices.restype = ctypes.c_int
    vulkan.vkEnumeratePhysicalDevices.argtypes = (ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32), ctypes.c_void_p)
    vulkan.vkDestroyInstance.argtypes = (ctypes.c_void_p, ctypes.c_void_p)
    application = ApplicationInfo(0, None, b"title_run_native", 1, None, 0, (1 << 22) | (3 << 12))
    info = InstanceCreateInfo(1, None, 0, ctypes.pointer(application), 0, None, 0, None)
    instance = ctypes.c_void_p()
    if vulkan.vkCreateInstance(ctypes.byref(info), None, ctypes.byref(instance)) != 0:
        return 0
    try:
        count = ctypes.c_uint32()
        if vulkan.vkEnumeratePhysicalDevices(instance, ctypes.byref(count), None) not in (0, 5):
            return 0
        return count.value
    finally:
        vulkan.vkDestroyInstance(instance, None)


class Layout:
    def __init__(self, build, windows):
        self.build = build
        self.launch = None
        self.windowed = []
        self.root = build / "Testing" / "title_run_native"
        for process, image in windows.processes_under(self.root):
            print(f"terminating {image} (process {process}) left by an earlier run", flush=True)
            windows.terminate(process, 1)
        if self.root.exists():
            try:
                title_run.retry_while_locked(lambda: shutil.rmtree(self.root), f"cannot clear {self.root}")
            except OSError as error:
                raise Failure(str(error)) from error
        self.games = self.root / "games"
        self.package = self.games / TITLE_ID
        self.out = self.root / "out"
        self.work = self.out / "work" / TITLE_ID
        self.logs = self.root / "logs"
        self.titles = self.root / "titles.json"
        self.logs.mkdir(parents=True)
        self.out.mkdir()
        self.titles.write_text("{}\n", encoding="utf-8")
        write_package(self.package, TITLE_ID)


class Launch:
    def __init__(self, layout, windows, name):
        self.layout = layout
        self.windows = windows
        self.name = name
        self.log_path = layout.logs / f"{name}.log"
        command = [sys.executable, "-u", str(ROOT / "tools/title_run.py"), TITLE_ID, "--games", str(layout.games), "--build", str(layout.build),
                   "--out", str(layout.out), "--runs", "1", "--seconds", str(RUN_SECONDS), "--titles", str(layout.titles)]
        with self.log_path.open("wb") as log:
            self.process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
                                            creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
        layout.launch = self

    def text(self):
        return self.log_path.read_text(encoding="utf-8", errors="replace")

    def wait(self, seconds):
        try:
            return self.process.wait(timeout=seconds)
        except subprocess.TimeoutExpired:
            self.stop()
            raise Failure(f"{self.name}: title_run did not end within {seconds} s:\n{self.text()[-4000:]}")

    def stop(self):
        if self.process.poll() is not None:
            return
        try:
            os.kill(self.process.pid, signal.CTRL_BREAK_EVENT)
            self.process.wait(timeout=CANCEL_SECONDS)
        except (OSError, subprocess.TimeoutExpired):
            self.process.kill()
            self.process.wait()

    def started(self):
        deadline = time.monotonic() + WINDOW_SECONDS
        while time.monotonic() < deadline:
            require(self.process.poll() is None, f"{self.name}: title_run ended before the title started:\n{self.text()[-4000:]}")
            found = self.windows.processes_under(self.layout.work)
            if found:
                return found[0][0]
            time.sleep(0.01)
        raise Failure(f"{self.name}: the title did not start within {WINDOW_SECONDS} s")

    def window(self):
        deadline = time.monotonic() + WINDOW_SECONDS
        while time.monotonic() < deadline:
            require(self.process.poll() is None, f"{self.name}: title_run ended before the title opened its window:\n{self.text()[-4000:]}")
            for process, _ in self.windows.processes_under(self.layout.work):
                shown = self.windows.visible_windows(process)
                if shown:
                    self.layout.windowed.append(self)
                    return process, shown
            time.sleep(0.2)
        raise Failure(f"{self.name}: the title opened no window within {WINDOW_SECONDS} s")

    def presenting(self, process, shown):
        deadline = time.monotonic() + PRESENT_SECONDS
        while time.monotonic() < deadline:
            require(self.process.poll() is None, f"{self.name}: title_run ended before the title presented:\n{self.text()[-4000:]}")
            frames = self.windows.frames_shown(shown)
            if frames >= PRESENTED_FRAMES:
                return frames
            time.sleep(0.2)
            shown = self.windows.visible_windows(process) or shown
        raise Failure(f"{self.name}: the window title shows {self.windows.frames_shown(shown)} presented frames after {PRESENT_SECONDS} s")

    def summary(self):
        written = re.findall(r"^written to (.+)$", self.text(), re.MULTILINE)
        require(written, f"{self.name}: title_run named no output directory:\n{self.text()[-4000:]}")
        output = Path(written[-1].strip())
        return output, json.loads((output / "summary.json").read_text(encoding="utf-8"))

    def run(self):
        output, summary = self.summary()
        title = summary["titles"].get(TITLE_ID)
        require(title is not None and len(title["runs"]) == 1, f"{self.name}: summary.json holds no run of {TITLE_ID}: {summary}")
        return output, title["runs"][0]


def closed_by_user(layout, windows, name):
    launch = Launch(layout, windows, name)
    process, shown = launch.window()
    launch.presenting(process, shown)
    for window in windows.visible_windows(process) or shown:
        windows.close(window)
    code = launch.wait(END_SECONDS)
    require(code == 0, f"{name}: title_run exited with {code}:\n{launch.text()[-4000:]}")
    output, run = launch.run()
    require(run["outcome"] == "exited" and run["exit_code"] == 0, f"{name}: expected a clean exit after the window closed, got {run}")
    report = json.loads((output / TITLE_ID / "run1" / title_run.REPORT_FILE).read_text(encoding="utf-8"))
    require(report["run"]["exit"] == "clean" and report["run"]["exitCode"] == 0 and report["stop"]["reason"] == "quit-requested",
            f"{name}: the run report does not record a closed window: {report['run']} {report['stop']}")
    require(report["run"]["stage"] == "presents" and report["run"]["framesPresented"] > 0,
            f"{name}: the title presented no frame before its window closed: {report['run']}")
    return f"{name}: exited 0 after the window closed, {report['run']['framesPresented']} frames presented"


def terminated(layout, windows, name):
    launch = Launch(layout, windows, name)
    process, shown = launch.window()
    launch.presenting(process, shown)
    windows.terminate(process, TERMINATED_EXIT_CODE)
    ended = time.monotonic()
    code = launch.wait(END_SECONDS)
    require(code == 0, f"{name}: title_run exited with {code}:\n{launch.text()[-4000:]}")
    _, run = launch.run()
    require(run["outcome"] == "crashed" and run["exit_code"] == TERMINATED_EXIT_CODE,
            f"{name}: expected a crashed run with exit code {TERMINATED_EXIT_CODE}, got {run}")
    require(f"{TITLE_ID} run1: crashed" in launch.text(), f"{name}: title_run did not report the abnormal end:\n{launch.text()[-4000:]}")
    return f"{name}: crashed with exit code {run['exit_code']}, title_run ended {time.monotonic() - ended:.1f} s after the termination"


def cancel(launch, windows, process):
    attached = windows.console_processes()
    require(launch.process.pid in attached, f"{launch.name}: title_run is not attached to the test's console, so Ctrl+Break cannot reach it")
    require(process not in attached, f"{launch.name}: the title is attached to title_run's console, so Ctrl+Break would reach it too")
    handle = windows.watch(process)
    try:
        cancelled = time.monotonic()
        os.kill(launch.process.pid, signal.CTRL_BREAK_EVENT)
        code = launch.wait(CANCEL_SECONDS)
        elapsed = time.monotonic() - cancelled
        ended = windows.exit_code(handle)
    finally:
        windows.kernel32.CloseHandle(handle)
    require(code == title_run.CANCELLED_EXIT, f"{launch.name}: title_run exited with {code} instead of {title_run.CANCELLED_EXIT}:\n{launch.text()[-4000:]}")
    require(ended == title_run.KILLED_EXIT,
            f"{launch.name}: the title ended with {ended}, not with {title_run.KILLED_EXIT} from title_run terminating its job")
    _, summary = launch.summary()
    require(summary.get("cancelled") == {"title": TITLE_ID, "name": "AnyPS5 native launch fixture", "run": 1},
            f"{launch.name}: summary.json does not record the cancelled run: {summary.get('cancelled')}")
    require(summary["titles"] == {}, f"{launch.name}: a cancelled first run left a recorded run: {summary['titles']}")
    require(f"{TITLE_ID} run1: cancelled" in launch.text(), f"{launch.name}: title_run did not report the cancellation:\n{launch.text()[-4000:]}")
    return f"title_run exited {code} {elapsed:.1f} s after Ctrl+Break and terminated the title, which is outside its console"


def cancelled_while_starting(layout, windows, name):
    launch = Launch(layout, windows, name)
    process = launch.started()
    opened = bool(windows.visible_windows(process))
    return f"{name}: {cancel(launch, windows, process)}; sent as the title process appeared, {'after' if opened else 'before'} its window opened"


def cancelled_before_first_present(layout, windows, name):
    write_package(layout.package, TITLE_ID, DELAYED_FIRST_FLIP_VBLANKS)
    try:
        launch = Launch(layout, windows, name)
        process, shown = launch.window()
        frames = windows.frames_shown(windows.visible_windows(process) or shown)
        require(frames == 0, f"{name}: the title had presented {frames} frames before the cancellation")
        return f"{name}: {cancel(launch, windows, process)}; sent before the first flip"
    finally:
        write_package(layout.package, TITLE_ID)


def held_files(layout, windows):
    lock_path = layout.out / "work" / f"{TITLE_ID}.lock"
    try:
        lock = title_run.lock_work(lock_path)
    except OSError as error:
        return [(lock_path, error)]
    if lock is None:
        return [(lock_path, "locked")]
    lock.close()
    held = [(path, error) for path in sorted(layout.work.rglob("*")) if path.is_file() and (error := windows.open_exclusively(path))]
    if held:
        return held
    moved = layout.work.with_name(f"{TITLE_ID}-released")
    try:
        os.replace(layout.work, moved)
    except OSError as error:
        return [(layout.work, error)]
    started = time.monotonic()
    try:
        title_run.retry_while_locked(lambda: os.replace(moved, layout.work), f"cannot move {moved} back")
    except OSError as error:
        raise Failure(str(error)) from error
    if time.monotonic() - started >= 0.2:
        print(f"moving {moved} back waited {time.monotonic() - started:.1f} s for another process", flush=True)
    return []


def check_released(layout, windows, name):
    remaining = windows.processes_under(layout.out)
    require(not remaining, f"{name}: processes remain under {layout.out}: {remaining}")
    started, first = time.monotonic(), None
    while held := held_files(layout, windows):
        first = first or held
        require(time.monotonic() - started < RELEASE_SECONDS,
                f"{name}: files are still held {RELEASE_SECONDS} s after every process under {layout.out} ended: {held[:10]}")
        time.sleep(0.2)
    waited = time.monotonic() - started
    if first:
        print(f"{name}: another process held {first[:3]} after the run ended; released after {waited:.1f} s", flush=True)


def reap(layout, windows):
    if layout.launch is not None:
        layout.launch.stop()
    for process, _ in windows.processes_under(layout.out):
        try:
            windows.terminate(process, 1)
        except Failure as error:
            print(f"cleanup: {error}")


def validation_lines(layout):
    lines = []
    requested = "VK_LAYER_KHRONOS_validation" in os.environ.get("VK_INSTANCE_LAYERS", "")
    windowed = {os.path.normcase(os.path.realpath(launch.summary()[0])) for launch in layout.windowed}
    for run in sorted(layout.out.glob(f"*/{TITLE_ID}/run1")):
        opened = os.path.normcase(os.path.realpath(run.parents[1])) in windowed
        text = "".join((run / name).read_text(encoding="utf-8", errors="replace") for name in RUN_LOGS if (run / name).is_file())
        require(LAYER_MISSING not in text, f"{run}: the requested validation layer was not found")
        if requested and os.environ.get("VK_LOADER_DEBUG") == "layer" and opened:
            require(LAYER_INSERTED in text, f"{run}: the loader did not insert the requested validation layer")
        errors = collections.Counter(VALIDATION_ERROR.findall(text))
        found = ", ".join(f"{identifier} x{count}" for identifier, count in sorted(errors.items())) or "none"
        lines.append(f"{run}: validation errors {sum(errors.values())} ({found}), layer inserted {LAYER_INSERTED in text}, window opened {opened}")
    return lines


def main(argv):
    if os.name != "nt":
        print("skipped: the native launch test runs on Windows")
        return SKIP
    if len(argv) != 1:
        print("usage: test_title_run_native.py <build directory>", file=sys.stderr)
        return 2
    build = Path(argv[0]).resolve()
    missing = [path for path in (build / "core/relinker/relinker.exe", *(build / "core/libs/libs" / name for name in LIBRARIES)) if not path.is_file()]
    if missing:
        print(f"skipped: build the relinker and libs targets first; missing {', '.join(map(str, missing))}")
        return SKIP
    if vulkan_devices() == 0:
        if os.environ.get("ANYPS5_REQUIRE_VULKAN") == "1":
            print("FAIL: ANYPS5_REQUIRE_VULKAN=1 and no Vulkan device is available")
            return 1
        print("skipped: no Vulkan device is available")
        return SKIP
    windows = Windows()
    windows.ensure_console()
    layout = None
    try:
        layout = Layout(build, windows)
        for path in (closed_by_user, terminated, cancelled_while_starting, cancelled_before_first_present):
            print(path(layout, windows, path.__name__), flush=True)
            check_released(layout, windows, path.__name__)
            print(closed_by_user(layout, windows, f"{path.__name__}-relaunch"), flush=True)
            check_released(layout, windows, f"{path.__name__}-relaunch")
        for line in validation_lines(layout):
            print(line)
    except Failure as error:
        print(f"FAIL: {error}")
        return 1
    finally:
        if layout is not None:
            reap(layout, windows)
    print(f"Native launch and shutdown passed; logs under {layout.root}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
