"""Small, dependency-free helpers used by the launcher.

Everything in this module is standard library only.  None of these helpers
touch the emulator, Vulkan, or a package.
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import tempfile
import time
from pathlib import Path
from typing import Any


class UtilError(RuntimeError):
    """A user-facing helper failure."""


def ensure_dir(path: Path) -> Path:
    path = Path(path)
    path.mkdir(parents=True, exist_ok=True)
    return path


def now_iso() -> str:
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())


def timestamp_slug() -> str:
    return time.strftime("%Y%m%d-%H%M%S", time.localtime())


def human_size(value: int | float | None) -> str:
    if value is None:
        return "unknown"
    size = float(value)
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if abs(size) < 1024.0 or unit == "TiB":
            return f"{size:.1f} {unit}" if unit != "B" else f"{int(size)} B"
        size /= 1024.0
    return f"{size:.1f} TiB"


def safe_component(value: str | None, fallback: str = "game", limit: int = 72) -> str:
    """Turn arbitrary metadata into a single safe path component.

    The result never contains a path separator, a leading dot, or ``..``.
    """
    text = (value or "").strip()
    text = re.sub(r"[^A-Za-z0-9._-]+", "_", text)
    text = text.strip("._-")
    text = re.sub(r"\.{2,}", ".", text)
    if not text:
        text = fallback
    return text[:limit] or fallback


def sample_sha256(path: Path, sample_size: int = 128 * 1024) -> str:
    """Hash a file's size plus the first and last sample.

    This is a content identity for profile separation, not a cryptographic
    authenticity check.  It avoids reading a multi-gigabyte package in full.
    """
    path = Path(path)
    stat = path.stat()
    digest = hashlib.sha256()
    digest.update(str(stat.st_size).encode("ascii"))
    with path.open("rb") as handle:
        digest.update(handle.read(sample_size))
        if stat.st_size > sample_size * 2:
            handle.seek(-sample_size, os.SEEK_END)
            digest.update(handle.read(sample_size))
        elif stat.st_size > sample_size:
            handle.seek(max(0, stat.st_size - sample_size))
            digest.update(handle.read(sample_size))
    return digest.hexdigest()


def sha256_file(path: Path, chunk_size: int = 1024 * 1024) -> str:
    with Path(path).open("rb") as handle:
        digest = hashlib.sha256()
        while True:
            chunk = handle.read(chunk_size)
            if not chunk:
                break
            digest.update(chunk)
    return digest.hexdigest()


def file_identity(path: Path) -> dict[str, Any]:
    path = Path(path).expanduser()
    stat = path.stat()
    return {
        "path": str(path.resolve()),
        "size": stat.st_size,
        "mtime_ns": stat.st_mtime_ns,
        "fingerprint": sample_sha256(path),
    }


def folder_identity(path: Path) -> dict[str, Any]:
    path = Path(path).expanduser().resolve()
    stat = path.stat()
    digest = hashlib.sha256()
    digest.update(str(stat.st_mtime_ns).encode("ascii"))
    names: list[str] = []

    def add_file(relative: str) -> None:
        target = path / relative
        try:
            target_stat = target.stat()
        except OSError:
            return
        if not target.is_file():
            return
        names.append(relative)
        digest.update(f"{relative}:{target_stat.st_size}:{target_stat.st_mtime_ns}\n".encode("utf-8"))

    try:
        for child in sorted(path.iterdir(), key=lambda item: item.name.casefold()):
            names.append(child.name)
            try:
                child_stat = child.stat()
                size = 0 if child.is_dir() else child_stat.st_size
                digest.update(f"{child.name}:{size}:{child_stat.st_mtime_ns}\n".encode("utf-8"))
            except OSError:
                continue
    except OSError:
        pass
    for relative in ("app0/eboot.bin", "app0/eboot.elf", "app0/eboot.self",
                     "app0/eboot.fself", "eboot.bin", "eboot.elf", "eboot.self",
                     "eboot.fself", "app0/sce_sys/param.json", "app0/sce_sys/param.sfo",
                     "sce_sys/param.json", "sce_sys/param.sfo"):
        add_file(relative)
    for directory in ("app0/sce_module", "app0/sce_modules", "app0/prx",
                      "sce_module", "sce_modules", "prx"):
        try:
            for child in sorted((path / directory).iterdir(), key=lambda item: item.name.casefold()):
                if child.is_file() and not child.is_symlink():
                    add_file(str(child.relative_to(path)))
        except OSError:
            continue
    return {
        "path": str(path),
        "size": stat.st_size,
        "mtime_ns": stat.st_mtime_ns,
        "fingerprint": digest.hexdigest(),
        "entries": names[:200],
    }


def identity_for_input(path: Path, kind: str = "") -> dict[str, Any]:
    path = Path(path).expanduser()
    kind = kind or ("folder" if path.is_dir() else "pkg")
    return folder_identity(path) if kind == "folder" else file_identity(path)


def atomic_write_json(path: Path, data: Any, mode: int = 0o600) -> None:
    """Write JSON atomically; an existing file is replaced, never half-written."""
    path = Path(path)
    ensure_dir(path.parent)
    fd, temporary = tempfile.mkstemp(prefix=f".{path.name}.", suffix=".tmp", dir=str(path.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as handle:
            json.dump(data, handle, indent=2, sort_keys=True)
            handle.write("\n")
            handle.flush()
            os.fsync(handle.fileno())
        os.chmod(temporary, mode)
        os.replace(temporary, path)
    except BaseException:
        try:
            os.unlink(temporary)
        except OSError:
            pass
        raise


def read_json(path: Path, default: Any = None) -> Any:
    path = Path(path)
    if not path.is_file():
        return default
    with path.open("r", encoding="utf-8") as handle:
        return json.load(handle)


def copy_file_atomic(source: Path, destination: Path, mode: int | None = None) -> None:
    """Copy a file next to its destination and replace it atomically."""
    source = Path(source)
    destination = Path(destination)
    ensure_dir(destination.parent)
    fd, temporary = tempfile.mkstemp(prefix=f".{destination.name}.", suffix=".tmp",
                                     dir=str(destination.parent))
    try:
        with os.fdopen(fd, "wb") as target, source.open("rb") as origin:
            shutil.copyfileobj(origin, target, length=1024 * 1024)
            target.flush()
            os.fsync(target.fileno())
        if mode is not None:
            os.chmod(temporary, mode)
        os.replace(temporary, destination)
    except BaseException:
        try:
            os.unlink(temporary)
        except OSError:
            pass
        raise


def remove_tree_if_safe(path: Path, allowed_root: Path) -> tuple[bool, str]:
    """Remove a generated directory only when it is below an allowed root.

    Symlinks are unlinked, never followed.  The caller is responsible for
    confirmation; this function only enforces path containment and type.
    """
    path = Path(path)
    allowed_root = Path(allowed_root).resolve()
    if path.is_symlink():
        path.unlink()
        return True, f"removed link {path}"
    if not path.exists():
        return False, f"{path} does not exist"
    try:
        resolved = path.resolve()
    except OSError as error:
        return False, f"cannot resolve {path}: {error}"
    if resolved == allowed_root or allowed_root not in resolved.parents:
        return False, f"refused path outside {allowed_root}: {resolved}"
    if not path.is_dir():
        return False, f"refused non-directory {path}"
    shutil.rmtree(path)
    return True, f"removed {path}"


def split_words(text: str) -> list[str]:
    import shlex
    try:
        return shlex.split(text or "", posix=True)
    except ValueError as error:
        raise UtilError(f"cannot parse command arguments: {error}") from error
