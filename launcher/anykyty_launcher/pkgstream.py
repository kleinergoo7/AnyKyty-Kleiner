"""Direct, read-only FPKG streaming through the project's libpkgstream ABI.

Only the file selected for relinking and the bundled module files are written
to the profile's work directory.  The rest of the package stays in the
original FPKG and is streamed by the emulator through ANYPS5_PKG +
libpkgstream at launch time.  There is no full-package extraction path.
"""

from __future__ import annotations

import ctypes
import json
import os
import re
import shutil
import struct
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Iterable

from .util import human_size, sha256_file

ELF_MAGIC = b"\x7fELF"
SELF_MAGIC = 0x1D3D154F
SELF_MAGIC_KERNEL = 0xEEF51454
EXECUTABLE_NAMES = ("eboot.bin", "eboot.elf", "eboot", "eboot.self", "eboot.fself")
MODULE_DIRS = ("sce_module", "sce_modules", "prx")
SKIP_SEARCH_DIRS = {"data", "download0", "savedata", "temp", "tmp", "user"}
LIBPKGSTREAM_FILENAME = "libpkgstream.dll" if sys.platform == "win32" else "libpkgstream.so"


class PkgStreamError(RuntimeError):
    """A package could not be opened or read."""


@dataclass
class PkgEntry:
    path: str
    is_dir: bool
    size: int
    handle: int


@dataclass
class ExecutableCandidate:
    path: str
    size: int
    magic: str
    score: int

    def to_dict(self) -> dict[str, Any]:
        return {"path": self.path, "size": self.size, "magic": self.magic, "score": self.score}


@dataclass
class ModuleEntry:
    path: str
    size: int
    magic: str

    def to_dict(self) -> dict[str, Any]:
        return {"path": self.path, "size": self.size, "magic": self.magic}


@dataclass
class PackageScan:
    package_path: str = ""
    title_id: str = ""
    content_version: str = ""
    title_name: str = ""
    metadata_source: str = ""
    candidates: list[ExecutableCandidate] = field(default_factory=list)
    selected: str = ""
    modules: list[ModuleEntry] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    entries_seen: int = 0

    def to_metadata(self) -> dict[str, Any]:
        return {
            "title_id": self.title_id,
            "content_version": self.content_version,
            "title_name": self.title_name,
            "metadata_source": self.metadata_source,
            "candidates": [candidate.to_dict() for candidate in self.candidates],
            "modules": [module.to_dict() for module in self.modules],
            "warnings": list(self.warnings),
        }


def detect_magic(prefix: bytes) -> str:
    if prefix.startswith(ELF_MAGIC):
        return "elf"
    if len(prefix) >= 4:
        value = struct.unpack_from("<I", prefix)[0]
        if value == SELF_MAGIC:
            return "self"
        if value == SELF_MAGIC_KERNEL:
            return "self-kernel"
    return "unknown"


def _magic_from_stream(stream: Any, entry: PkgEntry) -> str:
    if entry.size < 4:
        return "unknown"
    try:
        return detect_magic(stream.read(entry.handle, 0, 4))
    except Exception:
        return "unknown"


class PkgStream:
    """A thin ctypes wrapper around libpkgstream.

    Each instance loads a private copy of the shared library so the global
    open-package state in the C library can never leak from one game profile
    to another.
    """

    def __init__(self, library_path: str | Path, package_path: str | Path,
                 *, lib_dir: str | Path | None = None, isolate: bool = True):
        self.library_path = Path(library_path).expanduser()
        self.package_path = Path(package_path).expanduser()
        check = check_libpkgstream(self.library_path)
        if not check.ok:
            raise PkgStreamError(check.message)
        if not self.package_path.is_file():
            raise PkgStreamError(f"The selected FPKG does not exist: {self.package_path}")
        try:
            with self.package_path.open("rb") as handle:
                handle.read(1)
        except OSError as error:
            raise PkgStreamError(
                f"The selected FPKG is not readable: {self.package_path} ({error}). "
                "Check file permissions and that the file is a regular package.") from error
        self._lib_path = self.library_path
        if isolate:
            directory = Path(lib_dir) if lib_dir else Path(tempfile.mkdtemp(prefix="anykyty-pkg-"))
            directory.mkdir(parents=True, exist_ok=True)
            isolated = directory / f"libpkgstream-{os.getpid()}-{id(self):x}{Path(LIBPKGSTREAM_FILENAME).suffix}"
            try:
                shutil.copy2(self.library_path, isolated)
                self._lib_path = isolated
            except OSError:
                self._lib_path = self.library_path
        try:
            self._lib = ctypes.CDLL(str(self._lib_path))
        except OSError as isolated_error:
            if self._lib_path != self.library_path:
                # Some builds resolve sibling libraries through $ORIGIN.  The
                # original path is then the better fallback; its global state
                # is still isolated by normal single-package use.
                try:
                    self._lib_path = self.library_path
                    self._lib = ctypes.CDLL(str(self._lib_path))
                except OSError as error:
                    raise PkgStreamError(
                        f"libpkgstream could not be loaded from {self._lib_path}: {error} "
                        f"(private copy also failed: {isolated_error}). Check the library "
                        "and its dependencies.") from error
            else:
                raise PkgStreamError(
                    f"libpkgstream could not be loaded from {self._lib_path}: {isolated_error}. "
                    "Check that the library matches this system and its dependencies are present."
                ) from isolated_error
        try:
            self._bind()
        except AttributeError as error:
            raise PkgStreamError(
                f"{self._lib_path} does not export the expected libpkgstream symbols: {error}. "
                "Use the libpkgstream built with this AnyKyty runtime.") from error
        self._opened = False
        self._paths: dict[int, str] = {}

    def _bind(self) -> None:
        self._lib.pkg_stream_open.argtypes = [ctypes.c_char_p]
        self._lib.pkg_stream_open.restype = ctypes.c_int
        self._lib.pkg_stream_lookup.argtypes = [
            ctypes.c_char_p, ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_uint64),
        ]
        self._lib.pkg_stream_lookup.restype = ctypes.c_int
        self._lib.pkg_stream_read.argtypes = [
            ctypes.c_uint32, ctypes.c_uint64, ctypes.c_void_p, ctypes.c_uint64,
        ]
        self._lib.pkg_stream_read.restype = ctypes.c_uint64
        self._lib.pkg_stream_list_path.argtypes = [
            ctypes.c_char_p, ctypes.c_void_p, ctypes.c_void_p,
        ]
        self._lib.pkg_stream_list_path.restype = ctypes.c_int

    def open(self) -> None:
        if self._opened:
            return
        if not self._lib.pkg_stream_open(str(self.package_path).encode("utf-8")):
            raise PkgStreamError(
                f"libpkgstream could not open the selected FPKG: {self.package_path}. "
                "Make sure it is a readable FPKG and that libpkgstream matches the "
                "emulator build. No files were changed.")
        self._opened = True

    def lookup(self, path: str) -> PkgEntry | None:
        self.open()
        handle = ctypes.c_uint32()
        is_dir = ctypes.c_int()
        size = ctypes.c_uint64()
        encoded = (path or "").encode("utf-8")
        if not self._lib.pkg_stream_lookup(encoded, ctypes.byref(handle),
                                           ctypes.byref(is_dir), ctypes.byref(size)):
            return None
        entry = PkgEntry(path=path, is_dir=bool(is_dir.value), size=int(size.value),
                         handle=int(handle.value))
        self._paths[entry.handle] = path
        return entry

    def list_path(self, path: str = "") -> list[PkgEntry]:
        self.open()
        collected: list[PkgEntry] = []

        callback_type = ctypes.CFUNCTYPE(
            None, ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int,
            ctypes.c_uint32, ctypes.c_uint64)

        def callback(user, name, is_dir, handle, size):
            del user
            text = name.decode("utf-8", "replace") if name else ""
            child = f"{path.rstrip('/')}/{text}" if path and path not in ("", ".", "/") else text
            entry = PkgEntry(path=child, is_dir=bool(is_dir), size=int(size),
                             handle=int(handle))
            self._paths[entry.handle] = child
            collected.append(entry)

        callback_ref = callback_type(callback)
        self._lib.pkg_stream_list_path.argtypes = [
            ctypes.c_char_p, callback_type, ctypes.c_void_p]
        for candidate in (path, "" if path in ("", ".", "/") else None):
            if candidate is None:
                continue
            collected.clear()
            if self._lib.pkg_stream_list_path(candidate.encode("utf-8"), callback_ref, None):
                return collected
        return []

    def read(self, handle: int, offset: int, length: int) -> bytes:
        self.open()
        if length <= 0:
            return b""
        if length > 0xFFFFFFFF:
            raise PkgStreamError("a single libpkgstream read cannot exceed 4 GiB")
        buffer = ctypes.create_string_buffer(length)
        got = int(self._lib.pkg_stream_read(int(handle), int(offset), buffer, int(length)))
        return bytes(buffer.raw[:got])

    def read_all(self, path: str, limit: int = 4 * 1024 * 1024) -> bytes:
        entry = self.lookup_ci(path)
        if entry is None or entry.is_dir:
            raise PkgStreamError(f"{path} was not found in the package")
        if entry.size > limit:
            raise PkgStreamError(f"{path} is larger than the {limit}-byte metadata limit")
        return self.read(entry.handle, 0, int(entry.size))

    def read_text(self, path: str, limit: int = 4 * 1024 * 1024) -> str:
        raw = self.read_all(path, limit)
        return raw.decode("utf-8-sig", "replace")

    def lookup_ci(self, path: str) -> PkgEntry | None:
        direct = self.lookup(path)
        if direct is not None:
            return direct
        current = ""
        for part in [item for item in (path or "").split("/") if item]:
            entries = self.list_path(current)
            match = next((entry for entry in entries if entry.path.rsplit("/", 1)[-1].casefold()
                          == part.casefold()), None)
            if match is None:
                return None
            current = match.path
        return self.lookup(current) if current else self.lookup("")

    def extract(self, path: str, destination: str | Path,
                progress: Callable[[int, int], None] | None = None,
                chunk: int = 1024 * 1024) -> int:
        entry = self.lookup_ci(path)
        if entry is None or entry.is_dir:
            raise PkgStreamError(f"{path} was not found in the package")
        destination = Path(destination)
        destination.parent.mkdir(parents=True, exist_ok=True)
        fd, temporary = tempfile.mkstemp(prefix=f".{destination.name}.", suffix=".tmp",
                                         dir=str(destination.parent))
        written = 0
        try:
            with os.fdopen(fd, "wb") as target:
                while written < entry.size:
                    piece = self.read(entry.handle, written, min(chunk, entry.size - written))
                    if not piece:
                        raise PkgStreamError(
                            f"reading {path} stopped at {written} of {entry.size} bytes")
                    target.write(piece)
                    written += len(piece)
                    if progress:
                        progress(written, entry.size)
                target.flush()
                os.fsync(target.fileno())
            os.replace(temporary, destination)
        except BaseException:
            try:
                os.unlink(temporary)
            except OSError:
                pass
            raise
        return written


def _list_root(stream: Any) -> list[PkgEntry]:
    for path in ("", "."):
        entries = stream.list_path(path)
        if entries:
            return entries
    return []


def _join(parent: str, child: str) -> str:
    return f"{parent.rstrip('/')}/{child}" if parent else child



def _find_metadata_files(stream: Any, max_depth: int = 3,
                         max_entries: int = 20000) -> list[str]:
    """Find sce_sys/param.json or param.sfo at or below the package root."""
    found: list[str] = []
    queue: list[tuple[str, int]] = [("", 0)]
    seen: set[str] = set()
    seen_entries = 0
    while queue and seen_entries < max_entries:
        directory, depth = queue.pop(0)
        if directory in seen:
            continue
        seen.add(directory)
        for entry in stream.list_path(directory):
            seen_entries += 1
            if seen_entries >= max_entries:
                break
            name = entry.path.rsplit("/", 1)[-1].casefold()
            if entry.is_dir:
                if name == "sce_sys":
                    for child in stream.list_path(entry.path):
                        child_name = child.path.rsplit("/", 1)[-1].casefold()
                        if not child.is_dir and child_name in ("param.json", "param.sfo"):
                            found.append(child.path)
                elif depth < max_depth:
                    queue.append((entry.path, depth + 1))
    return found


def _read_metadata(stream: Any, scan: PackageScan) -> None:
    text = ""
    source = ""
    candidates = ["sce_sys/param.json", "param.json"]
    candidates.extend(_find_metadata_files(stream))
    seen_paths: set[str] = set()
    for path in candidates:
        if path in seen_paths:
            continue
        seen_paths.add(path)
        try:
            text = stream.read_text(path, 2 * 1024 * 1024)
            source = path
            break
        except Exception:
            continue
    if text:
        try:
            data = json.loads(text)
        except ValueError as error:
            scan.warnings.append(f"{source} is not valid JSON: {error}")
            data = None
        if isinstance(data, dict):
            scan.title_id = str(data.get("titleId", "") or "")
            scan.content_version = str(data.get("contentVersion", "") or data.get("version", "") or "")
            localized = data.get("localizedParameters")
            name = str(data.get("titleName", "") or "")
            if isinstance(localized, dict):
                default = str(localized.get("defaultLanguage", "") or data.get("defaultLanguage", "") or "")
                if default and isinstance(localized.get(default), dict):
                    name = str(localized[default].get("titleName", "") or name)
                if not name:
                    for value in localized.values():
                        if isinstance(value, dict) and value.get("titleName"):
                            name = str(value["titleName"])
                            break
            scan.title_name = name
            scan.metadata_source = source
            return

    for path in candidates + ["sce_sys/param.sfo", "param.sfo"]:
        if path in seen_paths and not path.endswith(".sfo"):
            continue
        seen_paths.add(path)
        try:
            raw = stream.read_all(path, 2 * 1024 * 1024)
        except Exception:
            continue
        values = parse_sfo(raw)
        if values:
            scan.title_id = values.get("TITLE_ID", "")
            scan.content_version = values.get("CONTENT_VERSION", values.get("VERSION", ""))
            scan.title_name = values.get("TITLE", "")
            scan.metadata_source = path
            return


def parse_sfo(data: bytes) -> dict[str, str]:
    """Parse the small subset of a PSF/param.sfo header the launcher needs."""
    if len(data) < 20 or data[:4] not in (b"\x00PSF", b"\x00psf", b"PSF\x00"):
        return {}
    try:
        version, key_offset, data_offset, count = struct.unpack_from("<IIII", data, 4)
        del version
        values: dict[str, str] = {}
        for index in range(count):
            base = 20 + index * 16
            if base + 16 > len(data):
                break
            key_off, data_fmt, data_len, data_max, value_off = struct.unpack_from("<HHIII", data, base)
            key_start = key_offset + key_off
            key_end = data.find(b"\x00", key_start)
            if key_end < 0:
                continue
            key = data[key_start:key_end].decode("ascii", "replace")
            start = data_offset + value_off
            raw = data[start:start + data_len]
            if data_fmt in (0x0204, 0x0004):
                value = raw.split(b"\x00", 1)[0].decode("utf-8", "replace")
            elif data_fmt == 0x0404:
                value = raw.decode("utf-16-le", "replace").split("\x00", 1)[0]
            else:
                continue
            values[key] = value
        return values
    except (struct.error, IndexError, ValueError):
        return {}


def _score_name(name: str, depth: int) -> int:
    folded = name.casefold()
    score = 0
    if folded == "eboot.bin":
        score = 100
    elif folded == "eboot.elf":
        score = 95
    elif folded == "eboot":
        score = 90
    elif folded in EXECUTABLE_NAMES:
        score = 80
    elif folded.endswith(".elf"):
        score = 55
    elif "eboot" in folded:
        score = 45
    elif folded.endswith(".bin"):
        score = 20
    return max(0, score - depth * 2)


def _search_executables(stream: Any, scan: PackageScan,
                        max_depth: int = 4, max_entries: int = 50000) -> None:
    queue: list[tuple[str, int]] = [("", 0)]
    seen_dirs: set[str] = set()
    candidates: list[ExecutableCandidate] = []
    seen_files: set[str] = set()
    while queue and scan.entries_seen < max_entries:
        directory, depth = queue.pop(0)
        if directory in seen_dirs:
            continue
        seen_dirs.add(directory)
        entries = stream.list_path(directory)
        for entry in entries:
            scan.entries_seen += 1
            if scan.entries_seen >= max_entries:
                scan.warnings.append(f"package search stopped after {max_entries} entries")
                break
            name = entry.path.rsplit("/", 1)[-1]
            if entry.is_dir:
                if depth < max_depth and name.casefold() not in SKIP_SEARCH_DIRS:
                    queue.append((entry.path, depth + 1))
                continue
            score = _score_name(name, depth)
            if score <= 0 or entry.path in seen_files:
                continue
            seen_files.add(entry.path)
            magic = _magic_from_stream(stream, entry)
            if magic == "unknown" and score < 80:
                continue
            candidates.append(ExecutableCandidate(entry.path, entry.size, magic, score))
    candidates.sort(key=lambda item: (-item.score, item.path.count("/"), item.path))
    scan.candidates = candidates
    if candidates:
        best = next((item for item in candidates if item.magic in ("elf", "self", "self-kernel")),
                    candidates[0])
        scan.selected = best.path
    else:
        scan.warnings.append(
            "No eboot/executable was found in the package. Choose a different FPKG or "
            "set an explicit executable path in Advanced settings.")


def _collect_modules(stream: Any, scan: PackageScan) -> None:
    roots = [""]
    if scan.selected and "/" in scan.selected:
        roots.append(scan.selected.rsplit("/", 1)[0])
    if scan.metadata_source and "/sce_sys/" in scan.metadata_source:
        roots.append(scan.metadata_source.split("/sce_sys/", 1)[0])
    seen: set[str] = set()
    modules: list[ModuleEntry] = []
    for root in roots:
        for module_dir in MODULE_DIRS:
            directory = _join(root, module_dir)
            entries = stream.list_path(directory)
            for entry in entries:
                if entry.is_dir or entry.path in seen:
                    continue
                seen.add(entry.path)
                modules.append(ModuleEntry(entry.path, entry.size,
                                           _magic_from_stream(stream, entry)))
    modules.sort(key=lambda item: item.path.casefold())
    scan.modules = modules
    if not modules:
        scan.warnings.append(
            "No files were found in sce_module, sce_modules or prx. The relinker usually "
            "needs bundled modules; enable the advanced module-skip option only for a "
            "homebrew package that does not use them.")


def discover_package(stream: Any, package_path: str = "") -> PackageScan:
    scan = PackageScan(package_path=package_path)
    _read_metadata(stream, scan)
    root = _list_root(stream)
    if not root:
        scan.warnings.append(
            "The package root could not be listed. libpkgstream may need a matching build "
            "or the package may be encrypted or unsupported.")
    _search_executables(stream, scan)
    _collect_modules(stream, scan)
    return scan


TESTED_LIBPKGSTREAM_SHA256 = (
    "93ae11c04f30075e2831f953c46f7130b8504b27a9190141673a33998cf025ca"
)
TESTED_LIBPKGSTREAM_DATE = "2026-12-02"


@dataclass
class LibPkgStreamCheck:
    path: str = ""
    exists: bool = False
    readable: bool = False
    size: int = 0
    sha256: str = ""
    matches_tested: bool = False
    expected_sha256: str = ""
    matches_expected: bool = True
    message: str = ""

    @property
    def ok(self) -> bool:
        return self.exists and self.readable and self.matches_expected


def _install_root(install_root: str | Path | None = None) -> Path:
    if install_root:
        return Path(install_root).expanduser()
    return Path(__file__).resolve().parents[1]


def expected_libpkgstream_path(install_root: str | Path | None = None) -> str:
    return str(_install_root(install_root) / "runtime" / LIBPKGSTREAM_FILENAME)


def check_libpkgstream(path: str | Path, expected_sha256: str = "",
                       expected_path: str = "") -> LibPkgStreamCheck:
    """Verify the shipped runtime library without loading it."""
    result = LibPkgStreamCheck(path=str(path), expected_sha256=(expected_sha256 or "").strip().casefold())
    hint = expected_path or expected_libpkgstream_path()
    if not str(path or "").strip():
        result.message = (
            "The release install appears incomplete: libpkgstream is shipped and built "
            f"with the release, but no library path was configured. Expected it at {hint} "
            "in the install/runtime layout. Extract the complete release again, or set "
            "ANYPS5_PKGSTREAM (or the Advanced path) to the shipped library.")
        return result
    library = Path(path).expanduser()
    if not library.exists():
        result.message = (
            "The release install appears incomplete: libpkgstream is shipped and built "
            f"with the release, but it was not found at {library}. Expected it at {hint} "
            "in the install/runtime layout. Extract the complete release again, or set "
            "ANYPS5_PKGSTREAM (or the Advanced path) to the shipped library.")
        return result
    result.exists = True
    if not library.is_file():
        result.message = f"The libpkgstream path is not a regular file: {library}."
        return result
    try:
        with library.open("rb") as handle:
            handle.read(1)
    except OSError as error:
        result.message = (
            f"libpkgstream is not readable: {library} ({error}). Check its permissions "
            "and the directory's access mode.")
        return result
    result.readable = True
    try:
        result.size = library.stat().st_size
        result.sha256 = sha256_file(library)
    except OSError as error:
        result.message = f"Could not read libpkgstream for verification: {error}"
        return result
    result.matches_tested = result.sha256 == TESTED_LIBPKGSTREAM_SHA256
    if result.expected_sha256:
        result.matches_expected = result.sha256 == result.expected_sha256
        if not result.matches_expected:
            result.message = (
                f"libpkgstream SHA-256 does not match the configured expected value. "
                f"Found {result.sha256}; expected {result.expected_sha256}. Use the shipped "
                "library from the matching release build or clear the expected value in "
                "Advanced settings.")
            return result
    if result.matches_tested:
        result.message = (
            f"libpkgstream matches the runtime library audited on {TESTED_LIBPKGSTREAM_DATE} "
            f"({result.size} bytes) and is present in the expected install layout.")
    else:
        result.message = (
            f"libpkgstream is present and readable ({human_size(result.size)}), but its "
            f"SHA-256 {result.sha256} differs from the audited {TESTED_LIBPKGSTREAM_DATE} "
            "runtime library. It may be a newer matching build; verify it against the "
            "release artifact.")
    return result


def _libpkgstream_candidates(explicit: str = "", source_root: str = "",
                             env: dict[str, str] | None = None,
                             extra_candidates: Iterable[str] = (),
                             install_root: str | Path | None = None) -> list[str]:
    environment = os.environ if env is None else env
    root = _install_root(install_root)
    candidates: list[str] = []
    if explicit:
        candidates.append(explicit)
    candidates.extend([
        environment.get("ANYPS5_PKGSTREAM", ""),
        environment.get("ANYKYTY_LIBPKGSTREAM", ""),
    ])
    # The shipped install/runtime layout.
    candidates.extend([
        str(root / "runtime" / LIBPKGSTREAM_FILENAME),
        str(root / "lib" / LIBPKGSTREAM_FILENAME),
        str(root / LIBPKGSTREAM_FILENAME),
        str(root.parent / "runtime" / LIBPKGSTREAM_FILENAME),
        str(root.parent / "lib" / LIBPKGSTREAM_FILENAME),
    ])
    if source_root:
        source = Path(source_root).expanduser()
        candidates.extend([
            str(source / "runtime" / LIBPKGSTREAM_FILENAME),
            str(source / "build" / "core" / "libs" / LIBPKGSTREAM_FILENAME),
            str(source / "build" / LIBPKGSTREAM_FILENAME),
        ])
    candidates.extend(extra_candidates)
    found = shutil.which(LIBPKGSTREAM_FILENAME)
    if found:
        candidates.append(found)
    return [str(Path(candidate).expanduser()) for candidate in candidates if candidate]


def find_libpkgstream(explicit: str = "", source_root: str = "",
                      env: dict[str, str] | None = None,
                      extra_candidates: Iterable[str] = (),
                      install_root: str | Path | None = None) -> str:
    for candidate in _libpkgstream_candidates(explicit, source_root, env, extra_candidates,
                                              install_root):
        if Path(candidate).is_file() and os.access(candidate, os.R_OK):
            return candidate
    return ""


def locate_libpkgstream(explicit: str = "", source_root: str = "",
                        env: dict[str, str] | None = None,
                        expected_sha256: str = "",
                        extra_candidates: Iterable[str] = (),
                        install_root: str | Path | None = None) -> LibPkgStreamCheck:
    """Find the shipped library and report its verification state.

    A missing library returns a check with an actionable install-layout
    message.  A path that exists but fails the optional expected hash also
    returns a non-ok check.
    """
    environment = os.environ if env is None else env
    override = (explicit or environment.get("ANYPS5_PKGSTREAM", "")
                or environment.get("ANYKYTY_LIBPKGSTREAM", "")).strip()
    if override and not Path(override).expanduser().exists():
        return check_libpkgstream(override, expected_sha256,
                                  expected_path=expected_libpkgstream_path(install_root))
    candidates = _libpkgstream_candidates(explicit, source_root, env, extra_candidates,
                                          install_root)
    for candidate in candidates:
        if Path(candidate).exists():
            return check_libpkgstream(candidate, expected_sha256)
    return check_libpkgstream("", expected_sha256,
                              expected_path=expected_libpkgstream_path(install_root))
