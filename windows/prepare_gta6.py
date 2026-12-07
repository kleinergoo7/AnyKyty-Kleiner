#!/usr/bin/env python3
"""AnyKyty Windows quick start.

Reads an FPKG read-only (only the executable and bundled modules are streamed),
or uses an already extracted game folder / app0.zar, runs the Windows
relinker, stages app0/sce_sys and writes run-gta6.cmd.

Usage:
  prepare_gta6.py --pkg <game.pkg> [--scan-only]
  prepare_gta6.py --game-dir <folder> [--zar <app0.zar>]
  prepare_gta6.py --zar <app0.zar> --game-dir <folder>
"""
from __future__ import annotations

import argparse
import os
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LIBS = ROOT / "libs"
os.environ["PATH"] = str(LIBS) + os.pathsep + os.environ.get("PATH", "")
RELINKER = ROOT / "relinker.exe"
LAUNCHER = ROOT / "launcher"
TOOLS = ROOT / "tools"
UNWRAP = TOOLS / "unwrap_self.py"
WORK = ROOT / "work"
RUN = ROOT
PREPARE_LOG = ROOT / "prepare.log"
ZAR_LOG = ROOT / "zar-diag.log"

sys.path.insert(0, str(LAUNCHER))
sys.path.insert(0, str(TOOLS))
from anykyty_launcher.pkgstream import PkgStream, discover_package
from anykyty_launcher.relinker import (
    PrepareError,
    PrepareOptions,
    build_relinker_command,
    run_relinker,
    stage_inputs_folder,
    stage_inputs_stream,
)
import zar_diag

_LOG_FILE = None


def log(text: str) -> None:
    print(text, flush=True)
    if _LOG_FILE is not None:
        _LOG_FILE.write(text + "\n")
        _LOG_FILE.flush()


def win(path: str | Path) -> str:
    return str(Path(path).resolve())


def prepare_pkg(pkg: Path, scan_only: bool, to_intel: bool) -> int:
    WORK.mkdir(parents=True, exist_ok=True)
    stream = PkgStream(str(LIBS / "libpkgstream.dll"), str(pkg), lib_dir=str(WORK / "lib"))
    stream.open()
    scan = discover_package(stream, str(pkg))
    log(f"title={scan.title_id} {scan.content_version} {scan.title_name!r}")
    log(f"selected={scan.selected} modules={len(scan.modules)}")
    if scan_only:
        log("scan-only: the package opened and was listed; no files were extracted")
        return 0

    inputs = WORK / "inputs"
    if inputs.exists():
        shutil.rmtree(inputs)
    options = PrepareOptions(
        relinker=str(RELINKER),
        output_elf=str(WORK / "app.exe"),
        workdir=str(WORK),
        helper=str(UNWRAP),
        to_intel=to_intel,
        skip_modules=False,
        registry=False,
        extra_relinker_args=(),
    )
    executable, modules = stage_inputs_stream(stream, scan, options, inputs, log=log)
    log(f"streamed executable={executable} modules={len(modules)}")
    output = WORK / "app.exe.new"
    if output.exists():
        output.unlink()
    extra = ["--windows"]
    extra.extend(module_dir_args(inputs))
    command = build_relinker_command(
        str(RELINKER), executable, output, inputs, to_intel=to_intel,
        skip_modules=not has_module_tree(inputs, modules), extra_args=extra
    )
    log("relinker: " + " ".join(command))
    _, lines = run_relinker(command, WORK, os.environ.copy(), log)
    if not output.is_file() or output.read_bytes()[:2] != b"MZ":
        log("relinker did not produce a PE app.exe")
        return 1
    shutil.copy2(output, ROOT / "app.exe")
    stage_app0(WORK / "app0")
    materialize_sce_sys(stream)
    write_launch(pkg)
    return 0


AUTOMATIC_MODULE_DIRS = {"sce_module", "sce_modules", "prx"}


def module_dir_args(inputs: Path) -> list[str]:
    extra: list[str] = []
    for relative in ("Media/Modules", "Media/Plugins"):
        if (inputs / relative).is_dir():
            extra.extend(["--module-dir", relative])
    return extra


def has_module_tree(inputs: Path, modules: list[str]) -> bool:
    return bool(modules) or any(
        (inputs / relative).is_dir()
        for relative in ("sce_module", "sce_modules", "prx", "Media/Modules", "Media/Plugins")
    )


def inspect_zar(zar: Path, folder: Path) -> zar_diag.ArchiveInfo | None:
    log(f"inspecting archive {zar}")
    try:
        report = zar_diag.build_report(zar, folder)
        ZAR_LOG.write_text(zar_diag.render(report), encoding="utf-8", errors="replace")
    except Exception as error:  # A broken diagnostic must not hide the real error.
        log(f"zar-diag could not inspect {zar}: {error}")
        return None
    archive = report.archive
    if archive is None:
        return None
    log(f"zar-diag: valid={archive.valid} blocking={archive.blocking} "
        f"files={archive.file_count} dirs={archive.dir_count} -> {ZAR_LOG}")
    for problem in archive.problems[:10]:
        log(f"zar-diag {problem}")
    if len(archive.problems) > 10:
        log(f"zar-diag ... {len(archive.problems) - 10} more in {ZAR_LOG}")
    for problem in report.folder_problems[:10]:
        log(f"zar-diag folder {problem}")
    return archive


def prepare_folder(folder: Path, zar: Path | None, to_intel: bool) -> int:
    WORK.mkdir(parents=True, exist_ok=True)
    folder = Path(folder).expanduser()
    if folder.is_file():
        folder = folder.parent
    if not folder.is_dir():
        raise PrepareError(f"The game folder does not exist or is not a directory: {folder}")
    folder = folder.resolve()
    if zar is not None:
        zar = Path(zar).expanduser()
        if zar.is_dir():
            raise PrepareError(f"The selected archive is a directory: {zar}")
        if not zar.is_file():
            raise PrepareError(f"The selected archive does not exist: {zar}")
        zar = zar.resolve()
    inputs = WORK / "inputs"
    try:
        staged = stage_inputs_folder(folder, str(UNWRAP), inputs, log=log)
    except PrepareError as error:
        source_zar = zar if zar is not None else folder / "app0.zar"
        if source_zar.is_file():
            raise PrepareError(
                f"{error} The folder contains {source_zar.name}, but this build needs "
                "eboot.bin and sce_module on disk before it can relink. Extract those from "
                "the archive, or use the updated build that extracts them automatically."
            ) from error
        raise
    log(f"staged executable={staged.executable} modules={len(staged.modules)}")
    extra = ["--windows"]
    for relative in staged.module_dirs:
        if relative.casefold() not in AUTOMATIC_MODULE_DIRS:
            extra.extend(["--module-dir", relative])
    output = WORK / "app.exe.new"
    if output.exists():
        output.unlink()
    command = build_relinker_command(
        str(RELINKER), staged.executable, output, inputs, to_intel=to_intel,
        skip_modules=not bool(staged.module_dirs), extra_args=extra
    )
    log("relinker: " + " ".join(command))
    run_relinker(command, WORK, os.environ.copy(), log)
    if not output.is_file() or output.read_bytes()[:2] != b"MZ":
        log("relinker did not produce a PE app.exe")
        return 1
    shutil.copy2(output, ROOT / "app.exe")

    target = ROOT / "app0"
    target.mkdir(parents=True, exist_ok=True)
    if staged.source_root.is_dir():
        shutil.copytree(
            staged.source_root, target, dirs_exist_ok=True,
            ignore=shutil.ignore_patterns("app0.zar", "work", "_PipelineCache",
                                          "_FrameProfile", "*.log"),
        )
        log(f"staged app0 resources={staged.source_root} -> {target}")
    stage_app0(WORK / "app0")

    source_zar = zar if zar is not None else folder / "app0.zar"
    if source_zar.is_file():
        archive = inspect_zar(source_zar, folder)
        if archive is not None and archive.blocking:
            log("the selected app0.zar cannot be used by the runtime; it was not copied")
            stale = ROOT / "app0.zar"
            if stale.is_file():
                stale.unlink()
                log("removed the previous app0.zar")
            if not (target / "sce_sys").is_dir():
                log("no extracted app0/sce_sys fallback was found; stop before running")
                return 1
        else:
            shutil.copy2(source_zar, ROOT / "app0.zar")
            log(f"staged app0.zar={source_zar}")
    else:
        log("no app0.zar selected or found; the runtime will use app0/ only")
        stale = ROOT / "app0.zar"
        if stale.is_file() and folder != ROOT.resolve():
            stale.unlink()
            log("removed a previous app0.zar")

    write_launch(None)
    return 0


def stage_app0(source: Path) -> None:
    target = ROOT / "app0"
    if source.is_dir():
        shutil.copytree(source, target, dirs_exist_ok=True)
        log(f"staged app0={target}")
    else:
        target.mkdir(parents=True, exist_ok=True)


def materialize_sce_sys(stream: PkgStream) -> None:
    target = ROOT / "app0"
    startup = {"sce_sys/icon0.png"}

    def walk(path: str) -> None:
        for entry in stream.list_path(path):
            if entry.is_dir:
                walk(entry.path)
            elif (entry.size <= 65536 or entry.path in startup) and not Path(entry.path).name.startswith("."):
                dest = target / entry.path
                dest.parent.mkdir(parents=True, exist_ok=True)
                stream.extract(entry.path, dest)
                log(f"metadata {entry.size:>7} {entry.path}")

    walk("sce_sys")


def write_launch(pkg: Path | None) -> None:
    lines = [
        "@echo off",
        "cd /d \"%~dp0\"",
        "set \"PATH=%~dp0libs;%PATH%\"",
    ]
    if pkg is not None:
        lines.append(f"set \"ANYPS5_PKG={win(pkg)}\"")
        lines.append(f"set \"ANYPS5_PKGSTREAM={win(LIBS / 'libpkgstream.dll')}\"")
    else:
        lines.append("set \"ANYPS5_PKG=\"")
        lines.append("set \"ANYPS5_PKGSTREAM=\"")
    lines.extend(
        [
            f"set \"ANYPS5_LOG_FILE={win(ROOT / 'run.log')}\"",
            "set \"ANYPS5_FULLSCREEN=windowed\"",
            "set \"KYTY_ASYNC_PIPELINES=0\"",
            "set \"KYTY_GUARD_PIXEL_LOOPS=16384\"",
            "set \"KYTY_GUEST_MIRROR=0\"",
            "set \"KYTY_GUEST_MIRROR_MAX_MIB=1024\"",
            "set \"KYTY_MEMORY_BUDGET_MB=4608\"",
            "set \"KYTY_NATIVE_RT=0\"",
            "set \"KYTY_PIPELINE_LIBRARIES=0\"",
            "set \"KYTY_SHADER_CACHE=0\"",
            "set \"KYTY_SHADER_VALIDATION=1\"",
            "set \"KYTY_PRINTF_DIRECTION=Console\"",
            "app.exe > console.log 2>&1",
        ]
    )
    (ROOT / "run-gta6.cmd").write_text("\r\n".join(lines) + "\r\n", encoding="utf-8")
    log(f"launch={ROOT / 'run-gta6.cmd'}")


def main() -> int:
    global _LOG_FILE
    parser = argparse.ArgumentParser()
    parser.add_argument("--pkg", type=Path)
    parser.add_argument("--game-dir", type=Path)
    parser.add_argument("--zar", type=Path)
    parser.add_argument("--scan-only", action="store_true")
    parser.add_argument("--to-intel", action="store_true")
    args = parser.parse_args()
    if args.pkg is None and args.game_dir is None and args.zar is None:
        parser.error("choose --pkg, --game-dir or --zar")
    if args.pkg is None:
        folder = args.game_dir
        if folder is None and args.zar is not None:
            folder = args.zar.parent
        if folder is None:
            parser.error("--zar needs a game folder or a path to the archive")
        if folder.is_file():
            folder = folder.parent
        args.game_dir = folder
    try:
        _LOG_FILE = PREPARE_LOG.open("w", encoding="utf-8", errors="replace")
    except OSError:
        _LOG_FILE = None
    try:
        log(f"AnyKyty prepare 1")
        log(f"root={ROOT}")
        log(f"python={sys.executable}")
        if args.pkg:
            return prepare_pkg(args.pkg, args.scan_only, args.to_intel)
        return prepare_folder(args.game_dir, args.zar, args.to_intel)
    except PrepareError as error:
        log(f"error: {error}")
        return 1
    except OSError as error:
        log(f"error: {error}")
        return 1
    finally:
        if _LOG_FILE is not None:
            _LOG_FILE.close()
            _LOG_FILE = None


if __name__ == "__main__":
    raise SystemExit(main())
