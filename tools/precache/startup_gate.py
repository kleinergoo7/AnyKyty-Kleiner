import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path


COMPILE = re.compile(r"\[kyty-pipeline-compile\] kind=(\w+)")
REFUSED = "[kyty-pipeline-binary] refused"
LOADED = re.compile(r"Vulkan pipeline cache: loaded ([0-9.]+) MB")
IDLE = re.compile(r"Pipeline manifest: idle at .*")
SAVE_FAILED = "Vulkan pipeline cache: save failed"
INVALIDATED = "Vulkan pipeline cache: invalidating"
DROPPED_ENV = ("DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "KYTY_SKIP_SHADERS", "KYTY_PIPELINE_COMPILE_AUDIT")


def link_tree(source, target):
    target.mkdir(parents=True)
    count = 0
    for entry in os.scandir(source):
        if entry.is_file(follow_symlinks=True):
            os.link(os.path.realpath(entry.path), target / entry.name)
            count += 1
    return count


def private_cache(source, target):
    target.mkdir(parents=True)
    binaries = 0
    for entry in os.scandir(source):
        path = Path(entry.path)
        if entry.name.endswith(".compute-v1"):
            binaries = link_tree(path.resolve(), target / entry.name)
        elif entry.is_symlink():
            os.symlink(os.readlink(path), target / entry.name)
        elif entry.is_file() and entry.name.endswith(".bin"):
            os.link(path, target / entry.name)
        elif entry.is_file():
            shutil.copy2(path, target / entry.name)
    return binaries


def summarize(log):
    compiles = {}
    summary = {"refused": 0, "loaded_mb": None, "idle": None, "save_failed": 0, "invalidated": 0}
    with open(log, encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if match := COMPILE.search(line):
                compiles[match[1]] = compiles.get(match[1], 0) + 1
            elif REFUSED in line:
                summary["refused"] += 1
            elif match := LOADED.search(line):
                summary["loaded_mb"] = float(match[1])
            elif match := IDLE.search(line):
                summary["idle"] = match[0]
            elif SAVE_FAILED in line:
                summary["save_failed"] += 1
            elif INVALIDATED in line:
                summary["invalidated"] += 1
    summary["compiles"] = compiles
    return summary


def main(argv=None):
    parser = argparse.ArgumentParser(description="Replay a precooked pipeline cache without a window and count driver compilations")
    parser.add_argument("--tool", required=True, type=Path, help="directory holding kyty_precache")
    parser.add_argument("--cache", required=True, type=Path, help="precooked _PipelineCache to replay (left untouched)")
    parser.add_argument("--nvcache", required=True, type=Path, help="driver disk cache the game will use (copied)")
    parser.add_argument("--work", required=True, type=Path, help="new directory for the private copies and the log")
    parser.add_argument("--title", required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--app-name", required=True, help="__GL_SHADER_DISK_CACHE_APP_NAME of the game")
    parser.add_argument("--timeout", type=int, default=3600)
    args = parser.parse_args(argv)
    if args.work.exists():
        parser.error(f"{args.work} already exists")
    args.work.mkdir(parents=True)
    binaries = private_cache(args.cache, args.work / "_PipelineCache")
    shutil.copytree(args.nvcache, args.work / "nvcache", symlinks=True)
    env = {key: value for key, value in os.environ.items() if key not in DROPPED_ENV}
    env.update({
        "__GL_SHADER_DISK_CACHE": "1",
        "__GL_SHADER_DISK_CACHE_PATH": str(args.work / "nvcache"),
        "__GL_SHADER_DISK_CACHE_APP_NAME": args.app_name,
        "__GL_SHADER_DISK_CACHE_SKIP_CLEANUP": "1",
        "__GL_SHADER_DISK_CACHE_SIZE": str(16 << 30),
        "KYTY_RT_EMULATION": env.get("KYTY_RT_EMULATION", "0"),
        "KYTY_RT_STATS": "0",
    })
    log = args.work / "gate.log"
    with open(log, "w", encoding="utf-8") as out:
        code = subprocess.call([str(args.tool / "kyty_precache"), str(args.work), args.title, args.version,
                                str(args.timeout)], env=env, stdout=out, stderr=subprocess.STDOUT)
    summary = summarize(log)
    compiles = sum(summary["compiles"].values())
    passed = (code == 0 and compiles == 0 and summary["refused"] == 0 and summary["invalidated"] == 0
              and summary["loaded_mb"] is not None)
    kinds = ", ".join(f"{kind} {count}" for kind, count in sorted(summary["compiles"].items())) or "none"
    print(f"startup gate: {'PASS' if passed else 'FAIL'}: exit {code}, {binaries} pipeline binaries, "
          f"driver cache {summary['loaded_mb']} MB, driver compilations {compiles} ({kinds}), "
          f"binaries refused {summary['refused']}, cache invalidated {summary['invalidated']}, "
          f"saves failed {summary['save_failed']}")
    if summary["idle"]:
        print(summary["idle"])
    print(f"log: {log}")
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
