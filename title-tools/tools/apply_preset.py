#!/usr/bin/env python3
"""Apply the launcher's hardware-derived preset to an existing profile.

Mirrors the Tk launcher: detect_hardware -> derive_presets -> default_preset_name.
No model-specific values are hardcoded; the preset comes from detection.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from _runroot import resolve_data_dir, run_root

HERE = Path(__file__).resolve().parent
RUN_ROOT = run_root()
LAUNCHER = RUN_ROOT / "opt" / "launcher"
DATA_DIR = resolve_data_dir(RUN_ROOT)
sys.path.insert(0, str(LAUNCHER))

from anykyty_launcher.config import ConfigStore  # noqa: E402
from anykyty_launcher.hardware import detect_hardware, hardware_lines  # noqa: E402
from anykyty_launcher.presets import (  # noqa: E402
    DEFAULT_SETTINGS,
    default_preset_name,
    derive_presets,
)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--key", required=True)
    ap.add_argument("--width", type=int, default=1920)
    ap.add_argument("--height", type=int, default=1080)
    ap.add_argument("--preset", default="")
    ap.add_argument("--data-dir", default="")
    args = ap.parse_args()

    store = ConfigStore(Path(args.data_dir).expanduser() if args.data_dir else DATA_DIR)
    profile = store.load_profile(args.key)
    if profile is None:
        raise SystemExit(f"profile not found: {args.key}")

    hw = detect_hardware(display_size=(args.width, args.height))
    for line in hardware_lines(hw):
        print(line)
    for gpu in hw.gpus:
        print(f"GPU: {gpu.name} | driver={gpu.driver_name or gpu.driver} | "
              f"vram={gpu.vram_mb} MiB | polaris={gpu.is_polaris} | software={gpu.is_software}")
    print(f"selected_index={hw.selected_index}")

    presets = derive_presets(hw, (args.width, args.height))
    name = args.preset or default_preset_name(hw)
    if name not in presets:
        name = "Medium"
    settings = presets[name]
    profile.settings = dict(settings)
    store.save_profile(profile)
    print(f"applied preset={name}")
    print(json.dumps(settings, indent=1, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
