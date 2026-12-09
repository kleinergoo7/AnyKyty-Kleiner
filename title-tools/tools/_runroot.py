"""Resolve a prepared GTA VI run root without hard-coding a machine path.

A run root is the directory produced by the launcher: it contains ``opt/``
(launcher plus libraries), a data directory (``data`` or the legacy names
``launcher-data`` / ``distrobox-data``) and the prepared profile tree.

Resolution order:
1. ``ANYKYTY_RUN_ROOT`` environment variable;
2. the parent of this ``tools`` directory, when it looks like a run root;
3. the current working directory, when it looks like a run root.

Nothing here inspects a container, VM or Distrobox identity; the scripts run in
the current userspace and only need these paths.
"""

from __future__ import annotations

import os
from pathlib import Path

DATA_DIR_NAMES = ("data", "launcher-data", "distrobox-data")


def looks_like_run_root(path: Path) -> bool:
    if (path / "opt" / "launcher").is_dir():
        return True
    return any((path / name).is_dir() for name in DATA_DIR_NAMES)


def run_root() -> Path:
    configured = os.environ.get("ANYKYTY_RUN_ROOT", "").strip()
    if configured:
        return Path(configured).expanduser().resolve()

    install_root = Path(__file__).resolve().parent.parent
    if looks_like_run_root(install_root):
        return install_root

    current = Path.cwd()
    if looks_like_run_root(current):
        return current.resolve()

    raise SystemExit(
        "no prepared run root found; set ANYKYTY_RUN_ROOT to the directory that "
        "contains opt/ and the launcher data directory"
    )


def resolve_data_dir(root: Path) -> Path:
    """Return the existing launcher data directory, or the neutral default.

    ``distrobox-data`` is accepted only as a legacy on-disk label. New run
    roots use ``data``.
    """
    for name in DATA_DIR_NAMES:
        candidate = root / name
        if candidate.is_dir():
            return candidate
    return root / "data"


def source_root(tools_dir: Path) -> Path:
    """Return the AnyKyty source checkout that contains this tools directory.

    The default assumes the scripts live in ``<repo>/title-tools/tools``. Override with
    ``ANYKYTY_SOURCE_ROOT`` when running an installed copy.
    """
    configured = os.environ.get("ANYKYTY_SOURCE_ROOT", "").strip()
    if configured:
        return Path(configured).expanduser().resolve()
    candidate = tools_dir.parent.parent
    if (candidate / "tools" / "unwrap_self.py").is_file():
        return candidate
    return tools_dir.parent.parent
