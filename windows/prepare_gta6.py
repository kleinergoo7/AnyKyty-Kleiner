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
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LIBS = ROOT / "libs"
os.environ["PATH"] = str(LIBS) + os.pathsep + os.environ.get("PATH", "")
RELINKER = ROOT / "relinker.exe"
LAUNCHER = ROOT / "launcher"
UNWRAP = ROOT / "tools" / "unwrap_self.py"
WORK = ROOT / "work"
RUN = ROOT

sys.path.insert(0, str(LAUNCHER))
from anykyty_launcher.pkgstream import PkgStream, discover_package
from anykyty_launcher.relinker import (
    PrepareOptions,
    build_relinker_command,
    run_relinker,
    stage_inputs_stream,
)


def log(text: str) -> None:
    print(text, flush=True)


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
    command = build_relinker_command(
        str(RELINKER), executable, output, inputs, to_intel=to_intel, extra_args=["--windows"]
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


def find_executable(folder: Path) -> Path:
    for candidate in ("eboot.bin", "eboot.elf", "app.elf", "app.exe"):
        path = folder / candidate
        if path.is_file():
            return path
    for candidate in ("app0/eboot.bin", "app0/eboot.elf", "app0/app.elf"):
        path = folder / candidate
        if path.is_file():
            return path
    raise SystemExit(f"no eboot.bin/eboot.elf/app.elf found in {folder}")


def prepare_folder(folder: Path, zar: Path | None, to_intel: bool) -> int:
    WORK.mkdir(parents=True, exist_ok=True)
    folder = folder.resolve()
    executable = find_executable(folder)
    module_root = folder
    for candidate in ("app0/sce_module", "app0/Media/Modules", "sce_module", "Media/Modules"):
        if (folder / candidate).is_dir():
            module_root = folder / candidate.rsplit("/", 1)[0]
            break
    extra = ["--windows"]
    for candidate in ("Media/Modules", "app0/Media/Modules"):
        if (folder / candidate).is_dir() and (folder / candidate) != module_root:
            extra.extend(["--module-dir", str(folder / candidate)])
    output = WORK / "app.exe.new"
    if output.exists():
        output.unlink()
    command = build_relinker_command(
        str(RELINKER), executable, output, module_root, to_intel=to_intel, extra_args=extra
    )
    log("relinker: " + " ".join(command))
    run_relinker(command, WORK, os.environ.copy(), log)
    if not output.is_file() or output.read_bytes()[:2] != b"MZ":
        log("relinker did not produce a PE app.exe")
        return 1
    shutil.copy2(output, ROOT / "app.exe")
    stage_app0(WORK / "app0")
    source_app0 = folder / "app0" if (folder / "app0").is_dir() else folder
    if source_app0.is_dir():
        shutil.copytree(source_app0, ROOT / "app0", dirs_exist_ok=True)
    source_zar = zar if zar is not None else folder / "app0.zar"
    if source_zar is not None and source_zar.is_file():
        shutil.copy2(source_zar, ROOT / "app0.zar")
        log(f"staged app0.zar={source_zar}")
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
            "app.exe > run.log 2>&1",
        ]
    )
    (ROOT / "run-gta6.cmd").write_text("\r\n".join(lines) + "\r\n", encoding="utf-8")
    log(f"launch={ROOT / 'run-gta6.cmd'}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--pkg", type=Path)
    parser.add_argument("--game-dir", type=Path)
    parser.add_argument("--zar", type=Path)
    parser.add_argument("--scan-only", action="store_true")
    parser.add_argument("--to-intel", action="store_true")
    args = parser.parse_args()
    if args.pkg:
        return prepare_pkg(args.pkg, args.scan_only, args.to_intel)
    if args.game_dir:
        return prepare_folder(args.game_dir, args.zar, args.to_intel)
    if args.zar:
        parser.error("--zar needs the extracted --game-dir with eboot.bin/sce_module; app0.zar is read beside app0/")
    parser.error("choose --pkg, --game-dir or --zar")
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
