#!/usr/bin/env python3
"""Inspect an app0.zar ZArchive and the extracted game folder beside it.

The inspector reads only the ZArchive footer, the name table and the file
tree.  It does not decompress file contents, so the resulting log is small and
contains no game data.  It is intentionally dependency free so it can run with
the bundled Windows Python.
"""
from __future__ import annotations

import argparse
import os
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path

ZARCHIVE_MAGIC = 0x169F52D6
ZARCHIVE_VERSION1 = 0x61BF3A01
ZARCHIVE_FOOTER_SIZE = 144
ZARCHIVE_OFFSET_RECORD_SIZE = 40
ZARCHIVE_FILE_ENTRY_SIZE = 16
ZARCHIVE_ENTRIES_PER_OFFSET_RECORD = 16
_ZARCHIVE_BLOCK_SIZE = 64 * 1024

SELF_MAGIC = 0x1D3D154F
SELF_MAGIC_KERNEL = 0xEEF51454
ELF_MAGIC = b"\x7fELF"

EXPECTED_APP0_FILES = (
    "sce_sys/param.json",
    "sce_sys/icon0.png",
)

SECTION_NAMES = (
    "compressed_data",
    "offset_records",
    "names",
    "file_tree",
    "meta_directory",
    "meta_data",
)

ENTRY_LIMIT = 2000
MAX_TREE_NODES = 5_000_000


@dataclass
class Entry:
    path: str
    is_dir: bool
    size: int = 0
    offset: int = 0
    depth: int = 0


@dataclass
class ArchiveInfo:
    path: str = ""
    size: int = 0
    valid: bool = False
    blocking: bool = False
    error: str = ""
    footer: dict = field(default_factory=dict)
    entries: list[Entry] = field(default_factory=list)
    problems: list[str] = field(default_factory=list)
    file_count: int = 0
    dir_count: int = 0
    total_bytes: int = 0
    max_depth: int = 0
    truncated: bool = False


@dataclass
class Report:
    archive: ArchiveInfo | None = None
    folder_lines: list[str] = field(default_factory=list)
    folder_problems: list[str] = field(default_factory=list)


def _read_at(handle, offset: int, size: int) -> bytes:
    handle.seek(offset)
    return handle.read(size)


def _decode_name(name_table: bytes, offset: int) -> str | None:
    """Match ZArchiveReader::GetName, including its 7-bit/14-bit length form."""
    if offset == 0x7FFFFFFF or offset >= len(name_table):
        return None
    first = name_table[offset]
    length = first & 0x7F
    if first & 0x80:
        if offset + 1 >= len(name_table):
            return None
        # The reader uses the original first byte here, high bit included.
        length |= first << 7
        start = offset + 2
    else:
        start = offset + 1
    if start + length > len(name_table):
        return None
    return name_table[start:start + length].decode("utf-8", "replace")


def _parse_footer(data: bytes) -> tuple[dict, int, int, int]:
    if len(data) != ZARCHIVE_FOOTER_SIZE:
        raise ValueError(f"short footer: {len(data)} bytes")
    values = struct.unpack_from(">12Q", data, 0)
    integrity = data[96:128]
    total_size, version, magic = struct.unpack_from(">QII", data, 128)
    sections = {}
    for index, name in enumerate(SECTION_NAMES):
        sections[name] = {"offset": values[index * 2], "size": values[index * 2 + 1]}
    footer = {
        "magic": magic,
        "magic_text": f"0x{magic:08x}",
        "version": version,
        "version_text": f"0x{version:08x}",
        "total_size": total_size,
        "integrity_hash": integrity.hex(),
        "sections": sections,
    }
    return footer, total_size, version, magic


def _entry_record(tree: bytes, index: int) -> tuple[int, bool, int, int, int]:
    if index < 0 or (index + 1) * ZARCHIVE_FILE_ENTRY_SIZE > len(tree):
        raise ValueError(f"file-tree entry {index} is outside the section")
    raw_name, low, middle, high = struct.unpack_from(
        ">IIII", tree, index * ZARCHIVE_FILE_ENTRY_SIZE)
    is_file = bool(raw_name & 0x80000000)
    name_offset = raw_name & 0x7FFFFFFF
    if is_file:
        file_offset = low | ((high & 0xFFFF) << 32)
        file_size = middle | ((high & 0xFFFF0000) << 16)
        return name_offset, True, file_size, file_offset, 0
    return name_offset, False, 0, 0, 1


def _walk_tree(tree: bytes, names: bytes, limit: int, info: ArchiveInfo) -> None:
    total = len(tree) // ZARCHIVE_FILE_ENTRY_SIZE
    if total == 0:
        info.problems.append("error: the file-tree section is empty")
        info.blocking = True
        return

    root_name_offset, root_is_file, _, _, _ = _entry_record(tree, 0)
    root_name = _decode_name(names, root_name_offset)
    if root_is_file:
        info.problems.append("error: file-tree entry 0 is a file, not the root directory")
        info.blocking = True
        return
    if root_name is None:
        # The writer stores 0x7FFFFFFF for the nameless root.
        if root_name_offset == 0x7FFFFFFF:
            root_name = ""
        else:
            info.problems.append("error: the root directory name is unreadable")
            info.blocking = True
            return
    if root_name:
        info.problems.append(f"error: the root directory has a name ({root_name!r})")
        info.blocking = True

    found_expected: set[str] = set()
    expected = {path.casefold(): path for path in EXPECTED_APP0_FILES}
    case_paths: dict[str, str] = {}
    app0_prefix_reported = False
    visited: set[int] = {0}
    nodes = 0
    info.dir_count = 1
    if limit > 0:
        info.entries.append(Entry(path="", is_dir=True, depth=0))
    elif not info.truncated:
        info.truncated = True
    try:
        root_start, root_count = struct.unpack_from(">II", tree, 4)
    except struct.error as error:
        info.problems.append(f"error: root directory: {error}")
        info.blocking = True
        return
    if root_start + root_count > total:
        info.problems.append(
            f"error: the root directory points past the file tree "
            f"({root_start}+{root_count} > {total})")
        info.blocking = True
        return
    stack: list[tuple[int, str, int]] = [
        (child, "", 1) for child in range(root_start + root_count - 1, root_start - 1, -1)
    ]

    while stack:
        index, parent, depth = stack.pop()
        if index in visited:
            info.problems.append(f"error: directory entry {index} is reachable twice")
            info.blocking = True
            continue
        visited.add(index)
        try:
            name_offset, is_file, size, offset, is_dir = _entry_record(tree, index)
        except ValueError as error:
            info.problems.append(f"error: {error}")
            info.blocking = True
            break
        name = _decode_name(names, name_offset)
        if name is None:
            info.problems.append(f"error: entry {index} has an unreadable name")
            info.blocking = True
            continue
        path = name if not parent else f"{parent}/{name}"
        if name in ("", ".", "..") or "/" in name or "\\" in name:
            info.problems.append(f"error: entry {index} has an invalid name {name!r}")
            info.blocking = True
            continue
        lower = path.casefold()
        previous = case_paths.get(lower)
        if previous is not None and previous != path:
            info.problems.append(
                f"warning: paths differ only by case: {previous!r} and {path!r}")
        else:
            case_paths[lower] = path
        if lower in expected:
            found_expected.add(lower)
        if not app0_prefix_reported and path.split("/", 1)[0].casefold() == "app0":
            info.problems.append(
                "error: the archive root contains an app0/ directory; the runtime expects "
                "the contents of app0/ at the archive root")
            info.blocking = True
            app0_prefix_reported = True

        nodes += 1
        if nodes > MAX_TREE_NODES:
            info.problems.append("error: file tree is larger than the inspection limit")
            info.blocking = True
            break
        info.max_depth = max(info.max_depth, depth)
        if is_file:
            info.file_count += 1
            info.total_bytes += size
            block_count = info.footer.get("block_count", 0)
            if block_count:
                capacity = block_count * _ZARCHIVE_BLOCK_SIZE
                if offset + size > capacity:
                    info.problems.append(
                        f"error: file {path!r} points past the uncompressed data "
                        f"({offset}+{size} > {capacity})")
                    info.blocking = True
            if len(info.entries) < limit:
                info.entries.append(Entry(path=path, is_dir=False, size=size,
                                          offset=offset, depth=depth))
            elif not info.truncated:
                info.truncated = True
            continue

        info.dir_count += 1
        if len(info.entries) < limit:
            info.entries.append(Entry(path=path, is_dir=True, depth=depth))
        elif not info.truncated:
            info.truncated = True
        try:
            _, _, _, _, _ = _entry_record(tree, index)
            start = struct.unpack_from(">I", tree, index * 16 + 4)[0]
            count = struct.unpack_from(">I", tree, index * 16 + 8)[0]
        except (ValueError, struct.error) as error:
            info.problems.append(f"error: directory {path!r}: {error}")
            info.blocking = True
            continue
        if start + count > total:
            info.problems.append(
                f"error: directory {path!r} points past the file tree "
                f"({start}+{count} > {total})")
            info.blocking = True
            continue
        for child in range(start + count - 1, start - 1, -1):
            stack.append((child, path, depth + 1))

    for lower, display in expected.items():
        if lower not in found_expected:
            info.problems.append(f"warning: expected app0 file is missing: {display}")


def inspect_archive(path: str | Path, limit: int = ENTRY_LIMIT) -> ArchiveInfo:
    path = Path(path)
    info = ArchiveInfo(path=str(path))
    try:
        info.size = path.stat().st_size
    except OSError as error:
        info.error = f"cannot stat archive: {error}"
        info.blocking = True
        return info
    if info.size <= ZARCHIVE_FOOTER_SIZE:
        info.error = (f"file is too small for a ZArchive footer "
                      f"({info.size} bytes, need more than {ZARCHIVE_FOOTER_SIZE})")
        info.blocking = True
        return info
    try:
        with path.open("rb") as handle:
            footer_data = _read_at(handle, info.size - ZARCHIVE_FOOTER_SIZE,
                                   ZARCHIVE_FOOTER_SIZE)
            footer, total_size, version, magic = _parse_footer(footer_data)
            info.footer = footer
            if magic != ZARCHIVE_MAGIC:
                info.error = (f"footer magic is 0x{magic:08x}, expected "
                              f"0x{ZARCHIVE_MAGIC:08x}; this is not a ZArchive v1")
                info.blocking = True
                return info
            if version != ZARCHIVE_VERSION1:
                info.error = (f"ZArchive version is 0x{version:08x}, expected "
                              f"0x{ZARCHIVE_VERSION1:08x}")
                info.blocking = True
                return info
            if total_size != info.size:
                info.problems.append(
                    f"error: footer totalSize is {total_size}, file size is {info.size}")
                info.blocking = True
            sections = footer["sections"]
            for name in SECTION_NAMES:
                section = sections[name]
                if section["offset"] + section["size"] > info.size:
                    info.problems.append(
                        f"error: section {name} points past the end of the file "
                        f"({section['offset']}+{section['size']} > {info.size})")
                    info.blocking = True
            offset_records = sections["offset_records"]
            footer["block_count"] = (
                offset_records["size"] // ZARCHIVE_OFFSET_RECORD_SIZE
            ) * ZARCHIVE_ENTRIES_PER_OFFSET_RECORD
            if offset_records["size"] == 0:
                info.problems.append("error: the compression offset table is empty")
                info.blocking = True
            elif offset_records["size"] % ZARCHIVE_OFFSET_RECORD_SIZE:
                info.problems.append(
                    f"error: offset-record section size {offset_records['size']} is not "
                    f"a multiple of {ZARCHIVE_OFFSET_RECORD_SIZE}")
                info.blocking = True
            tree_section = sections["file_tree"]
            if tree_section["size"] == 0:
                info.problems.append("error: the file-tree section is empty")
                info.blocking = True
                info.valid = not info.blocking
                return info
            if tree_section["size"] % ZARCHIVE_FILE_ENTRY_SIZE:
                info.problems.append(
                    f"error: file-tree section size {tree_section['size']} is not a "
                    f"multiple of {ZARCHIVE_FILE_ENTRY_SIZE}")
                info.blocking = True
                info.valid = not info.blocking
                return info
            names_section = sections["names"]
            names = _read_at(handle, names_section["offset"], names_section["size"])
            tree = _read_at(handle, tree_section["offset"], tree_section["size"])
            if len(names) != names_section["size"]:
                info.problems.append("error: the name table is truncated")
                info.blocking = True
                info.valid = not info.blocking
                return info
            if len(tree) != tree_section["size"]:
                info.problems.append("error: the file tree is truncated")
                info.blocking = True
                info.valid = not info.blocking
                return info
            _walk_tree(tree, names, max(0, limit), info)
    except (OSError, ValueError, struct.error) as error:
        info.error = f"cannot read the ZArchive: {error}"
        info.blocking = True
        info.valid = False
        return info
    info.valid = not info.error
    info.blocking = info.blocking or bool(info.error)
    return info


def _magic_label(path: Path) -> str:
    try:
        with path.open("rb") as handle:
            prefix = handle.read(4)
    except OSError as error:
        return f"unreadable ({error})"
    if prefix == ELF_MAGIC:
        return "ELF"
    if len(prefix) >= 4:
        value = struct.unpack_from("<I", prefix)[0]
        if value == SELF_MAGIC:
            return "SELF"
        if value == SELF_MAGIC_KERNEL:
            return "SELF (kernel)"
    if prefix.startswith(b"PK\x03\x04"):
        return "ZIP"
    if prefix == b"\x00\x00\x00\x00":
        return "zero-filled"
    return f"unknown ({prefix.hex()})"


def _file_size(path: Path) -> str:
    try:
        return f"{path.stat().st_size} bytes"
    except OSError:
        return "unreadable"


def _list_dir(path: Path, lines: list[str], limit: int = 40) -> None:
    try:
        children = sorted(path.iterdir(), key=lambda item: (item.is_file(), item.name.casefold()))
    except OSError as error:
        lines.append(f"  cannot list: {error}")
        return
    for child in children[:limit]:
        kind = "dir " if child.is_dir() else "file"
        if child.is_file():
            lines.append(f"  {kind} {_file_size(child):>16}  {child.name}")
        else:
            lines.append(f"  {kind} {'':>16}  {child.name}/")
    if len(children) > limit:
        lines.append(f"  ... {len(children) - limit} more entries")


def inspect_folder(folder: str | Path, zar: str | Path | None = None) -> tuple[list[str], list[str]]:
    folder = Path(folder)
    lines: list[str] = []
    problems: list[str] = []
    lines.append(f"game folder: {folder}")
    if not folder.is_dir():
        problems.append(f"error: game folder does not exist: {folder}")
        return lines, problems

    lines.append("top level:")
    _list_dir(folder, lines)

    executable = None
    for base in (folder, folder / "app0"):
        for name in ("eboot.bin", "eboot.elf", "app.elf"):
            candidate = base / name
            if candidate.is_file():
                executable = candidate
                break
        if executable:
            break
    if executable:
        lines.append(f"executable: {executable}")
        lines.append(f"  magic: {_magic_label(executable)}  size: {_file_size(executable)}")
    else:
        problems.append("error: no eboot.bin/eboot.elf/app.elf found in the folder or app0/")

    for base in (folder, folder / "app0"):
        for relative in ("sce_module", "sce_modules", "prx", "Media/Modules", "Media/Plugins"):
            module_dir = base / relative
            if not module_dir.is_dir():
                continue
            try:
                files = sorted(path for path in module_dir.rglob("*") if path.is_file())
            except OSError as error:
                problems.append(f"error: cannot list {module_dir}: {error}")
                continue
            lines.append(f"module dir: {module_dir} ({len(files)} file(s))")
            for path in files[:10]:
                lines.append(f"  {relative}/{path.relative_to(module_dir).as_posix()}"
                             f"  magic={_magic_label(path)} size={_file_size(path)}")
            if len(files) > 10:
                lines.append(f"  ... {len(files) - 10} more module file(s)")

    app0 = folder / "app0"
    if app0.is_dir():
        lines.append("app0:")
        _list_dir(app0, lines)
    else:
        lines.append("app0: not present (the executable/modules may be at the folder root)")

    for relative in EXPECTED_APP0_FILES:
        for base in (app0, folder):
            candidate = base / relative
            if candidate.is_file():
                lines.append(f"metadata: {candidate} ({_file_size(candidate)})")
                break
        else:
            problems.append(f"warning: {relative} is not on disk under app0/")

    if zar is not None:
        zar = Path(zar)
        lines.append(f"selected archive: {zar}")
        if zar.name.casefold() != "app0.zar":
            problems.append(
                f"warning: the selected archive is named {zar.name!r}; AnyKyty only opens "
                "app0.zar beside app0/")
        if zar.parent.resolve() != folder.resolve():
            lines.append(f"note: the archive is not in the game folder; it will be copied "
                         f"to {folder / 'app0.zar'}")
    beside = folder / "app0.zar"
    if beside.is_file():
        lines.append(f"app0.zar: {beside} ({_file_size(beside)})")

    for variable in ("ANYPS5_PKG", "ANYPS5_PKGSTREAM", "ANYPS5_LOG_FILE"):
        value = os.environ.get(variable)
        if value:
            lines.append(f"environment {variable}={value}")
    return lines, problems


def build_report(zar: str | Path | None = None,
                 game_dir: str | Path | None = None,
                 limit: int = ENTRY_LIMIT) -> Report:
    report = Report()
    if zar is not None:
        zar_path = Path(zar)
        report.archive = inspect_archive(zar_path, limit=limit)
        if game_dir is None:
            game_dir = zar_path.parent
    if game_dir is not None:
        report.folder_lines, report.folder_problems = inspect_folder(game_dir, zar)
    return report


def render(report: Report) -> str:
    lines = ["AnyKyty zar-diag 1", ""]
    archive = report.archive
    if archive is not None:
        lines.append(f"archive: {archive.path}")
        lines.append(f"size: {archive.size}")
        lines.append(f"valid: {'yes' if archive.valid else 'no'}")
        lines.append(f"blocking: {'yes' if archive.blocking else 'no'}")
        if archive.error:
            lines.append(f"error: {archive.error}")
        if archive.footer:
            footer = archive.footer
            lines.append(f"magic: {footer['magic_text']}")
            lines.append(f"version: {footer['version_text']}")
            lines.append(f"totalSize: {footer['total_size']}")
            lines.append(f"integrityHash: {footer['integrity_hash']}")
            lines.append("sections:")
            for name in SECTION_NAMES:
                section = footer["sections"][name]
                lines.append(f"  {name:<16} offset={section['offset']} size={section['size']}")
        lines.append(f"files: {archive.file_count}")
        lines.append(f"directories: {archive.dir_count}")
        lines.append(f"uncompressed bytes: {archive.total_bytes}")
        lines.append(f"max depth: {archive.max_depth}")
        lines.append(f"listing: {len(archive.entries)} entr"
                     f"{'y' if len(archive.entries) == 1 else 'ies'}"
                     f"{', truncated' if archive.truncated else ''}")
        if archive.entries:
            lines.append("entries:")
            for entry in archive.entries:
                kind = "d" if entry.is_dir else "f"
                lines.append(f"  {kind} {entry.size:>14}  {entry.path}")
        if archive.problems:
            lines.append("archive problems:")
            lines.extend(f"  {problem}" for problem in archive.problems)
        lines.append("")
    elif report.folder_lines:
        lines.append("archive: not inspected")
        lines.append("")

    if report.folder_lines:
        lines.append("game folder:")
        lines.extend(f"  {line}" for line in report.folder_lines)
        if report.folder_problems:
            lines.append("folder problems:")
            lines.extend(f"  {problem}" for problem in report.folder_problems)
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="read an app0.zar ZArchive and the extracted game folder beside it")
    parser.add_argument("--zar", type=Path, help="ZArchive to inspect")
    parser.add_argument("--game-dir", type=Path,
                        help="extracted game folder (default: the archive's folder)")
    parser.add_argument("--output", type=Path, help="write the report here instead of stdout")
    parser.add_argument("--limit", type=int, default=ENTRY_LIMIT,
                        help=f"maximum number of tree entries to list (default {ENTRY_LIMIT})")
    args = parser.parse_args(argv)
    if args.zar is None and args.game_dir is None:
        parser.error("give --zar, --game-dir, or both")
    report = build_report(args.zar, args.game_dir, max(0, args.limit))
    text = render(report)
    if args.output is not None:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(text, encoding="utf-8", errors="replace")
        print(f"wrote {args.output}")
    else:
        sys.stdout.write(text)
    archive = report.archive
    return 0 if archive is None or (archive.valid and not archive.blocking) else 1


if __name__ == "__main__":
    raise SystemExit(main())
