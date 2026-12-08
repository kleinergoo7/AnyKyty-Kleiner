"""Shared failure summary: decoded status, CPU features and log tails."""

from __future__ import annotations

import os
import signal
from dataclasses import dataclass
from pathlib import Path

from .cpu import CpuFeatures
from .tool import ToolError, find_tool, run_json


@dataclass
class ErrorSummary:
    path: Path
    message: str


_STATUS = {
    0xC000001D: "an illegal instruction (STATUS_ILLEGAL_INSTRUCTION)",
    0xC0000005: "an access violation (STATUS_ACCESS_VIOLATION)",
    0xC00000FD: "a stack overflow (STATUS_STACK_OVERFLOW)",
    0xC0000409: "a fail-fast termination (STATUS_STACK_BUFFER_OVERRUN)",
    0xC0000374: "heap corruption (STATUS_HEAP_CORRUPTION)",
    0xC0000135: "a missing DLL (STATUS_DLL_NOT_FOUND)",
    0xC0000139: "a missing entry point (STATUS_ENTRYPOINT_NOT_FOUND)",
    0xC000007B: "an invalid image format (STATUS_INVALID_IMAGE_FORMAT)",
    0xC0000094: "an integer divide by zero (STATUS_INTEGER_DIVIDE_BY_ZERO)",
    0xC0000096: "a privileged instruction (STATUS_PRIVILEGED_INSTRUCTION)",
    0xC0000017: "out of memory (STATUS_NO_MEMORY)",
}


_SIGNALS = {
    number: text
    for number, text in (
        (getattr(signal, "SIGILL", None), "an illegal instruction (SIGILL)"),
        (getattr(signal, "SIGSEGV", None), "a segmentation fault (SIGSEGV)"),
        (getattr(signal, "SIGBUS", None), "a bus error (SIGBUS)"),
        (getattr(signal, "SIGABRT", None), "an abort (SIGABRT)"),
        (getattr(signal, "SIGFPE", None), "a floating-point exception (SIGFPE)"),
        (getattr(signal, "SIGKILL", None), "a forced termination (SIGKILL)"),
        (getattr(signal, "SIGTERM", None), "a termination request (SIGTERM)"),
    )
    if number is not None
}


def is_posix_signal(code: int) -> bool:
    return code < 0 and os.name != "nt" and -code <= signal.NSIG


def decode_status(code: int) -> tuple[int, str]:
    if is_posix_signal(code):
        signum = -code
        return 128 + signum, _SIGNALS.get(signum, f"signal {signum}")
    status = code & 0xFFFFFFFF
    return status, _STATUS.get(status, "an error (unknown NTSTATUS)")


def _tail(path: Path, max_bytes: int = 64 * 1024, max_lines: int = 80) -> str:
    try:
        with path.open("rb") as handle:
            handle.seek(0, 2)
            size = handle.tell()
            handle.seek(max(0, size - max_bytes))
            data = handle.read()
    except OSError:
        return "(missing)\n"
    text = data.decode("utf-8", errors="replace")
    lines = text.splitlines()
    return "\n".join(lines[-max_lines:]) + ("\n" if lines else "")


def _last_line(path: Path) -> str:
    text = _tail(path, max_bytes=64 * 1024, max_lines=1).strip()
    return text or "(the game stopped before it wrote a log line)"


def _fallback(
    root: Path,
    code: int,
    to_intel: bool,
    cpu: CpuFeatures,
    run_log: Path,
    console_log: Path,
    prepare_log: Path,
    build_info: Path,
) -> ErrorSummary:
    path = root / "error.log"
    status, meaning = decode_status(code)
    summary = [
        "AnyKyty error report",
        f"root: {root}",
        f"exit: {code} (0x{status:08X}) {meaning}",
        f"to-intel: {'yes' if to_intel else 'no'}",
        f"cpu: {cpu.describe()}",
        f"run.log: {run_log}",
        f"console.log: {console_log}",
        f"prepare.log: {prepare_log}",
        f"build-info.json: {build_info}",
        "",
        "--- run.log (tail) ---",
        _tail(run_log, max_lines=120).rstrip("\n"),
        "",
        "--- console.log (tail) ---",
        _tail(console_log).rstrip("\n"),
        "",
        "--- prepare.log (tail) ---",
        _tail(prepare_log, max_lines=120).rstrip("\n"),
        "",
    ]
    root.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(summary), encoding="utf-8")
    last = _last_line(run_log)
    message = (
        f"The game stopped with {meaning}.\n\n"
        f"Exit code: {code} (0x{status:08X})\n"
        f"Instruction conversion: {'applied (--to-intel)' if to_intel else 'not applied'}\n"
        f"CPU: {cpu.describe()}\n\n"
        f"A diagnostic summary was written to:\n{path}\n\n"
        f"Please send error.log, run.log and console.log.\n\n"
        f"Last log line:\n{last}"
    )
    return ErrorSummary(path=path, message=message)


def write_summary(
    root: Path,
    code: int,
    to_intel: bool,
    cpu: CpuFeatures,
    *,
    run_log: Path | None = None,
    console_log: Path | None = None,
    prepare_log: Path | None = None,
    build_info: Path | None = None,
    tool: str = "",
    source_root: str = "",
    env: dict[str, str] | None = None,
) -> ErrorSummary:
    root = Path(root)
    run_log = Path(run_log) if run_log else root / "run.log"
    console_log = Path(console_log) if console_log else root / "console.log"
    prepare_log = Path(prepare_log) if prepare_log else root / "prepare.log"
    build_info = Path(build_info) if build_info else root / "build-info.json"
    if is_posix_signal(code):
        return _fallback(
            root, code, to_intel, cpu,
            run_log, console_log, prepare_log, build_info,
        )
    helper = find_tool(tool, source_root, env)
    if helper:
        try:
            data = run_json(helper, [
                "error-summary",
                "--root", str(root),
                "--code", str(code),
                "--run-log", str(run_log),
                "--console-log", str(console_log),
                "--prepare-log", str(prepare_log),
                "--build-info", str(build_info),
                *(["--to-intel"] if to_intel else []),
            ], timeout=30)
            return ErrorSummary(Path(str(data["path"])), str(data["message"]))
        except (ToolError, KeyError, TypeError):
            pass
    return _fallback(
        root, code, to_intel, cpu,
        run_log, console_log, prepare_log, build_info,
    )
