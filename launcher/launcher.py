#!/usr/bin/env python3
"""AnyKyty v0.3.0 graphical launcher entry point."""

from __future__ import annotations

import argparse
import importlib.util
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from anykyty_launcher.config import APP_NAME, VERSION, default_data_dir  # noqa: E402


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=f"{APP_NAME} {VERSION}")
    parser.add_argument("--version", action="version", version=f"{APP_NAME} {VERSION}")
    parser.add_argument("--check", action="store_true",
                        help="print environment checks and exit without opening a window")
    parser.add_argument("--data-dir", default="",
                        help="override the user data directory for this process")
    parser.add_argument("--no-vulkan-query", action="store_true",
                        help="use /sys and lspci only; do not run vulkaninfo")
    args = parser.parse_args(argv)

    if args.data_dir:
        os.environ["ANYKYTY_LAUNCHER_DATA"] = str(Path(args.data_dir).expanduser())
    if args.no_vulkan_query:
        os.environ["ANYKYTY_VULKAN_QUERY"] = "off"

    tkinter_available = importlib.util.find_spec("tkinter") is not None
    if args.check:
        print(f"{APP_NAME} {VERSION}")
        print(f"Python: {sys.version.split()[0]}")
        print(f"Data directory: {default_data_dir()}")
        print(f"Tkinter: {'available' if tkinter_available else 'missing'}")
        return 0 if tkinter_available else 2

    if not tkinter_available:
        print(
            "Tkinter is not available in this Python installation.\n"
            "Install the Tk binding for your distribution, for example:\n"
            "  Fedora:  sudo dnf install python3-tkinter\n"
            "  Debian:  sudo apt install python3-tk\n"
            "  Arch:    sudo pacman -S tk\n"
            "The launcher itself uses only the Python standard library.",
            file=sys.stderr)
        return 2

    from anykyty_launcher.ui import run
    return run()


if __name__ == "__main__":
    raise SystemExit(main())
