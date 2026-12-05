"""Parsers for the project's run report, frame profile and log formats.

Rendered FPS and presentation FPS are deliberately separate values:

* rendered FPS comes from completed frame-profile flips (the frame profile),
* presentation FPS comes from the run report's presented-frame window or
  from present/window-title log samples.

Nothing here treats presentation cadence as gameplay FPS.
"""

from __future__ import annotations

import json
import math
import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterable

NUMBER = re.compile(r"^\s*[-+]?(?:\d+(?:\.\d*)?|\.\d+)\s*$")


@dataclass
class ReportFps:
    presentation_fps: float | None = None
    presentation_source: str = ""
    frames_presented: int | None = None
    window_seconds: float | None = None
    frame_ms: dict[str, float] = field(default_factory=dict)
    stage: str = ""
    exit_kind: str = ""
    exit_code: int | None = None
    title_id: str = ""
    shaders_compiled: int | None = None
    shaders_failed: int | None = None
    shader_cache_hits: int | None = None
    errors: list[str] = field(default_factory=list)


@dataclass
class RenderedFps:
    rendered_fps: float | None = None
    frames: int = 0
    seconds: float | None = None
    status: str = ""
    source: str = ""
    partial_lines: int = 0
    errors: list[str] = field(default_factory=list)


@dataclass
class LogFps:
    rendered_fps: float | None = None
    rendered_source: str = ""
    presentation_fps: float | None = None
    presentation_source: str = ""
    shader_activity: int = 0
    loading_events: int = 0
    errors: list[str] = field(default_factory=list)


def _number(value: Any) -> float | None:
    if isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        result = float(value)
        return result if math.isfinite(result) else None
    if isinstance(value, str) and NUMBER.match(value):
        try:
            result = float(value)
            return result if math.isfinite(result) else None
        except ValueError:
            return None
    return None


def _load_json(source: str | Path | dict[str, Any] | None,
               errors: list[str]) -> dict[str, Any] | None:
    if source is None:
        return None
    if isinstance(source, dict):
        return source
    path = Path(source)
    try:
        with path.open("r", encoding="utf-8") as handle:
            data = json.load(handle)
    except (OSError, ValueError) as error:
        errors.append(f"cannot read {path}: {error}")
        return None
    if not isinstance(data, dict):
        errors.append(f"{path} does not contain a JSON object")
        return None
    return data


def parse_report(source: str | Path | dict[str, Any] | None) -> ReportFps:
    """Parse ``anyps5-report.json``; presentation FPS only."""
    result = ReportFps()
    data = _load_json(source, result.errors)
    if not data:
        return result
    run = data.get("run") if isinstance(data.get("run"), dict) else {}
    game = data.get("game") if isinstance(data.get("game"), dict) else {}
    shaders = data.get("shaders") if isinstance(data.get("shaders"), dict) else {}
    result.title_id = str(game.get("titleId", "") or "")
    result.stage = str(run.get("stage", "") or "")
    result.exit_kind = str(run.get("exit", "") or "")
    code = run.get("exitCode")
    result.exit_code = int(code) if isinstance(code, int) and not isinstance(code, bool) else None
    frames = run.get("framesPresented")
    if isinstance(frames, int) and not isinstance(frames, bool):
        result.frames_presented = frames
    seconds = _number(run.get("fpsWindowSeconds"))
    result.window_seconds = seconds
    fps = _number(run.get("averageFps"))
    if fps is not None:
        result.presentation_fps = fps
        result.presentation_source = "run.averageFps (presented-frame window)"
    elif frames is not None and seconds and seconds > 0:
        result.presentation_fps = frames / seconds
        result.presentation_source = "run.framesPresented / run.fpsWindowSeconds"
    frame_ms = run.get("frameMs")
    if isinstance(frame_ms, dict):
        for key in ("p50", "p90", "p99"):
            value = _number(frame_ms.get(key))
            if value is not None:
                result.frame_ms[key] = value
    for name in ("compiled", "failed", "cacheHits"):
        value = shaders.get(name)
        if isinstance(value, int) and not isinstance(value, bool):
            if name == "compiled":
                result.shaders_compiled = value
            elif name == "failed":
                result.shaders_failed = value
            else:
                result.shader_cache_hits = value
    return result


def _frame_records(path: Path, errors: list[str]) -> tuple[list[dict[str, Any]], int]:
    records: list[dict[str, Any]] = []
    partial = 0
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError as error:
        errors.append(f"cannot read {path}: {error}")
        return records, partial
    for line in text.splitlines():
        if not line.strip():
            continue
        try:
            item = json.loads(line)
        except ValueError:
            continue
        if not isinstance(item, dict):
            continue
        if item.get("partial"):
            partial += 1
            continue
        records.append(item)
    return records, partial


def parse_frame_profile(source: str | Path | Iterable[dict[str, Any]] | None) -> RenderedFps:
    """Parse the frame profile summary or ``frames.jsonl``; rendered FPS only."""
    result = RenderedFps()
    if source is None:
        return result
    if not isinstance(source, (str, Path)):
        records = [item for item in source if isinstance(item, dict) and not item.get("partial")]
        result.partial_lines = sum(1 for item in source if isinstance(item, dict) and item.get("partial"))
        return _from_records(records, result, "frames")
    path = Path(source)
    if path.is_dir():
        summary = path / "summary.json"
        if summary.is_file():
            data = _load_json(summary, result.errors)
            if data:
                fps = _number(data.get("fps"))
                if fps is not None:
                    result.rendered_fps = fps
                    result.source = str(summary)
                frames = data.get("frames")
                if isinstance(frames, int) and not isinstance(frames, bool):
                    result.frames = frames
                seconds = _number(data.get("seconds"))
                result.seconds = seconds
                rendering = data.get("rendering")
                if isinstance(rendering, dict):
                    result.status = str(rendering.get("status", "") or "")
                return result
        path = path / "frames.jsonl"
    if path.is_file():
        records, partial = _frame_records(path, result.errors)
        result.partial_lines = partial
        return _from_records(records, result, str(path))
    result.errors.append(f"no frame profile found at {path}")
    return result


def _from_records(records: list[dict[str, Any]], result: RenderedFps, source: str) -> RenderedFps:
    times: list[float] = []
    for item in records:
        value = _number(item.get("t"))
        if value is None:
            wall = _number(item.get("wall_ms"))
            value = wall / 1000.0 if wall is not None else None
        if value is not None:
            times.append(value)
    result.frames = len(times)
    result.source = source
    if len(times) >= 2:
        seconds = max(times) - min(times)
        result.seconds = seconds
        if seconds > 0:
            result.rendered_fps = len(times) / seconds
    return result


def parse_log_text(text: str) -> LogFps:
    result = LogFps()
    title_fps: list[float] = []
    rendered: list[float] = []
    for raw in (text or "").splitlines():
        line = raw.strip()
        if not line:
            continue
        low = line.casefold()
        if ("shader" in low or "pipeline" in low) and ("compil" in low or "translat" in low):
            result.shader_activity += 1
        if any(word in low for word in ("load", "import", "library", "module", "entry point")):
            if any(word in low for word in ("start", "load", "ready", "enter")):
                result.loading_events += 1
        if line.startswith("{"):
            try:
                item = json.loads(line)
            except ValueError:
                item = None
            if isinstance(item, dict):
                fps = _number(item.get("fps"))
                event = str(item.get("ev", "") or "").casefold()
                if fps is not None and event in ("present", "presented"):
                    title_fps.append(fps)
                elif fps is not None and event in ("flip", "frame", "rendered", "render"):
                    rendered.append(fps)
        match = re.search(r"\|\s*FPS:\s*([0-9]+(?:\.[0-9]+)?)", line, re.IGNORECASE)
        if match:
            value = _number(match.group(1))
            if value is not None:
                title_fps.append(value)
        match = re.search(r"(?:rendered|render)[ _-]?fps\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)",
                          line, re.IGNORECASE)
        if match:
            value = _number(match.group(1))
            if value is not None:
                rendered.append(value)
    if rendered:
        result.rendered_fps = rendered[-1]
        result.rendered_source = "log rendered-FPS sample"
    if title_fps:
        result.presentation_fps = title_fps[-1]
        result.presentation_source = "log presentation/window FPS sample"
    return result


def fps_text(value: float | None) -> str:
    if value is None:
        return "not available"
    if value >= 100:
        return f"{value:.0f}"
    if value >= 10:
        return f"{value:.1f}"
    return f"{value:.2f}"


def summary_line(rendered: RenderedFps | None, presentation: ReportFps | None) -> str:
    left = f"Rendered FPS: {fps_text(rendered.rendered_fps if rendered else None)}"
    if rendered and rendered.source:
        left += f" ({Path(rendered.source).name})"
    right = f"Presentation FPS: {fps_text(presentation.presentation_fps if presentation else None)}"
    if presentation and presentation.presentation_source:
        right += f" ({presentation.presentation_source})"
    return f"{left} | {right}"
