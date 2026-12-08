"""Tkinter graphical launcher.

The UI is intentionally conservative: preparation and the game process run in
worker threads, progress is reported through a queue, and the log pane shows
the exact child output.  No emulator is started by the launcher's tests.
"""

from __future__ import annotations

import os
import queue
import shutil
import subprocess
import sys
import threading
import traceback
from pathlib import Path
from typing import Any

import tkinter as tk
from tkinter import filedialog, messagebox, scrolledtext, ttk

from .archive import (create_save_directories, find_app0_zar, input_kind, merge_tree,
                      open_input_stream, stage_app0_from_folder, stage_sce_sys)
from .config import (APP_NAME, VERSION, AppConfig, ConfigError, ConfigStore, Profile,
                     default_profile_settings, make_profile_key)
from .cpu import (allow_no_avx2, avx2_required, build_march, detect_features,
                  to_intel_requested)
from .errors import write_summary
from .fps import fps_text
from .hardware import HardwareInfo, detect_hardware, hardware_lines
from .pkgstream import (PkgStream, PkgStreamError, TESTED_LIBPKGSTREAM_SHA256,
                        discover_package, locate_libpkgstream)
from .presets import DEFAULT_SETTINGS, PRESET_NAMES, default_preset_name, derive_presets
from .relinker import (PrepareError, PrepareOptions, find_relinker, find_unwrap_helper,
                       parse_extra_relinker_args, prepare_executable)
from .runner import (CacheResetError, LaunchError, build_launch_context, cache_summary,
                     collect_fps, ensure_libraries, reset_cache)
from .util import ensure_dir, human_size, identity_for_input, timestamp_slug
from .validation import ValidationError, parse_env_lines, validate_advanced, validate_settings


def _remove_path(path: Path) -> None:
    if path.is_symlink() or path.is_file():
        path.unlink()
    elif path.is_dir():
        shutil.rmtree(path)


class LauncherApp:
    def __init__(self, root: tk.Tk, store: ConfigStore, config: AppConfig):
        self.root = root
        self.store = store
        self.config = config
        self.hw: HardwareInfo | None = None
        self.scan = None
        self.profile: Profile | None = None
        self.presets: dict[str, dict[str, Any]] = {}
        self.events: queue.Queue[tuple[Any, ...]] = queue.Queue()
        self.proc: subprocess.Popen[str] | None = None
        self.stop_requested = False
        self.log_buffer: list[str] = []
        self.cpu_features: Any = None
        self.last_log_path: str = ""
        self._closing = False
        self._live_job: str | None = None

        self._build_vars()
        self._build_ui()
        self._load_into_ui()
        self.root.protocol("WM_DELETE_WINDOW", self._on_close)
        self.root.after(120, self._poll)
        self.root.after(400, self._detect_hardware_async)
        if self.config.last_package and Path(self.config.last_package).exists():
            self.root.after(800, self._inspect_package)

    # ------------------------------------------------------------------ vars
    def _build_vars(self) -> None:
        self.var_package = tk.StringVar()
        self.var_title = tk.StringVar(value="not inspected")
        self.var_version = tk.StringVar(value="")
        self.var_title_name = tk.StringVar(value="")
        self.var_executable = tk.StringVar()
        self.var_metadata_source = tk.StringVar(value="")
        self.var_status = tk.StringVar(value="Ready")
        self.var_progress = tk.DoubleVar(value=0.0)
        self.var_progress_text = tk.StringVar(value="")
        self.var_rendered = tk.StringVar(value="Rendered FPS: not available")
        self.var_presentation = tk.StringVar(value="Presentation FPS: not available")
        self.var_shader = tk.StringVar(value="Shader compilation: idle")
        self.var_loading = tk.StringVar(value="Loading: not started")
        self.var_classification = tk.StringVar(value="Hardware: detecting…")
        self.var_preset = tk.StringVar(value="Medium")
        self.var_data_dir = tk.StringVar(value=str(self.store.data_dir))
        self.var_source_root = tk.StringVar(value=self.config.source_root)
        self.var_relinker = tk.StringVar(value=self.config.relinker_path)
        self.var_libpkg = tk.StringVar(value=self.config.libpkgstream_path)
        self.var_libpkg_sha = tk.StringVar(value=self.config.libpkgstream_sha256)
        self.var_unwrap = tk.StringVar(value=self.config.unwrap_helper)
        self.var_libraries = tk.StringVar(value=self.config.libraries_path)
        self.var_launch_command = tk.StringVar(value="{app_elf}")
        self.var_extra_args = tk.StringVar(value="")
        self.var_relinker_args = tk.StringVar(value="")
        self.var_log_level = tk.StringVar(value=self.config.log_level)
        self.var_to_intel = tk.StringVar(value="auto")
        self.var_skip_modules = tk.BooleanVar(value=False)
        self.var_registry = tk.BooleanVar(value=False)
        self.var_allow_untested = tk.BooleanVar(value=self.config.allow_untested)
        self.var_vulkan_query = tk.BooleanVar(value=self.config.vulkan_query)
        self.var_mapping_file = tk.StringVar(value="")

        self.setting_vars: dict[str, tk.Variable] = {
            "resolution_scale": tk.StringVar(value="0.83"),
            "output_width": tk.StringVar(value="1600"),
            "output_height": tk.StringVar(value="900"),
            "upscale": tk.StringVar(value="fsr"),
            "fsr_sharpness": tk.StringVar(value="0.20"),
            "async_pipelines": tk.StringVar(value="1"),
            "shader_cache": tk.BooleanVar(value=True),
            "compile_workers": tk.StringVar(value="4"),
            "memory_budget_mb": tk.StringVar(value="0"),
            "pipeline_libraries": tk.BooleanVar(value=False),
            "table_descriptor_writes": tk.BooleanVar(value=True),
            "native_rt": tk.StringVar(value="auto"),
            "polaris_workaround": tk.BooleanVar(value=False),
            "left_deadzone": tk.StringVar(value="0"),
            "right_deadzone": tk.StringVar(value="0"),
            "mouse_sensitivity": tk.StringVar(value="1.0"),
            "swap_confirm_cancel": tk.BooleanVar(value=False),
        }

    # -------------------------------------------------------------------- UI
    def _build_ui(self) -> None:
        self.root.title(f"AnyKyty Launcher {VERSION}")
        self.root.geometry("1120x780")
        self.root.minsize(920, 640)
        self.root.columnconfigure(0, weight=1)
        self.root.rowconfigure(2, weight=1)

        header = ttk.Frame(self.root, padding=(14, 12, 14, 4))
        header.grid(row=0, column=0, sticky="ew")
        header.columnconfigure(0, weight=1)
        ttk.Label(header, text=f"AnyKyty Launcher {VERSION}",
                  font=("TkDefaultFont", 18, "bold")).grid(row=0, column=0, sticky="w")
        ttk.Label(header, text="Experimental build. Rendered FPS and presentation FPS are reported separately.",
                  foreground="#555555").grid(row=1, column=0, sticky="w", pady=(2, 0))

        package_box = ttk.LabelFrame(self.root, text="Game input", padding=10)
        package_box.grid(row=1, column=0, sticky="ew", padx=14, pady=6)
        package_box.columnconfigure(1, weight=1)
        ttk.Label(package_box, text="Package:").grid(row=0, column=0, sticky="w")
        ttk.Entry(package_box, textvariable=self.var_package).grid(row=0, column=1, sticky="ew", padx=6)
        ttk.Button(package_box, text="Browse…", command=self._choose_package).grid(row=0, column=2)
        ttk.Button(package_box, text="Folder…", command=self._choose_folder).grid(row=0, column=3, padx=(6, 0))
        ttk.Button(package_box, text="Inspect", command=self._inspect_package).grid(row=0, column=4, padx=(6, 0))
        ttk.Label(package_box, text="FPKG, app0.zar or an extracted game folder. Only the executable, "
                                    "modules and sce_sys are staged; FPKG/.zar data stays in the input "
                                    "and an extracted folder's app0 is staged.",
                  foreground="#555555").grid(row=1, column=0, columnspan=5, sticky="w", pady=(6, 0))

        self.notebook = ttk.Notebook(self.root)
        self.notebook.grid(row=2, column=0, sticky="nsew", padx=14, pady=6)
        self._build_game_tab()
        self._build_graphics_tab()
        self._build_input_tab()
        self._build_advanced_tab()
        self._build_log_tab()

        status = ttk.Frame(self.root, padding=(14, 2, 14, 8))
        status.grid(row=3, column=0, sticky="ew")
        status.columnconfigure(0, weight=1)
        ttk.Label(status, textvariable=self.var_status).grid(row=0, column=0, sticky="w")
        ttk.Label(status, textvariable=self.var_classification).grid(row=0, column=1, sticky="e")

    def _build_game_tab(self) -> None:
        tab = ttk.Frame(self.notebook, padding=12)
        self.notebook.add(tab, text="Game")
        tab.columnconfigure(1, weight=1)

        info = ttk.LabelFrame(tab, text="Detected game", padding=10)
        info.grid(row=0, column=0, columnspan=3, sticky="ew")
        info.columnconfigure(1, weight=1)
        rows = (
            ("Title:", self.var_title_name),
            ("Title id:", self.var_title),
            ("Content version:", self.var_version),
            ("Metadata:", self.var_metadata_source),
        )
        for index, (label, value) in enumerate(rows):
            ttk.Label(info, text=label).grid(row=index, column=0, sticky="w", pady=1)
            ttk.Label(info, textvariable=value).grid(row=index, column=1, sticky="w", padx=8, pady=1)

        ttk.Label(info, text="Executable:").grid(row=4, column=0, sticky="w", pady=(6, 1))
        self.exec_combo = ttk.Combobox(info, textvariable=self.var_executable, state="readonly")
        self.exec_combo.grid(row=4, column=1, sticky="ew", padx=8, pady=(6, 1))
        self.exec_combo.bind("<<ComboboxSelected>>", self._executable_selected)

        prepare = ttk.LabelFrame(tab, text="Executable preparation", padding=10)
        prepare.grid(row=1, column=0, columnspan=3, sticky="ew", pady=8)
        prepare.columnconfigure(0, weight=1)
        self.prepare_button = ttk.Button(prepare, text="Prepare executable", command=self._prepare)
        self.prepare_button.grid(row=0, column=0, sticky="w")
        ttk.Label(prepare, textvariable=self.var_progress_text).grid(row=0, column=1, sticky="e")
        self.progress = ttk.Progressbar(prepare, variable=self.var_progress, maximum=100.0)
        self.progress.grid(row=1, column=0, columnspan=2, sticky="ew", pady=(6, 2))
        self.prepare_note = ttk.Label(
            prepare,
            text="The relinker writes app.elf in this game's profile; no files in the core source tree are changed.",
            foreground="#555555")
        self.prepare_note.grid(row=2, column=0, columnspan=2, sticky="w", pady=(4, 0))

        run_box = ttk.LabelFrame(tab, text="Run", padding=10)
        run_box.grid(row=2, column=0, columnspan=3, sticky="ew")
        run_box.columnconfigure(3, weight=1)
        self.launch_button = ttk.Button(run_box, text="Launch", command=self._launch)
        self.launch_button.grid(row=0, column=0)
        self.stop_button = ttk.Button(run_box, text="Stop", command=self._stop, state="disabled")
        self.stop_button.grid(row=0, column=1, padx=6)
        self.loading_label = ttk.Label(run_box, textvariable=self.var_loading)
        self.loading_label.grid(row=0, column=2, padx=12, sticky="w")
        ttk.Label(run_box, textvariable=self.var_shader).grid(row=0, column=3, sticky="e")
        self.run_progress = ttk.Progressbar(run_box, mode="indeterminate")
        self.run_progress.grid(row=1, column=0, columnspan=4, sticky="ew", pady=(8, 0))

        fps_box = ttk.LabelFrame(tab, text="Frame rate (separate measurements)", padding=10)
        fps_box.grid(row=3, column=0, columnspan=3, sticky="ew", pady=8)
        fps_box.columnconfigure(1, weight=1)
        ttk.Label(fps_box, text="Rendered FPS:").grid(row=0, column=0, sticky="w")
        ttk.Label(fps_box, textvariable=self.var_rendered, foreground="#0b5394").grid(row=0, column=1, sticky="w", padx=8)
        ttk.Label(fps_box, text="Presentation FPS:").grid(row=1, column=0, sticky="w")
        ttk.Label(fps_box, textvariable=self.var_presentation, foreground="#6a329f").grid(row=1, column=1, sticky="w", padx=8)
        ttk.Label(fps_box, text="Rendered FPS comes from completed frame-profile flips. "
                                "Presentation FPS is the run report's presented-frame window or a present log sample.",
                  foreground="#555555").grid(row=2, column=0, columnspan=2, sticky="w", pady=(6, 0))

    def _build_graphics_tab(self) -> None:
        tab = ttk.Frame(self.notebook, padding=12)
        self.notebook.add(tab, text="Graphics")
        tab.columnconfigure(0, weight=1)
        tab.columnconfigure(1, weight=1)
        tab.rowconfigure(0, weight=1)

        left = ttk.LabelFrame(tab, text="Preset and runtime settings", padding=10)
        left.grid(row=0, column=0, sticky="nsew", padx=(0, 6))
        left.columnconfigure(1, weight=1)

        ttk.Label(left, text="Preset:").grid(row=0, column=0, sticky="w")
        preset_combo = ttk.Combobox(left, textvariable=self.var_preset, state="readonly",
                                    values=PRESET_NAMES)
        preset_combo.grid(row=0, column=1, sticky="ew", padx=6)
        ttk.Button(left, text="Apply", command=self._apply_preset).grid(row=0, column=2)

        row = 1
        def add_entry(label: str, key: str, note: str = "") -> None:
            nonlocal row
            ttk.Label(left, text=label).grid(row=row, column=0, sticky="w", pady=2)
            ttk.Entry(left, textvariable=self.setting_vars[key]).grid(row=row, column=1, sticky="ew", padx=6, pady=2)
            if note:
                ttk.Label(left, text=note, foreground="#666666").grid(row=row, column=2, sticky="w")
            row += 1

        add_entry("Resolution scale", "resolution_scale", "0.25–1.0")
        add_entry("Output width", "output_width", "even pixels")
        add_entry("Output height", "output_height", "even pixels")
        ttk.Label(left, text="Upscaler").grid(row=row, column=0, sticky="w", pady=2)
        ttk.Combobox(left, textvariable=self.setting_vars["upscale"], state="readonly",
                     values=("off", "fsr", "cmaa2", "rcas")).grid(row=row, column=1, sticky="ew", padx=6)
        row += 1
        add_entry("FSR sharpness", "fsr_sharpness", "0.0–2.0")
        ttk.Label(left, text="Async pipelines").grid(row=row, column=0, sticky="w", pady=2)
        ttk.Combobox(left, textvariable=self.setting_vars["async_pipelines"], state="readonly",
                     values=("0", "1", "2")).grid(row=row, column=1, sticky="ew", padx=6)
        row += 1
        add_entry("Memory budget (MiB)", "memory_budget_mb", "0 = automatic")
        add_entry("Compile workers", "compile_workers", "1–16")
        ttk.Checkbutton(left, text="Keep shader cache on disk", variable=self.setting_vars["shader_cache"]).grid(
            row=row, column=0, columnspan=2, sticky="w", pady=2)
        row += 1
        ttk.Checkbutton(left, text="Graphics pipeline libraries", variable=self.setting_vars["pipeline_libraries"]).grid(
            row=row, column=0, columnspan=2, sticky="w", pady=2)
        row += 1
        ttk.Checkbutton(left, text="Descriptor writes (RADV)", variable=self.setting_vars["table_descriptor_writes"]).grid(
            row=row, column=0, columnspan=2, sticky="w", pady=2)
        row += 1
        ttk.Label(left, text="Native ray tracing").grid(row=row, column=0, sticky="w", pady=2)
        ttk.Combobox(left, textvariable=self.setting_vars["native_rt"], state="readonly",
                     values=("auto", "0", "1")).grid(row=row, column=1, sticky="ew", padx=6)
        row += 1
        ttk.Checkbutton(left, text="Polaris/RADV conditional workaround", variable=self.setting_vars["polaris_workaround"]).grid(
            row=row, column=0, columnspan=2, sticky="w", pady=2)

        right = ttk.LabelFrame(tab, text="Detected hardware and evidence", padding=10)
        right.grid(row=0, column=1, sticky="nsew", padx=(6, 0))
        right.columnconfigure(0, weight=1)
        right.rowconfigure(0, weight=1)
        self.hw_text = tk.Text(right, height=24, wrap="word", state="disabled",
                               background="#fafafa", relief="flat")
        self.hw_text.grid(row=0, column=0, sticky="nsew")
        scroll = ttk.Scrollbar(right, orient="vertical", command=self.hw_text.yview)
        scroll.grid(row=0, column=1, sticky="ns")
        self.hw_text.configure(yscrollcommand=scroll.set)
        ttk.Button(right, text="Detect hardware again", command=self._detect_hardware_async).grid(
            row=1, column=0, sticky="w", pady=(6, 0))
        ttk.Label(right, text="Classification is evidence-based: Supported, Experimental or Untested. "
                              "It is not a compatibility guarantee.",
                  foreground="#555555", wraplength=460).grid(row=2, column=0, sticky="w", pady=(6, 0))

    def _build_input_tab(self) -> None:
        tab = ttk.Frame(self.notebook, padding=12)
        self.notebook.add(tab, text="Input")
        tab.columnconfigure(1, weight=1)
        ttk.Label(tab, text="Input mapping is written to this game's profile; it never changes another game.",
                  foreground="#555555").grid(row=0, column=0, columnspan=3, sticky="w", pady=(0, 8))
        entries = (
            ("Left stick deadzone (%)", "left_deadzone"),
            ("Right stick deadzone (%)", "right_deadzone"),
            ("Mouse sensitivity", "mouse_sensitivity"),
        )
        for index, (label, key) in enumerate(entries, 1):
            ttk.Label(tab, text=label).grid(row=index, column=0, sticky="w", pady=3)
            ttk.Entry(tab, textvariable=self.setting_vars[key]).grid(row=index, column=1, sticky="ew", padx=8)
        ttk.Checkbutton(tab, text="Swap confirm and cancel", variable=self.setting_vars["swap_confirm_cancel"]).grid(
            row=4, column=0, columnspan=2, sticky="w", pady=6)
        ttk.Label(tab, text="Custom mapping file (optional)").grid(row=5, column=0, sticky="w", pady=3)
        ttk.Entry(tab, textvariable=self.var_mapping_file).grid(row=5, column=1, sticky="ew", padx=8)
        ttk.Button(tab, text="Browse…", command=self._choose_mapping).grid(row=5, column=2)
        ttk.Label(tab, text="Leave empty to generate anyps5-input.ini in the profile run folder.",
                  foreground="#666666").grid(row=6, column=0, columnspan=3, sticky="w", pady=(4, 0))

    def _build_advanced_tab(self) -> None:
        tab = ttk.Frame(self.notebook, padding=12)
        self.notebook.add(tab, text="Advanced / Debug")
        tab.columnconfigure(1, weight=1)
        self.advanced_tab = tab

        paths = ttk.LabelFrame(tab, text="Paths (empty means auto-detect)", padding=10)
        paths.grid(row=0, column=0, columnspan=2, sticky="ew")
        paths.columnconfigure(1, weight=1)
        path_rows = (
            ("Data directory", self.var_data_dir, ""),
            ("Core source tree", self.var_source_root, "dir"),
            ("Relinker", self.var_relinker, "file"),
            ("libpkgstream.so", self.var_libpkg, "file"),
            ("SELF unwrap helper", self.var_unwrap, "file"),
            ("Runtime libraries", self.var_libraries, "dir"),
        )
        for index, (label, variable, browse_kind) in enumerate(path_rows):
            ttk.Label(paths, text=label).grid(row=index, column=0, sticky="w", pady=2)
            ttk.Entry(paths, textvariable=variable).grid(row=index, column=1, sticky="ew", padx=6)
            if browse_kind == "dir":
                ttk.Button(paths, text="…", width=3,
                           command=lambda var=variable: self._browse_dir(var)).grid(row=index, column=2)
            elif browse_kind == "file":
                ttk.Button(paths, text="…", width=3,
                           command=lambda var=variable: self._browse_file(var)).grid(row=index, column=2)
        sha_row = len(path_rows)
        ttk.Label(paths, text="Expected libpkgstream SHA-256").grid(row=sha_row, column=0, sticky="w", pady=2)
        ttk.Entry(paths, textvariable=self.var_libpkg_sha).grid(row=sha_row, column=1, sticky="ew", padx=6)
        ttk.Button(paths, text="Check", command=self._check_library).grid(row=sha_row, column=2)
        ttk.Button(paths, text="Use tested hash", command=lambda: self.var_libpkg_sha.set(
            TESTED_LIBPKGSTREAM_SHA256)).grid(row=sha_row + 1, column=1, sticky="w", padx=6, pady=(2, 0))
        ttk.Label(paths, text="libpkgstream.so is built and shipped with the release from the "
                              "source in the repository. If it is missing, the installation is "
                              "incomplete; the launcher reports the expected install/runtime path. "
                              "'Use tested hash' fills the audited 2026-12-02 reference.",
                  foreground="#666666", wraplength=760).grid(row=sha_row + 2, column=0, columnspan=3,
                                                              sticky="w", pady=(4, 0))
        ttk.Label(paths, text="The data directory is read at startup; change ANYKYTY_LAUNCHER_DATA or restart "
                              "the launcher after editing it.",
                  foreground="#666666").grid(row=sha_row + 3, column=0, columnspan=3, sticky="w", pady=(4, 0))

        opts = ttk.LabelFrame(tab, text="Launch and debug", padding=10)
        opts.grid(row=1, column=0, columnspan=2, sticky="ew", pady=8)
        opts.columnconfigure(1, weight=1)
        ttk.Label(opts, text="Launch command").grid(row=0, column=0, sticky="w", pady=2)
        ttk.Entry(opts, textvariable=self.var_launch_command).grid(row=0, column=1, sticky="ew", padx=6)
        ttk.Label(opts, text="Placeholders: {app_elf} {pkg} {profile} {run_dir} {libpkgstream} {libs}",
                  foreground="#666666").grid(row=1, column=1, sticky="w", padx=6)
        ttk.Label(opts, text="Extra game args").grid(row=2, column=0, sticky="w", pady=2)
        ttk.Entry(opts, textvariable=self.var_extra_args).grid(row=2, column=1, sticky="ew", padx=6)
        ttk.Label(opts, text="Extra relinker args").grid(row=3, column=0, sticky="w", pady=2)
        ttk.Entry(opts, textvariable=self.var_relinker_args).grid(row=3, column=1, sticky="ew", padx=6)
        ttk.Label(opts, text="Log level").grid(row=4, column=0, sticky="w", pady=2)
        ttk.Combobox(opts, textvariable=self.var_log_level, state="readonly",
                     values=("Normal", "Debug", "Quiet")).grid(row=4, column=1, sticky="w", padx=6)
        ttk.Label(opts, text="Intel instruction lowering").grid(row=5, column=0, sticky="w", pady=2)
        ttk.Combobox(opts, textvariable=self.var_to_intel, state="readonly",
                     values=("auto", "off", "on")).grid(row=5, column=1, sticky="w", padx=6)
        ttk.Checkbutton(opts, text="Skip bundled module processing (advanced; homebrew only)",
                        variable=self.var_skip_modules).grid(row=6, column=0, columnspan=2, sticky="w", pady=2)
        ttk.Checkbutton(opts, text="Write relinker registry manifest",
                        variable=self.var_registry).grid(row=7, column=0, columnspan=2, sticky="w", pady=2)
        ttk.Checkbutton(opts, text="Allow launch when hardware is Untested",
                        variable=self.var_allow_untested).grid(row=8, column=0, columnspan=2, sticky="w", pady=2)
        ttk.Checkbutton(opts, text="Run read-only Vulkan capability query",
                        variable=self.var_vulkan_query).grid(row=9, column=0, columnspan=2, sticky="w", pady=2)

        env_box = ttk.LabelFrame(tab, text="Environment overrides (KEY=VALUE, one per line; values are not logged)",
                                 padding=10)
        env_box.grid(row=2, column=0, columnspan=2, sticky="nsew")
        tab.rowconfigure(2, weight=1)
        env_box.columnconfigure(0, weight=1)
        env_box.rowconfigure(0, weight=1)
        self.env_text = tk.Text(env_box, height=6, wrap="none", background="#fafafa", relief="flat")
        self.env_text.grid(row=0, column=0, sticky="nsew")
        env_scroll = ttk.Scrollbar(env_box, orient="vertical", command=self.env_text.yview)
        env_scroll.grid(row=0, column=1, sticky="ns")
        self.env_text.configure(yscrollcommand=env_scroll.set)

        buttons = ttk.Frame(tab)
        buttons.grid(row=3, column=0, columnspan=2, sticky="ew", pady=(8, 0))
        ttk.Button(buttons, text="Save configuration", command=self._save_all).pack(side="left")
        ttk.Button(buttons, text="Reset regenerable caches…", command=self._reset_cache).pack(side="left", padx=6)
        ttk.Button(buttons, text="Open data directory", command=self._open_data_dir).pack(side="left")

    def _build_log_tab(self) -> None:
        tab = ttk.Frame(self.notebook, padding=12)
        self.notebook.add(tab, text="Log")
        tab.columnconfigure(0, weight=1)
        tab.rowconfigure(0, weight=1)
        self.log_text = scrolledtext.ScrolledText(tab, wrap="word", background="#101418",
                                                  foreground="#e6edf3", insertbackground="#e6edf3",
                                                  font=("TkFixedFont", 10))
        self.log_text.grid(row=0, column=0, sticky="nsew")
        self.log_text.configure(state="disabled")
        bar = ttk.Frame(tab)
        bar.grid(row=1, column=0, sticky="ew", pady=(6, 0))
        ttk.Button(bar, text="Clear pane", command=self._clear_log).pack(side="left")
        ttk.Label(bar, text="Child output is also kept under the profile logs directory.",
                  foreground="#666666").pack(side="left", padx=10)

    # -------------------------------------------------------------- loading
    def _load_into_ui(self) -> None:
        self.var_package.set(self.config.last_package)
        self.var_source_root.set(self.config.source_root)
        self.var_relinker.set(self.config.relinker_path)
        self.var_libpkg.set(self.config.libpkgstream_path)
        self.var_libpkg_sha.set(self.config.libpkgstream_sha256)
        self.var_unwrap.set(self.config.unwrap_helper)
        self.var_libraries.set(self.config.libraries_path)
        self.var_log_level.set(self.config.log_level)
        self.var_allow_untested.set(self.config.allow_untested)
        self.var_vulkan_query.set(self.config.vulkan_query)
        if self.config.last_profile:
            try:
                profile = self.store.load_profile(self.config.last_profile)
            except ConfigError as error:
                self._append_log(f"Profile warning: {error}")
                profile = None
            if profile is not None:
                self._load_profile_into_ui(profile)

    def _load_profile_into_ui(self, profile: Profile) -> None:
        self.profile = profile
        self.var_title.set(profile.title_id or "unknown")
        self.var_version.set(profile.content_version or "unknown")
        self.var_title_name.set(profile.title_name or profile.title_id or "unnamed")
        self.var_executable.set(profile.executable_path)
        self.var_metadata_source.set("stored profile")
        self._load_settings(profile.settings)
        advanced = validate_advanced(profile.advanced)
        self.var_launch_command.set(advanced.get("launch_command", "{app_elf}"))
        self.var_extra_args.set(advanced.get("extra_args", ""))
        self.var_relinker_args.set(advanced.get("relinker_extra_args", ""))
        self.var_log_level.set(advanced.get("log_level", "Normal"))
        self.var_to_intel.set(advanced.get("to_intel", "auto"))
        self.var_skip_modules.set(bool(advanced.get("skip_modules", False)))
        self.var_registry.set(bool(advanced.get("registry", False)))
        self.var_allow_untested.set(bool(advanced.get("allow_untested", False)))
        self.var_mapping_file.set(str(profile.settings.get("mapping_file", "") or ""))
        self._set_env_text(advanced.get("env", {}))
        prepared = profile.prepared.get("prepared_at") if profile.prepared else ""
        if prepared:
            self.var_loading.set(f"Loading: executable prepared {prepared}")
        else:
            self.var_loading.set("Loading: not prepared")

    def _set_env_text(self, env: dict[str, str]) -> None:
        self.env_text.delete("1.0", "end")
        for name, value in sorted(env.items()):
            self.env_text.insert("end", f"{name}={value}\n")

    # ------------------------------------------------------------- collection
    def _collect_settings(self) -> dict[str, Any]:
        values: dict[str, Any] = {}
        for key, variable in self.setting_vars.items():
            value = variable.get()
            values[key] = value
        values["preset"] = self.var_preset.get()
        values["mapping_file"] = self.var_mapping_file.get().strip()
        return validate_settings(values)

    def _collect_advanced(self) -> dict[str, Any]:
        env = parse_env_lines(self.env_text.get("1.0", "end")) if hasattr(self, "env_text") else {}
        advanced = {
            "launch_command": self.var_launch_command.get(),
            "extra_args": self.var_extra_args.get(),
            "relinker_extra_args": self.var_relinker_args.get(),
            "log_level": self.var_log_level.get(),
            "to_intel": self.var_to_intel.get(),
            "skip_modules": bool(self.var_skip_modules.get()),
            "registry": bool(self.var_registry.get()),
            "allow_untested": bool(self.var_allow_untested.get()),
            "env": env,
        }
        return validate_advanced(advanced)

    def _load_settings(self, settings: dict[str, Any]) -> None:
        settings = dict(DEFAULT_SETTINGS, **settings)
        for key, variable in self.setting_vars.items():
            if key not in settings:
                continue
            value = settings[key]
            if isinstance(variable, tk.BooleanVar):
                variable.set(bool(value))
            else:
                variable.set(str(value))
        self.var_preset.set(str(settings.get("preset", "Custom")))
        self.var_mapping_file.set(str(settings.get("mapping_file", "") or ""))

    def _save_all(self) -> None:
        try:
            self.config.source_root = self.var_source_root.get().strip()
            self.config.relinker_path = self.var_relinker.get().strip()
            self.config.libpkgstream_path = self.var_libpkg.get().strip()
            self.config.libpkgstream_sha256 = self.var_libpkg_sha.get().strip()
            self.config.unwrap_helper = self.var_unwrap.get().strip()
            self.config.libraries_path = self.var_libraries.get().strip()
            self.config.vulkan_query = bool(self.var_vulkan_query.get())
            self.config.allow_untested = bool(self.var_allow_untested.get())
            self.config.log_level = self.var_log_level.get()
            self.config.last_package = self.var_package.get().strip()
            self.config.display_width = self.root.winfo_screenwidth()
            self.config.display_height = self.root.winfo_screenheight()
            if self.profile:
                self.profile.settings = self._collect_settings()
                self.profile.advanced = self._collect_advanced()
                self.profile.executable_path = self.var_executable.get().strip()
                self.store.ensure_profile_dirs(self.profile.key)
                self.store.save_profile(self.profile)
                self.config.last_profile = self.profile.key
            self.store.save_app_config(self.config)
            self.var_status.set("Configuration saved")
        except (ValidationError, OSError, ConfigError) as error:
            messagebox.showerror("Cannot save configuration", str(error), parent=self.root)

    def _apply_preset(self) -> None:
        name = self.var_preset.get()
        if name == "Custom":
            self._load_settings(self._collect_settings() | {"preset": "Custom"})
            return
        if not self.presets:
            self.presets = derive_presets(self.hw, self._display_size())
        if name not in self.presets:
            messagebox.showerror("Preset", f"No derived values for {name}.", parent=self.root)
            return
        self._load_settings(self.presets[name])
        self.var_status.set(f"Applied {name} preset from detected hardware")

    def _display_size(self) -> tuple[int, int]:
        return self.root.winfo_screenwidth(), self.root.winfo_screenheight()

    def _executable_selected(self, _event: Any = None) -> None:
        if self.profile:
            self.profile.executable_path = self.var_executable.get()

    # ------------------------------------------------------------- inspection
    def _choose_package(self) -> None:
        path = filedialog.askopenfilename(
            parent=self.root, title="Choose an FPKG or app0.zar",
            filetypes=(("Game inputs", "*.pkg *.PKG *.fpkg *.zar *.ZAR"),
                       ("All files", "*")))
        if path:
            self.var_package.set(path)
            self._inspect_package()

    def _choose_folder(self) -> None:
        path = filedialog.askdirectory(parent=self.root, title="Choose an extracted game folder")
        if path:
            self.var_package.set(path)
            self._inspect_package()

    def _inspect_package(self) -> None:
        package = self.var_package.get().strip()
        input_path = Path(package).expanduser() if package else None
        if input_path is None or not input_path.exists():
            messagebox.showerror("Game input", "Choose an existing FPKG, app0.zar or game folder first.",
                                 parent=self.root)
            return
        kind = input_kind(input_path)
        effective_path = input_path
        self.var_status.set("Inspecting input…")
        self._append_log(f"Inspecting {kind} {effective_path}")
        source_root = self.var_source_root.get().strip()
        lib_setting = self.var_libpkg.get().strip()
        expected_sha = self.var_libpkg_sha.get().strip()
        display_size = self._display_size()
        current_hw = self.hw
        library_check = None
        if kind == "pkg":
            library_check = locate_libpkgstream(lib_setting, source_root, expected_sha256=expected_sha)
            if not library_check.ok:
                self.var_status.set("Package inspection blocked")
                self._append_log(library_check.message)
                messagebox.showerror("libpkgstream", library_check.message, parent=self.root)
                return
            if not library_check.matches_tested:
                self._append_log("libpkgstream note: " + library_check.message)

        def worker() -> None:
            try:
                lib = library_check.path if library_check is not None else ""
                ensure_dir(self.store.data_dir / "helpers")
                input_path = effective_path
                selected_kind = kind
                stream = open_input_stream(input_path, lib, source_root=source_root)
                stream.open()
                scan = discover_package(stream, str(input_path))
                if selected_kind == "folder" and not scan.selected:
                    archive = find_app0_zar(input_path)
                    if archive is not None:
                        self.events.put(("log", f"Using {archive.name} found in the selected folder"))
                        input_path = archive
                        selected_kind = "zar"
                        stream = open_input_stream(input_path, "", source_root=source_root)
                        stream.open()
                        scan = discover_package(stream, str(input_path))
                identity = identity_for_input(input_path, selected_kind)
                metadata = scan.to_metadata()
                key = make_profile_key(metadata.get("title_id", ""),
                                       metadata.get("content_version", ""),
                                       identity.get("fingerprint", ""))
                game_dir = str(input_path.resolve() if selected_kind == "folder" else input_path.resolve().parent)
                try:
                    profile = self.store.load_profile(key)
                except ConfigError:
                    profile = None
                if profile is None:
                    profile = self.store.create_profile(input_path, identity, metadata,
                                                        scan.selected, input_kind=selected_kind,
                                                        game_dir=game_dir)
                else:
                    previous_path = profile.package_path
                    previous_fingerprint = profile.fingerprint
                    profile.package_path = str(input_path.resolve())
                    profile.input_kind = selected_kind
                    profile.game_dir = game_dir
                    profile.package_size = identity["size"]
                    profile.package_mtime_ns = identity["mtime_ns"]
                    profile.fingerprint = identity["fingerprint"]
                    if (previous_path != profile.package_path
                            or (previous_fingerprint and previous_fingerprint != profile.fingerprint)):
                        profile.prepared = {}
                    profile.title_id = metadata.get("title_id", profile.title_id)
                    profile.content_version = metadata.get("content_version", profile.content_version)
                    profile.title_name = metadata.get("title_name", profile.title_name)
                    profile.candidates = metadata.get("candidates", [])
                    if not profile.executable_path:
                        profile.executable_path = scan.selected
                presets = derive_presets(current_hw, display_size)
                self.events.put(("inspect_done", scan, profile, presets))
            except Exception as error:
                self.events.put(("error", "Inspection failed", str(error)))

        threading.Thread(target=worker, daemon=True).start()

    def _inspect_done(self, scan: Any, profile: Profile, presets: dict[str, Any]) -> None:
        self.scan = scan
        self.presets = presets
        self.profile = profile
        self.var_package.set(profile.package_path)
        self.var_title.set(scan.title_id or "unknown")
        self.var_version.set(scan.content_version or "unknown")
        self.var_title_name.set(scan.title_name or scan.title_id or "unnamed")
        self.var_metadata_source.set(scan.metadata_source or "not found")
        candidates = [candidate.path for candidate in scan.candidates]
        self.exec_combo.configure(values=candidates)
        self.var_executable.set(profile.executable_path or scan.selected)
        if not profile.prepared:
            preset = default_preset_name(self.hw) if self.hw else "Medium"
            self.var_preset.set(preset)
            self._load_settings(presets.get(preset, DEFAULT_SETTINGS))
        else:
            self._load_profile_into_ui(profile)
        self.var_status.set("Package inspected")
        self._append_log(
            f"Inspected: title={scan.title_id or 'unknown'}, version={scan.content_version or 'unknown'}, "
            f"executable={scan.selected or 'not found'}, modules={len(scan.modules)}")
        for warning in scan.warnings:
            self._append_log(f"Warning: {warning}")
        try:
            self.config.last_package = str(Path(profile.package_path).resolve())
            self.config.last_profile = profile.key
            self.store.save_app_config(self.config)
        except OSError as error:
            self._append_log(f"Could not save the last package: {error}")

    # ------------------------------------------------------------- preparation
    def _prepare(self) -> None:
        if self.profile is None:
            messagebox.showerror("Prepare", "Inspect an FPKG first.", parent=self.root)
            return
        relinker = self.var_relinker.get().strip() or find_relinker(
            "", self.var_source_root.get().strip())
        if not relinker:
            messagebox.showerror(
                "Relinker not found",
                "Set the relinker path in Advanced settings. It is built with "
                "ANYPS5_RELINKER_ONLY=ON and is not bundled with the launcher.",
                parent=self.root)
            return
        helper = self.var_unwrap.get().strip() or find_unwrap_helper(
            "", self.var_source_root.get().strip(), str(Path(__file__).resolve().parents[1]))
        self.var_relinker.set(relinker)
        self.var_unwrap.set(helper)
        profile = self.profile
        package = profile.package_path
        kind = profile.input_kind or input_kind(Path(package))
        source_root = self.var_source_root.get().strip()
        libraries_setting = self.var_libraries.get().strip()
        expected_sha = self.var_libpkg_sha.get().strip()
        lib = ""
        if kind == "pkg":
            library_check = locate_libpkgstream(self.var_libpkg.get().strip(), source_root,
                                                expected_sha256=expected_sha)
            if not library_check.ok:
                messagebox.showerror("libpkgstream", library_check.message, parent=self.root)
                self._append_log(library_check.message)
                return
            lib = library_check.path
            if not library_check.matches_tested:
                self._append_log("libpkgstream note: " + library_check.message)
        scan = self.scan
        mode = self.var_to_intel.get()
        features = detect_features(source_root=source_root)
        self.cpu_features = features
        if not self._require_avx2():
            return
        if mode == "auto":
            to_intel = to_intel_requested(features)
            self._append_log(
                f"CPU: {features.describe()} -> --to-intel "
                f"{'on' if to_intel else 'off'}")
        else:
            to_intel = mode == "on"
        skip_modules = bool(self.var_skip_modules.get())
        registry = bool(self.var_registry.get())
        try:
            extra_args = parse_extra_relinker_args(self.var_relinker_args.get())
        except PrepareError as error:
            messagebox.showerror("Relinker arguments", str(error), parent=self.root)
            return
        output = self.store.run_dir(profile.key) / "app.elf"
        workdir = self.store.work_dir(profile.key)
        prepare_log_path = self.store.logs_dir(profile.key) / "prepare.log"
        ensure_dir(prepare_log_path.parent)
        try:
            prepare_log_path.write_text("", encoding="utf-8")
        except OSError:
            pass

        def log(line: str) -> None:
            try:
                with prepare_log_path.open("a", encoding="utf-8") as handle:
                    handle.write(line + "\n")
            except OSError:
                pass
            self.events.put(("log", line))

        def progress(value: float, text: str) -> None:
            self.events.put(("progress", value, text))

        def worker() -> None:
            try:
                if kind == "pkg" and not lib:
                    raise PkgStreamError(
                        "libpkgstream.so was not found. Set its path in Advanced settings.")
                stream = open_input_stream(package, lib, source_root=source_root)
                stream.open()
                if scan is None:
                    raise PrepareError("The input has not been inspected.")
                options = PrepareOptions(
                    relinker=relinker, output_elf=output, workdir=workdir,
                    helper=helper, to_intel=to_intel, skip_modules=skip_modules,
                    registry=registry, extra_relinker_args=extra_args)
                result = prepare_executable(
                    stream, scan, options, environment=os.environ.copy(),
                    log=log, progress=progress)
                run_dir = self.store.run_dir(profile.key)
                app0 = run_dir / "app0"
                app0_new = run_dir / "app0.new"
                app0_old = run_dir / "app0.old"
                for path in (app0_new, app0_old):
                    if path.exists() or path.is_symlink():
                        _remove_path(path)
                app0_new.mkdir(parents=True, exist_ok=True)
                staged = 0
                if kind == "folder":
                    staged = stage_app0_from_folder(profile.game_dir or package, app0_new)
                merged = merge_tree(workdir / "app0", app0_new)
                if kind != "folder":
                    staged = stage_sce_sys(stream, app0_new)
                if app0.exists() or app0.is_symlink():
                    app0.rename(app0_old)
                try:
                    app0_new.rename(app0)
                except OSError:
                    if app0_old.exists() or app0_old.is_symlink():
                        app0_old.rename(app0)
                    raise
                try:
                    if app0_old.exists() or app0_old.is_symlink():
                        _remove_path(app0_old)
                except OSError:
                    pass
                create_save_directories(run_dir)
                log(f"staged app0 files={staged}, relinker app0 files={merged}; "
                    "save directories ready")
                profile.prepared = {
                    "app_elf": result.app_elf,
                    "run_dir": str(run_dir),
                    "prepared_at": timestamp_slug(),
                    "modules": result.modules,
                    "relinker": relinker,
                    "to_intel": to_intel,
                    "input_kind": kind,
                }
                ensure_libraries(run_dir, libraries_setting, source_root)
                self.store.ensure_profile_dirs(profile.key)
                self.store.save_profile(profile)
                self.events.put(("prepare_done", result))
            except Exception as error:
                try:
                    pending = self.store.run_dir(profile.key) / "app0.new"
                    if pending.exists() or pending.is_symlink():
                        _remove_path(pending)
                except OSError:
                    pass
                profile.prepared = {}
                try:
                    self.store.save_profile(profile)
                except Exception:
                    pass
                self.events.put(("error", "Preparation failed", str(error)))
                self.events.put(("prepare_reset",))
            finally:
                pass

        self.prepare_button.configure(state="disabled")
        self.var_progress.set(0)
        self.var_progress_text.set("Starting preparation…")
        self.var_status.set("Preparing executable…")
        threading.Thread(target=worker, daemon=True).start()

    def _require_avx2(self) -> bool:
        features = self.cpu_features or detect_features(source_root=self.var_source_root.get().strip())
        self.cpu_features = features
        march = build_march()
        if features.avx2 or not avx2_required(march) or allow_no_avx2():
            return True
        messagebox.showerror(
            "CPU",
            f"This AnyKyty build targets {march or 'x86-64-v3'} and needs a CPU with AVX2.\n\n"
            f"Detected: {features.describe()}\n\n"
            "Set ANYKYTY_ALLOW_NO_AVX2=1 only if you know this build does not need AVX2.",
            parent=self.root)
        return False

    # ------------------------------------------------------------------ launch
    def _launch(self) -> None:
        if self.profile is None:
            messagebox.showerror("Launch", "Inspect and prepare an FPKG first.", parent=self.root)
            return
        if self.proc is not None:
            messagebox.showinfo("Launch", "A game process is already running.", parent=self.root)
            return
        if not self._require_avx2():
            return
        if self.hw and self.hw.classification == "Untested" and not self.var_allow_untested.get():
            messagebox.showerror(
                "Untested hardware",
                "The detected configuration is classified Untested. Review the hardware evidence "
                "on the Graphics tab. If you want to continue, enable 'Allow launch when hardware "
                "is Untested' in Advanced settings.",
                parent=self.root)
            return
        try:
            settings = self._collect_settings()
            advanced = self._collect_advanced()
            self.profile.settings = settings
            self.profile.advanced = advanced
            self.profile.executable_path = self.var_executable.get().strip()
            self.store.save_profile(self.profile)
            self.config.libpkgstream_path = self.var_libpkg.get().strip()
            self.config.libpkgstream_sha256 = self.var_libpkg_sha.get().strip()
            context = build_launch_context(self.profile, self.config, self.hw, settings)
        except (ValidationError, LaunchError, OSError, ConfigError) as error:
            messagebox.showerror("Cannot launch", str(error), parent=self.root)
            return
        try:
            ensure_dir(Path(context.log_path).parent)
            self.stop_requested = False
            self.proc = subprocess.Popen(
                context.command, cwd=context.cwd, env=context.env, text=True,
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, errors="replace", bufsize=1)
        except OSError as error:
            self.proc = None
            messagebox.showerror("Cannot launch", f"Could not start the game process: {error}",
                                 parent=self.root)
            return
        self.stop_button.configure(state="normal")
        self.launch_button.configure(state="disabled")
        self.run_progress.start(12)
        self.var_loading.set("Loading: game process started; waiting for the report")
        self.var_shader.set("Shader compilation: during launch (watch the log)")
        self.var_status.set("Game running")
        self._append_log("Launch command: " + " ".join(context.command))
        for warning in context.warnings:
            self._append_log("libpkgstream note: " + warning)
        self.last_log_path = context.log_path
        self._append_log(f"Working directory: {context.cwd}")
        if context.input_kind == "pkg":
            self._append_log("The package is streamed via ANYPS5_PKG; no full extraction was performed.")
        elif context.input_kind == "zar":
            self._append_log("The archive is opened in place via ANYPS5_APP0_ZAR; only sce_sys was staged.")
        else:
            self._append_log("The extracted folder's app0 tree was staged in the run directory.")

        def reader() -> None:
            assert self.proc is not None and self.proc.stdout is not None
            try:
                with Path(context.log_path).open("a", encoding="utf-8", errors="replace") as file:
                    for line in self.proc.stdout:
                        file.write(line)
                        file.flush()
                        self.events.put(("log", line.rstrip("\r\n")))
            except Exception as error:
                self.events.put(("log", f"Log reader stopped: {error}"))
            code = self.proc.wait() if self.proc is not None else -1
            self.events.put(("process_exit", code))

        threading.Thread(target=reader, daemon=True).start()
        self.root.after(1500, self._live_fps_tick)

    def _stop(self) -> None:
        if self.proc is None or self.proc.poll() is not None:
            return
        self.stop_requested = True
        self.var_status.set("Stopping game…")
        try:
            self.proc.terminate()
        except OSError:
            pass
        root = self.root
        proc = self.proc
        def force() -> None:
            if self.proc is proc and self.proc.poll() is None:
                try:
                    self.proc.kill()
                except OSError:
                    pass
        root.after(5000, force)

    def _live_fps_tick(self) -> None:
        if self.proc is None:
            return
        try:
            bundle = collect_fps(self.profile, self.config, "\n".join(self.log_buffer[-2000:]))
            self._show_fps(bundle)
        except Exception:
            pass
        self.root.after(2500, self._live_fps_tick)

    def _show_fps(self, bundle: Any) -> None:
        rendered = bundle.rendered
        presentation = bundle.presentation
        if rendered.rendered_fps is not None:
            self.var_rendered.set(
                f"Rendered FPS: {fps_text(rendered.rendered_fps)} "
                f"({rendered.frames} flips, {Path(rendered.source).name if rendered.source else 'frame profile'})")
        else:
            self.var_rendered.set("Rendered FPS: not available (no completed frame-profile flips yet)")
        if presentation.presentation_fps is not None:
            self.var_presentation.set(
                f"Presentation FPS: {fps_text(presentation.presentation_fps)} "
                f"({presentation.presentation_source or 'run report'})")
        else:
            self.var_presentation.set("Presentation FPS: not available (report is written at exit)")
        if presentation.shaders_compiled is not None:
            self.var_shader.set(
                f"Shader compilation: {presentation.shaders_compiled} compiled, "
                f"{presentation.shaders_failed or 0} failed")
        elif bundle.log.shader_activity:
            self.var_shader.set(f"Shader compilation activity: {bundle.log.shader_activity} log events")
        if presentation.stage:
            self.var_loading.set(f"Loading stage: {presentation.stage}")
        elif bundle.log.loading_events:
            self.var_loading.set(f"Loading: {bundle.log.loading_events} related log events")

    # ------------------------------------------------------------------- misc
    def _detect_hardware_async(self) -> None:
        self.var_status.set("Detecting hardware…")
        query = bool(self.var_vulkan_query.get())
        display_size = self._display_size()

        def worker() -> None:
            try:
                hw = detect_hardware(query_vulkan=query, display_size=display_size,
                                     env=os.environ)
                self.events.put(("hardware_done", hw))
            except Exception as error:
                self.events.put(("error", "Hardware detection failed", str(error)))

        threading.Thread(target=worker, daemon=True).start()

    def _hardware_done(self, hw: HardwareInfo) -> None:
        self.hw = hw
        self.var_classification.set(f"Hardware: {hw.classification}")
        text = "\n".join(hardware_lines(hw))
        self.hw_text.configure(state="normal")
        self.hw_text.delete("1.0", "end")
        self.hw_text.insert("1.0", text)
        self.hw_text.configure(state="disabled")
        self.presets = derive_presets(hw, self._display_size())
        if self.profile is None or not self.profile.prepared:
            preset = default_preset_name(hw)
            if self.profile is None:
                self.var_preset.set(preset)
                self._load_settings(self.presets.get(preset, DEFAULT_SETTINGS))
        self.var_status.set("Hardware detected")
        self._append_log(f"Hardware classification: {hw.classification}")
        for line in hw.basis:
            self._append_log(f"  - {line}")

    def _choose_mapping(self) -> None:
        path = filedialog.askopenfilename(parent=self.root, title="Choose an input mapping",
                                          filetypes=(("INI files", "*.ini"), ("All files", "*")))
        if path:
            self.var_mapping_file.set(path)

    def _browse_dir(self, variable: tk.StringVar) -> None:
        path = filedialog.askdirectory(parent=self.root)
        if path:
            variable.set(path)

    def _browse_file(self, variable: tk.StringVar) -> None:
        path = filedialog.askopenfilename(parent=self.root, title="Choose a file",
                                          filetypes=(("All files", "*"),))
        if path:
            variable.set(path)

    def _check_library(self) -> None:
        expected = self.var_libpkg_sha.get().strip()
        check = locate_libpkgstream(self.var_libpkg.get().strip(),
                                    self.var_source_root.get().strip(),
                                    expected_sha256=expected)
        if not check.ok:
            messagebox.showerror("libpkgstream", check.message, parent=self.root)
            return
        if check.matches_tested:
            messagebox.showinfo(
                "libpkgstream verified",
                f"{check.path}\n\nSHA-256: {check.sha256}\n\n{check.message}",
                parent=self.root)
        else:
            messagebox.showwarning(
                "libpkgstream verified with a different hash",
                f"{check.path}\n\nSHA-256: {check.sha256}\n\n{check.message}",
                parent=self.root)

    def _reset_cache(self) -> None:
        if self.profile is None:
            messagebox.showinfo("Cache reset", "No game profile is open.", parent=self.root)
            return
        rows = cache_summary(self.profile)
        detail = "\n".join(
            f"{row['path']} ({human_size(row['bytes'])}, {row['files']} files)" for row in rows
        ) or "No prepared run directory."
        if not messagebox.askyesno(
                "Reset regenerable caches?",
                "This removes only launcher-known, regenerable shader/pipeline caches:\n\n"
                f"{detail}\n\nThe executable, saves, reports and user files are kept.",
                parent=self.root):
            return
        try:
            messages = reset_cache(self.profile, True)
            self._append_log("Cache reset: " + "; ".join(messages))
            self.var_status.set("Regenerable caches reset")
        except CacheResetError as error:
            messagebox.showerror("Cache reset", str(error), parent=self.root)

    def _open_data_dir(self) -> None:
        path = str(self.store.data_dir)
        try:
            if os.name == "nt":
                os.startfile(path)  # type: ignore[attr-defined]
            else:
                subprocess.Popen(["xdg-open", path], stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL)
        except OSError as error:
            messagebox.showerror("Open data directory", str(error), parent=self.root)

    def _clear_log(self) -> None:
        self.log_text.configure(state="normal")
        self.log_text.delete("1.0", "end")
        self.log_text.configure(state="disabled")
        self.log_buffer.clear()

    def _append_log(self, text: str) -> None:
        if not text:
            return
        lowered = text.casefold()
        if "cache" in lowered and any(word in lowered for word in
                                      ("stale", "stamp", "invalid", "outdated", "mismatch")):
            hint = ("Hint: the shader/pipeline cache appears stale for this build. "
                    "Advanced / Debug > Reset regenerable caches… removes only the "
                    "launcher-known caches after confirmation.")
            if hint not in self.log_buffer:
                self.log_buffer.append(hint)
                self.log_text.configure(state="normal")
                self.log_text.insert("end", hint + "\n")
                self.log_text.configure(state="disabled")
        self.log_buffer.append(text)
        if len(self.log_buffer) > 4000:
            del self.log_buffer[:1000]
        self.log_text.configure(state="normal")
        self.log_text.insert("end", text + "\n")
        self.log_text.see("end")
        self.log_text.configure(state="disabled")

    # ------------------------------------------------------------------- poll
    def _poll(self) -> None:
        while True:
            try:
                event = self.events.get_nowait()
            except queue.Empty:
                break
            kind = event[0]
            if kind == "log":
                self._append_log(str(event[1]))
            elif kind == "progress":
                self.var_progress.set(float(event[1]))
                self.var_progress_text.set(str(event[2]))
            elif kind == "inspect_done":
                self._inspect_done(event[1], event[2], event[3])
            elif kind == "prepare_done":
                result = event[1]
                self.prepare_button.configure(state="normal")
                self.var_progress.set(100)
                self.var_progress_text.set("Executable ready")
                self.var_loading.set("Loading: executable prepared; ready to launch")
                self.var_status.set("Preparation finished")
                self._append_log(f"Prepared executable: {result.app_elf}")
            elif kind == "prepare_reset":
                self.prepare_button.configure(state="normal")
                self.var_progress_text.set("Preparation failed")
                self.var_status.set("Preparation failed")
            elif kind == "hardware_done":
                self._hardware_done(event[1])
            elif kind == "process_exit":
                self._process_exit(int(event[1]))
            elif kind == "error":
                self._append_log(f"{event[1]}: {event[2]}")
                messagebox.showerror(str(event[1]), str(event[2]), parent=self.root)
        if not self._closing:
            self.root.after(120, self._poll)

    def _process_exit(self, code: int) -> None:
        self.proc = None
        try:
            self.run_progress.stop()
        except Exception:
            pass
        self.stop_button.configure(state="disabled")
        self.launch_button.configure(state="normal")
        if self.stop_requested:
            self.var_status.set("Game stopped")
            self.var_loading.set("Loading: stopped by the user")
        else:
            self.var_status.set(f"Game exited with code {code}")
            self.var_loading.set(f"Loading: process exited ({code})")
        if code != 0 and self.profile and not self.stop_requested:
            try:
                features = self.cpu_features or detect_features(
                    source_root=self.var_source_root.get().strip())
                to_intel = bool(self.profile.prepared.get("to_intel", False))
                run_log = Path(self.last_log_path) if self.last_log_path else self.store.logs_dir(self.profile.key) / "run.log"
                prepare_log = self.store.logs_dir(self.profile.key) / "prepare.log"
                summary = write_summary(
                    self.store.run_dir(self.profile.key), code, to_intel, features,
                    run_log=run_log, console_log=run_log, prepare_log=prepare_log,
                    build_info=Path(__file__).resolve().parents[2] / "build-info.json",
                    source_root=self.var_source_root.get().strip(),
                )
                self._append_log("Error report: " + str(summary.path))
                self._append_log(summary.message)
                messagebox.showerror("AnyKyty", summary.message, parent=self.root)
            except Exception as error:
                self._append_log(f"Error report failed: {error}")
        if self.profile:
            try:
                bundle = collect_fps(self.profile, self.config, "\n".join(self.log_buffer))
                self._show_fps(bundle)
                self._append_log(bundle.line())
                if bundle.presentation.errors:
                    self._append_log("Report parser: " + "; ".join(bundle.presentation.errors))
                if bundle.rendered.errors:
                    self._append_log("Frame profile parser: " + "; ".join(bundle.rendered.errors))
            except Exception as error:
                self._append_log(f"FPS collection failed: {error}")

    def _on_close(self) -> None:
        if self.proc is not None:
            if not messagebox.askyesno("Quit", "The game is still running. Stop it and quit?",
                                       parent=self.root):
                return
            if self.proc.poll() is None:
                self.stop_requested = True
                try:
                    self.proc.terminate()
                except OSError:
                    pass
        self._closing = True
        try:
            self._save_all()
        except Exception:
            pass
        self.root.destroy()


def run(argv: list[str] | None = None) -> int:
    del argv
    try:
        root = tk.Tk()
    except tk.TclError as error:
        print(f"Cannot open a graphical display: {error}", file=sys.stderr)
        return 2
    try:
        store = ConfigStore()
    except Exception as error:
        messagebox.showerror(APP_NAME, f"Cannot open the user data directory: {error}")
        root.destroy()
        return 2
    try:
        config = store.load_app_config()
    except ConfigError as error:
        # Keep the damaged file: the user can repair it or move it aside.
        messagebox.showwarning(APP_NAME, f"Using defaults because the configuration could not be read:\n{error}")
        config = AppConfig(data_dir=str(store.data_dir))
    try:
        LauncherApp(root, store, config)
    except Exception:
        messagebox.showerror(APP_NAME, traceback.format_exc())
        root.destroy()
        return 2
    root.mainloop()
    return 0
