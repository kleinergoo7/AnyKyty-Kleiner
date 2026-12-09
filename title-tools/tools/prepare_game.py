#!/usr/bin/env python3
"""Inspect an FPKG and prepare the AnyKyty runtime without launching the GPU.

Uses the shipped launcher's own Python API so the result is byte-identical to
what the Tk launcher produces (profile JSON, run dir, libs symlink).

No full package extraction: only the selected executable and bundled guest
modules are streamed out of the FPKG.  Everything else stays in the package and
is streamed at runtime through ANYPS5_PKG + libpkgstream.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import sys
import traceback
from pathlib import Path

from _runroot import resolve_data_dir, run_root, source_root

HERE = Path(__file__).resolve().parent
RUN_ROOT = run_root()
OPT = RUN_ROOT / "opt"
LAUNCHER = OPT / "launcher"
DATA_DIR = resolve_data_dir(RUN_ROOT)
LOG_DIR = RUN_ROOT / "logs"

sys.path.insert(0, str(LAUNCHER))

from anykyty_launcher.config import (  # noqa: E402
    ConfigStore,
    identity_for_package,
    make_profile_key,
)
from anykyty_launcher.pkgstream import (  # noqa: E402
    PkgStream,
    discover_package,
    locate_libpkgstream,
)
from anykyty_launcher.relinker import (  # noqa: E402
    PrepareOptions,
    prepare_executable,
)
from anykyty_launcher.runner import ensure_libraries  # noqa: E402
from anykyty_launcher.util import timestamp_slug  # noqa: E402


def log(msg: str) -> None:
    print(f"[prepare] {msg}", flush=True)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("package")
    ap.add_argument("--unwrap-helper", default="")
    ap.add_argument("--data-dir", default="")
    ap.add_argument("--inspect-only", action="store_true")
    args = ap.parse_args()

    data_dir = Path(args.data_dir).expanduser() if args.data_dir else DATA_DIR
    os.environ["ANYKYTY_LAUNCHER_DATA"] = str(data_dir)
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    helpers = data_dir / "helpers"
    helpers.mkdir(parents=True, exist_ok=True)

    package = str(Path(args.package).expanduser().resolve())
    lib = str(OPT / "libs" / "libpkgstream.so")
    relinker = str(OPT / "relinker")
    libraries = str(OPT / "libs")
    unwrap = args.unwrap_helper or str(source_root(HERE) / "tools" / "unwrap_self.py")

    check = locate_libpkgstream(lib, "")
    if not check.ok:
        raise SystemExit(f"libpkgstream: {check.message}")
    log(f"libpkgstream={check.path} matches_tested={check.matches_tested}")

    store = ConfigStore(data_dir)
    stream = PkgStream(check.path, package, lib_dir=helpers)
    stream.open()
    scan = discover_package(stream, package)
    log(f"title={scan.title_id} version={scan.content_version} name={scan.title_name!r}")
    log(f"metadata_source={scan.metadata_source} selected={scan.selected}")
    log(f"candidates={[c.path for c in scan.candidates]}")
    log(f"executable_magic={[c.magic for c in scan.candidates if c.path == scan.selected]}")
    log(f"modules={len(scan.modules)}")
    for m in scan.modules[:20]:
        log(f"  module {m.path} size={m.size} magic={m.magic}")
    for w in scan.warnings:
        log(f"warning: {w}")

    (RUN_ROOT / "evidence" / "package-scan.json").write_text(
        json.dumps(scan.to_metadata(), indent=2) + "\n")

    identity = identity_for_package(package)
    metadata = scan.to_metadata()
    key = make_profile_key(metadata.get("title_id", ""),
                           metadata.get("content_version", ""),
                           identity.get("fingerprint", ""))
    store.ensure_profile_dirs(key)
    profile = store.load_profile(key)
    if profile is None:
        profile = store.create_profile(package, identity, metadata, scan.selected)
    else:
        profile.package_path = package
        profile.package_size = identity["size"]
        profile.package_mtime_ns = identity["mtime_ns"]
        profile.fingerprint = identity["fingerprint"]
        profile.title_id = metadata.get("title_id", profile.title_id)
        profile.content_version = metadata.get("content_version", profile.content_version)
        profile.title_name = metadata.get("title_name", profile.title_name)
        profile.candidates = metadata.get("candidates", [])
        if not profile.executable_path:
            profile.executable_path = scan.selected
    store.save_profile(profile)
    log(f"profile_key={key}")
    log(f"profile_dir={store.profile_dir(key)}")

    config = store.load_app_config()
    config.source_root = ""
    config.relinker_path = relinker
    config.libpkgstream_path = str(check.path)
    config.unwrap_helper = unwrap
    config.libraries_path = libraries
    config.last_package = package
    config.last_profile = key
    config.log_level = "Normal"
    store.save_app_config(config)

    if args.inspect_only:
        log("inspect-only: stopping before relink")
        return 0

    out = store.run_dir(key) / "app.elf"
    wd = store.work_dir(key)
    state_path = RUN_ROOT / "evidence" / "prepare-state.json"

    def progress(value: float, text: str) -> None:
        log(f"progress {value:5.1f}% {text}")
        state_path.write_text(json.dumps({"progress": value, "text": text,
                                          "phase": "prepare", "key": key}) + "\n")

    options = PrepareOptions(
        relinker=relinker,
        output_elf=out,
        workdir=wd,
        helper=unwrap,
        to_intel=False,
        skip_modules=False,
        registry=False,
        extra_relinker_args=(),
    )
    result = prepare_executable(stream, scan, options,
                                environment=os.environ.copy(),
                                log=log, progress=progress)
    profile.prepared = {
        "app_elf": result.app_elf,
        "run_dir": str(store.run_dir(key)),
        "prepared_at": timestamp_slug(),
        "modules": result.modules,
        "relinker": relinker,
    }
    # The launcher relinks in work/ (writing work/app0) and moves app.elf to
    # run/, but the ELF's DT_NEEDED uses $ORIGIN/app0. Stage app0 beside the
    # executable so the runtime layout matches the relinker's own tree.
    work_app0 = wd / "app0"
    run_app0 = store.run_dir(key) / "app0"
    if work_app0.is_dir() and not run_app0.exists():
        shutil.copytree(work_app0, run_app0)
        log(f"staged app0 -> {run_app0}")

    # Metadata-only materialization: the startup path resolver refuses
    # archive-only files for a few /app0/sce_sys reads (param.json,
    # playgo-*.dat). Stream just the small metadata into the run layout; the
    # large assets stay in the FPKG and are read through libpkgstream.
    # icon0.png is read synchronously while the VideoOut window is created; it
    # is larger than the metadata limit, and archive-only reads are not
    # implemented, so without this the window creation throws and VideoOut
    # never attaches. Keep the small-metadata rule for everything else.
    startup_files = {"sce_sys/icon0.png"}

    def materialize(path: str, limit: int = 65536) -> None:
        for entry in stream.list_path(path):
            if entry.is_dir:
                materialize(entry.path, limit)
            elif (entry.size <= limit or entry.path in startup_files) and not Path(entry.path).name.startswith("."):
                dest = run_app0 / entry.path
                dest.parent.mkdir(parents=True, exist_ok=True)
                stream.extract(entry.path, dest)
                log(f"metadata {entry.size:>7} {entry.path}")

    if run_app0.is_dir():
        materialize("sce_sys")
    ensure_libraries(store.run_dir(key), libraries)
    store.save_profile(profile)
    state_path.write_text(json.dumps({"progress": 100.0, "text": "prepared",
                                      "phase": "done", "key": key}) + "\n")
    log(f"app_elf={result.app_elf}")
    log(f"app_elf_size={Path(result.app_elf).stat().st_size}")
    log(f"modules_written={len(result.modules)}")
    log("preparation complete")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception:
        traceback.print_exc()
        raise SystemExit(1)
