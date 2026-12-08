"""Small JSON bridge to the shared Rust ``anykyty-tool`` helper."""

from __future__ import annotations

import json
import os
import shutil
import subprocess
from pathlib import Path
from typing import Any


class ToolError(RuntimeError):
    """The shared helper could not be found or returned invalid data."""


def _candidates(explicit: str = "", source_root: str = "", env: dict[str, str] | None = None) -> list[str]:
    environment = os.environ if env is None else env
    candidates: list[str] = [explicit, environment.get("ANYKYTY_TOOL", "")]
    if source_root:
        root = Path(source_root).expanduser()
        candidates.extend([
            str(root / "build-rust" / "anykyty-tool"),
            str(root / "rust" / "anykyty-core" / "target" / "release" / "anykyty-tool"),
            str(root / "rust" / "anykyty-core" / "target" / "debug" / "anykyty-tool"),
        ])
    repo = Path(__file__).resolve().parents[2]
    candidates.extend([
        str(repo / "build-rust" / "anykyty-tool"),
        str(repo / "rust" / "anykyty-core" / "target" / "release" / "anykyty-tool"),
        str(repo / "rust" / "anykyty-core" / "target" / "debug" / "anykyty-tool"),
        str(Path(__file__).resolve().parents[1] / "anykyty-tool"),
    ])
    candidates.append("anykyty-tool")
    return candidates


def find_tool(explicit: str = "", source_root: str = "", env: dict[str, str] | None = None) -> str:
    for candidate in _candidates(explicit, source_root, env):
        if not candidate:
            continue
        path = Path(candidate).expanduser()
        if path.is_file():
            return str(path)
        found = shutil.which(candidate)
        if found:
            return found
    return ""


def run_bytes(tool: str, arguments: list[str], timeout: float = 120.0) -> bytes:
    if not tool:
        raise ToolError("anykyty-tool was not found")
    try:
        completed = subprocess.run(
            [tool, *arguments],
            capture_output=True,
            check=False,
            timeout=timeout,
        )
    except OSError as error:
        raise ToolError(f"Could not start {tool}: {error}") from error
    except subprocess.TimeoutExpired as error:
        raise ToolError(f"{tool} timed out after {timeout:.0f} s") from error
    if completed.returncode != 0:
        message = completed.stderr.decode("utf-8", errors="replace").strip()
        raise ToolError(message or f"{tool} exited with code {completed.returncode}")
    return completed.stdout


def run_json(tool: str, arguments: list[str], timeout: float = 120.0) -> Any:
    if not tool:
        raise ToolError("anykyty-tool was not found")
    try:
        completed = subprocess.run(
            [tool, *arguments],
            capture_output=True,
            text=True,
            errors="replace",
            check=False,
            timeout=timeout,
        )
    except OSError as error:
        raise ToolError(f"Could not start {tool}: {error}") from error
    except subprocess.TimeoutExpired as error:
        raise ToolError(f"{tool} timed out after {timeout:.0f} s") from error
    if completed.returncode != 0:
        message = (completed.stderr or completed.stdout).strip()
        raise ToolError(message or f"{tool} exited with code {completed.returncode}")
    try:
        return json.loads(completed.stdout)
    except json.JSONDecodeError as error:
        raise ToolError(f"{tool} returned invalid JSON: {error}") from error
