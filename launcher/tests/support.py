"""Shared test fixtures.  No emulator, Vulkan call or real FPKG is used."""

from __future__ import annotations

import struct
from pathlib import Path


class FakeEntry:
    def __init__(self, path: str, is_dir: bool, size: int = 0, handle: int = 0):
        self.path = path
        self.is_dir = is_dir
        self.size = size
        self.handle = handle


class FakeStream:
    """A tiny in-memory stand-in for PkgStream's read-only surface."""

    def __init__(self, files: dict[str, bytes], dirs: set[str] | None = None):
        self.files = {path.strip("/"): data for path, data in files.items()}
        self.dirs = {""}
        for path in list(self.files) + list(dirs or set()):
            parts = path.strip("/").split("/") if path.strip("/") else []
            for index in range(len(parts)):
                self.dirs.add("/".join(parts[:index]))
        for directory in dirs or set():
            self.dirs.add(directory.strip("/"))
        self.extract_calls: list[str] = []
        self.read_calls: list[str] = []
        self._handles: dict[int, str] = {}
        self._next = 1

    def _handle(self, path: str) -> int:
        if path not in self._handles:
            self._handles[path] = self._next
            self._next += 1
        return self._handles[path]

    def _entry(self, path: str) -> FakeEntry | None:
        path = path.strip("/")
        if path in self.files:
            return FakeEntry(path, False, len(self.files[path]), self._handle(path))
        if path in self.dirs:
            return FakeEntry(path, True, 0, self._handle(path))
        return None

    def lookup(self, path: str):
        return self._entry(path)

    def lookup_ci(self, path: str):
        direct = self._entry(path)
        if direct:
            return direct
        current = ""
        for part in [item for item in path.split("/") if item]:
            matches = [name for name in self._children(current) if name.casefold() == part.casefold()]
            if not matches:
                return None
            current = f"{current}/{matches[0]}" if current else matches[0]
        return self._entry(current)

    def _children(self, path: str) -> list[str]:
        prefix = f"{path}/" if path else ""
        names: set[str] = set()
        for file_path in list(self.files) + list(self.dirs):
            if not file_path or not file_path.startswith(prefix):
                continue
            remainder = file_path[len(prefix):]
            if remainder:
                names.add(remainder.split("/", 1)[0])
        return sorted(names)

    def list_path(self, path: str = ""):
        path = path.strip("/")
        entries = []
        for name in self._children(path):
            child = f"{path}/{name}" if path else name
            entry = self._entry(child)
            if entry:
                entries.append(entry)
        return entries

    def read(self, handle: int, offset: int, length: int) -> bytes:
        for path, value in self._handles.items():
            if value == handle:
                self.read_calls.append(path)
                return self.files.get(path, b"")[offset:offset + length]
        return b""

    def read_all(self, path: str, limit: int = 4 * 1024 * 1024) -> bytes:
        entry = self.lookup_ci(path)
        if entry is None:
            raise OSError(f"{path} not found")
        return self.files[entry.path][:limit]

    def read_text(self, path: str, limit: int = 4 * 1024 * 1024) -> str:
        return self.read_all(path, limit).decode("utf-8-sig", "replace")

    def extract(self, path: str, destination, progress=None, chunk: int = 1024 * 1024) -> int:
        entry = self.lookup_ci(path)
        if entry is None:
            raise OSError(f"{path} not found")
        destination = Path(destination)
        destination.parent.mkdir(parents=True, exist_ok=True)
        data = self.files[entry.path]
        destination.write_bytes(data)
        self.extract_calls.append(entry.path)
        if progress:
            progress(len(data), len(data))
        return len(data)


def make_sfo(values: dict[str, str]) -> bytes:
    keys = list(values)
    key_bytes = b"".join(key.encode("ascii") + b"\x00" for key in keys)
    data_bytes = b"".join(values[key].encode("utf-8") + b"\x00" for key in keys)
    key_offset = 20 + 16 * len(keys)
    data_offset = key_offset + len(key_bytes)
    header = struct.pack("<4sIIII", b"\x00PSF", 0x0101, key_offset, data_offset, len(keys))
    index = bytearray()
    key_pos = 0
    data_pos = 0
    for key in keys:
        encoded = values[key].encode("utf-8") + b"\x00"
        index += struct.pack("<HHIII", key_pos, 0x0204, len(encoded), len(encoded), data_pos)
        key_pos += len(key.encode("ascii")) + 1
        data_pos += len(encoded)
    return header + bytes(index) + key_bytes + data_bytes
