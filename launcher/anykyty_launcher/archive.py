"""Input-source adapters for FPKG, ZArchive and extracted folders.

The Rust ``anykyty-tool`` owns ZArchive parsing.  These adapters expose the
same small surface the existing package discovery/prepare code already uses,
so FPKG, ZArchive and folder inputs share one preparation path.
"""

from __future__ import annotations

import os
import shutil
import tempfile
from pathlib import Path
from typing import Any, Callable

from .pkgstream import PkgEntry, PkgStream, PkgStreamError
from .tool import ToolError, find_tool, run_bytes, run_json

ZAR_MAGIC = 0x169F_52D6
ZAR_VERSION = 0x61BF_3A01
ProgressCallback = Callable[[int, int], None]


def is_zar_file(path: str | Path) -> bool:
    path = Path(path)
    if not path.is_file() or path.stat().st_size <= 144:
        return False
    try:
        with path.open("rb") as handle:
            handle.seek(-144, os.SEEK_END)
            footer = handle.read(144)
    except OSError:
        return False
    if len(footer) != 144:
        return False
    version = int.from_bytes(footer[136:140], "big")
    magic = int.from_bytes(footer[140:144], "big")
    return magic == ZAR_MAGIC and version == ZAR_VERSION


def input_kind(path: str | Path) -> str:
    path = Path(path)
    if path.is_dir():
        return "folder"
    if path.suffix.casefold() == ".zar" or is_zar_file(path):
        return "zar"
    return "pkg"


def find_app0_zar(folder: str | Path) -> Path | None:
    """Return a case-insensitive ``app0.zar`` inside a game folder."""
    folder = Path(folder)
    try:
        children = sorted(folder.iterdir(), key=lambda item: item.name.casefold())
    except OSError:
        return None
    for child in children:
        if child.is_file() and child.name.casefold() == "app0.zar":
            return child
    return None


def folder_has_executable(folder: str | Path) -> bool:
    folder = Path(folder)
    for relative in ("app0/eboot.bin", "app0/eboot.elf", "app0/eboot.self",
                     "app0/eboot.fself", "eboot.bin", "eboot.elf", "eboot.self",
                     "eboot.fself"):
        if (folder / relative).is_file():
            return True
    return False


class ZarStream:
    """Read-only ZArchive adapter backed by the shared Rust reader."""

    def __init__(self, archive: str | Path, *, tool: str = "",
                 source_root: str = "", env: dict[str, str] | None = None):
        self.archive = Path(archive).expanduser()
        if not self.archive.is_file():
            raise PkgStreamError(f"The selected archive does not exist: {self.archive}")
        self.helper = find_tool(tool, source_root, env)
        if not self.helper:
            raise PkgStreamError(
                "anykyty-tool was not found. Build the shared Rust core or set "
                "ANYKYTY_TOOL to the helper executable.")
        try:
            data = run_json(self.helper, ["zar-list", "--archive", str(self.archive)])
            self._entries = list(data.get("entries", []))
        except ToolError as error:
            raise PkgStreamError(f"Cannot read {self.archive}: {error}") from error
        self._by_path = {entry["path"]: index for index, entry in enumerate(self._entries)}

    def open(self) -> None:
        return None

    def list_path(self, path: str = "") -> list[PkgEntry]:
        path = (path or "").strip("/")
        prefix = f"{path}/" if path else ""
        entries: list[PkgEntry] = []
        for index, entry in enumerate(self._entries):
            candidate = str(entry.get("path", "")).strip("/")
            if not candidate.startswith(prefix):
                continue
            relative = candidate[len(prefix):]
            if not relative or "/" in relative:
                continue
            entries.append(PkgEntry(candidate, bool(entry.get("is_dir")), int(entry.get("size", 0)), index))
        return entries

    def lookup(self, path: str) -> PkgEntry | None:
        index = self._by_path.get((path or "").strip("/"))
        if index is None:
            return None
        entry = self._entries[index]
        return PkgEntry(str(entry["path"]), bool(entry.get("is_dir")), int(entry.get("size", 0)), index)

    def lookup_ci(self, path: str) -> PkgEntry | None:
        current = ""
        for part in [item for item in (path or "").split("/") if item]:
            entries = self.list_path(current)
            match = next((entry for entry in entries
                          if entry.path.rsplit("/", 1)[-1].casefold() == part.casefold()), None)
            if match is None:
                return None
            current = match.path
        return self.lookup(current) if current else self.lookup("")

    def read(self, handle: int, offset: int, length: int) -> bytes:
        if handle < 0 or handle >= len(self._entries):
            raise PkgStreamError(f"invalid ZArchive handle {handle}")
        entry = self._entries[handle]
        if entry.get("is_dir"):
            raise PkgStreamError(f"{entry.get('path')} is a directory")
        try:
            return run_bytes(self.helper, [
                "zar-read", "--archive", str(self.archive),
                "--path", str(entry["path"]),
                "--offset", str(max(0, offset)),
                "--length", str(max(0, length)),
            ])
        except ToolError as error:
            raise PkgStreamError(f"Cannot read {entry.get('path')}: {error}") from error

    def read_all(self, path: str, limit: int = 4 * 1024 * 1024) -> bytes:
        entry = self.lookup_ci(path)
        if entry is None or entry.is_dir:
            raise PkgStreamError(f"{path} was not found in the archive")
        if entry.size > limit:
            raise PkgStreamError(f"{path} is larger than the {limit}-byte metadata limit")
        return self.read(entry.handle, 0, int(entry.size))

    def read_text(self, path: str, limit: int = 4 * 1024 * 1024) -> str:
        return self.read_all(path, limit).decode("utf-8-sig", "replace")

    def extract(self, path: str, destination: str | Path,
                progress: ProgressCallback | None = None, chunk: int = 1024 * 1024) -> int:
        del chunk
        entry = self.lookup_ci(path)
        if entry is None or entry.is_dir:
            raise PkgStreamError(f"{path} was not found in the archive")
        destination = Path(destination)
        destination.parent.mkdir(parents=True, exist_ok=True)
        try:
            run_json(self.helper, [
                "zar-extract", "--archive", str(self.archive),
                "--path", entry.path, "--output", str(destination),
            ])
        except ToolError as error:
            raise PkgStreamError(f"Cannot extract {path}: {error}") from error
        if progress:
            progress(entry.size, entry.size)
        return entry.size

    def extract_tree(self, tree: str, destination: str | Path,
                     max_size: int | None = None) -> int:
        destination = Path(destination)
        destination.mkdir(parents=True, exist_ok=True)
        arguments = [
            "zar-extract", "--archive", str(self.archive),
            "--tree", tree, "--output", str(destination),
        ]
        if max_size is not None:
            arguments.extend(["--max-size", str(max_size)])
        try:
            data = run_json(self.helper, arguments)
        except ToolError as error:
            raise PkgStreamError(f"Cannot extract {tree}: {error}") from error
        return int(data.get("files", 0))


class FolderStream:
    """Read-only folder adapter with the same surface as PkgStream."""

    def __init__(self, root: str | Path):
        self.root = Path(root).expanduser().resolve()
        if not self.root.is_dir():
            raise PkgStreamError(f"The selected folder does not exist: {self.root}")
        self._handles: dict[int, Path] = {}
        self._next_handle = 1

    def open(self) -> None:
        return None

    def _host(self, path: str) -> Path:
        relative = Path(path.strip("/"))
        target = (self.root / relative).resolve()
        if target != self.root and self.root not in target.parents:
            raise PkgStreamError(f"path escapes the selected folder: {path}")
        return target

    def _handle(self, path: Path) -> int:
        for handle, known in self._handles.items():
            if known == path:
                return handle
        handle = self._next_handle
        self._next_handle += 1
        self._handles[handle] = path
        return handle

    def list_path(self, path: str = "") -> list[PkgEntry]:
        directory = self._host(path)
        if not directory.is_dir():
            return []
        entries: list[PkgEntry] = []
        try:
            children = sorted(directory.iterdir(), key=lambda item: item.name.casefold())
        except OSError:
            return []
        for child in children:
            if child.is_symlink() or not (child.is_dir() or child.is_file()):
                continue
            relative = child.relative_to(self.root).as_posix()
            size = child.stat().st_size if child.is_file() else 0
            entries.append(PkgEntry(relative, child.is_dir(), size, self._handle(child)))
        return entries

    def lookup(self, path: str) -> PkgEntry | None:
        target = self._host(path)
        if not target.exists() or target.is_symlink():
            return None
        relative = "" if target == self.root else target.relative_to(self.root).as_posix()
        return PkgEntry(relative, target.is_dir(), target.stat().st_size if target.is_file() else 0,
                        self._handle(target))

    def lookup_ci(self, path: str) -> PkgEntry | None:
        current = self.root
        for part in [item for item in (path or "").split("/") if item]:
            try:
                match = next((child for child in current.iterdir()
                              if not child.is_symlink() and child.name.casefold() == part.casefold()), None)
            except OSError:
                return None
            if match is None:
                return None
            current = match
        return self.lookup(str(current.relative_to(self.root)) if current != self.root else "")

    def read(self, handle: int, offset: int, length: int) -> bytes:
        path = self._handles.get(handle)
        if path is None or not path.is_file():
            raise PkgStreamError(f"invalid folder handle {handle}")
        with path.open("rb") as source:
            source.seek(max(0, offset))
            return source.read(max(0, length))

    def read_all(self, path: str, limit: int = 4 * 1024 * 1024) -> bytes:
        entry = self.lookup_ci(path)
        if entry is None or entry.is_dir:
            raise PkgStreamError(f"{path} was not found in the folder")
        if entry.size > limit:
            raise PkgStreamError(f"{path} is larger than the {limit}-byte metadata limit")
        return self.read(entry.handle, 0, int(entry.size))

    def read_text(self, path: str, limit: int = 4 * 1024 * 1024) -> str:
        return self.read_all(path, limit).decode("utf-8-sig", "replace")

    def extract(self, path: str, destination: str | Path,
                progress: ProgressCallback | None = None, chunk: int = 1024 * 1024) -> int:
        del chunk
        entry = self.lookup_ci(path)
        if entry is None or entry.is_dir:
            raise PkgStreamError(f"{path} was not found in the folder")
        source = self._host(entry.path)
        destination = Path(destination)
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, destination)
        if progress:
            progress(entry.size, entry.size)
        return entry.size

    def extract_tree(self, tree: str, destination: str | Path,
                     max_size: int | None = None) -> int:
        del max_size
        source = self._host(tree)
        if not source.is_dir():
            return 0
        destination = Path(destination)
        count = 0
        for child in source.rglob("*"):
            if child.is_symlink() or not child.is_file():
                continue
            relative = child.relative_to(source)
            target = destination / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(child, target)
            count += 1
        return count


def open_input_stream(path: str | Path, libpkgstream: str = "", *,
                      tool: str = "", source_root: str = "",
                      env: dict[str, str] | None = None) -> Any:
    path = Path(path).expanduser()
    kind = input_kind(path)
    if kind == "folder":
        return FolderStream(path)
    if kind == "zar":
        return ZarStream(path, tool=tool, source_root=source_root, env=env)
    if not libpkgstream:
        raise PkgStreamError("libpkgstream is required for FPKG input")
    return PkgStream(libpkgstream, path)


SAVE_DIRECTORIES = ("_sd/SAVEDATAPlayer", "_sd/SAVEDATASettingsProfileSettings")


def create_save_directories(root: str | Path) -> list[Path]:
    root = Path(root)
    created: list[Path] = []
    for relative in SAVE_DIRECTORIES:
        target = root / relative
        target.mkdir(parents=True, exist_ok=True)
        created.append(target)
    return created


def stage_sce_sys(stream: Any, target_app0: str | Path) -> int:
    """Stage the full sce_sys tree through any input adapter."""
    target_app0 = Path(target_app0)
    target = target_app0 / "sce_sys"
    root = None
    for candidate in ("sce_sys", "app0/sce_sys"):
        found = stream.lookup_ci(candidate)
        if found is not None and found.is_dir:
            root = found.path
            break
    if root is None:
        return 0
    target.mkdir(parents=True, exist_ok=True)
    if hasattr(stream, "extract_tree"):
        if root == "sce_sys":
            return int(stream.extract_tree("sce_sys", target))
        # A nested app0/sce_sys root needs the relative walk below.
    count = 0

    def walk(directory: str, destination: Path) -> None:
        nonlocal count
        destination.mkdir(parents=True, exist_ok=True)
        for entry in stream.list_path(directory):
            relative = entry.path[len(directory):].lstrip("/") if entry.path.startswith(directory) else entry.path
            if not relative or any(part in ("", ".", "..") for part in relative.split("/")):
                continue
            child = destination / relative
            if entry.is_dir:
                walk(entry.path, child)
            else:
                stream.extract(entry.path, child)
                count += 1

    walk(root, target)
    return count


def merge_tree(source: str | Path, destination: str | Path) -> int:
    """Copy a generated tree over an existing one, replacing matching files."""
    source = Path(source)
    destination = Path(destination)
    if not source.is_dir():
        return 0
    count = 0
    for child in source.rglob("*"):
        if child.is_symlink() or not child.is_file():
            continue
        relative = child.relative_to(source)
        if any(part in ("", ".", "..") for part in relative.parts):
            continue
        target = destination / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(child, target)
        count += 1
    return count


def stage_app0_from_folder(game_dir: str | Path, target_app0: str | Path) -> int:
    """Copy an extracted app0 tree into the run directory."""
    game_dir = Path(game_dir).expanduser().resolve()
    source = game_dir / "app0" if (game_dir / "app0").is_dir() else game_dir
    if not source.is_dir():
        return 0
    target_app0 = Path(target_app0)
    target_app0.mkdir(parents=True, exist_ok=True)
    count = 0
    ignore = shutil.ignore_patterns("work", "libs", "_FrameProfile", "_PipelineCache",
                                    "app0.zar", "*.log")
    skipped = {"work", "libs", "_frameprofile", "_pipelinecache", "app0.zar"}
    for child in source.iterdir():
        name = child.name.casefold()
        if child.is_symlink() or name in skipped or name.endswith(".log"):
            continue
        destination = target_app0 / child.name
        if child.is_dir():
            shutil.copytree(child, destination, dirs_exist_ok=True, ignore=ignore)
            count += sum(1 for item in child.rglob("*") if item.is_file())
        elif child.is_file():
            shutil.copy2(child, destination)
            count += 1
    return count
