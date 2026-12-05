"""Graphics presets and the adaptive choices they make.

The presets are derived from the detected GPU, its reported capabilities and
the amount of system memory.  No model-specific values or local test-machine
values are defaults.
"""

from __future__ import annotations

from typing import Any

from .hardware import HardwareInfo

PRESET_NAMES = ("Potato", "Low", "Medium", "High", "Custom")

# Relative shares of the usable graphics-memory budget for the lower presets.
# High and Custom use the runtime's automatic limit (0), so the launcher does
# not impose a second, tighter cap on a fast card.  These are policy values,
# not measurements of a particular card.
_BUDGET_SHARE = {
    "Potato": 0.22,
    "Low": 0.34,
    "Medium": 0.48,
}
_SCALE = {
    "Potato": 0.50,
    "Low": 0.67,
    "Medium": 0.83,
    "High": 1.00,
}

DEFAULT_SETTINGS: dict[str, Any] = {
    "preset": "Medium",
    "resolution_scale": 0.83,
    "output_width": 1600,
    "output_height": 900,
    "upscale": "fsr",
    "fsr_sharpness": 0.2,
    "async_pipelines": 1,
    "shader_cache": True,
    "compile_workers": 4,
    "memory_budget_mb": 0,
    "pipeline_libraries": False,
    "table_descriptor_writes": True,
    "native_rt": "auto",
    "polaris_workaround": False,
    "left_deadzone": 0,
    "right_deadzone": 0,
    "mouse_sensitivity": 1.0,
    "swap_confirm_cancel": False,
    "mapping_file": "",
}


def _even(value: int) -> int:
    value = max(2, int(value))
    return value - (value % 2)


def _base_resolution(hw: HardwareInfo | None, display: tuple[int, int] | None) -> tuple[int, int]:
    if display and display[0] > 0 and display[1] > 0:
        return int(display[0]), int(display[1])
    if hw is not None and hw.display_width > 0 and hw.display_height > 0:
        return hw.display_width, hw.display_height
    # A generic desktop assumption, not a hardware claim.
    return 1920, 1080


def _selected_gpu(hw: HardwareInfo | None):
    if hw is None or not hw.gpus:
        return None
    return hw.gpus[hw.selected_index]


def _budget_mb(hw: HardwareInfo | None, share: float) -> int:
    """Derive an allocator budget from VRAM, system RAM and the GPU kind.

    The formula leaves room for the desktop and for allocations the driver
    makes outside the reported budget.  Values are rounded to 128 MiB so the
    result is stable across small detection differences.
    """
    gpu = _selected_gpu(hw)
    ram = int(hw.ram_mb) if hw is not None and hw.ram_mb else 8192
    vram = int(gpu.vram_mb) if gpu is not None and gpu.vram_mb else 0
    integrated = bool(gpu and gpu.is_integrated)

    if vram <= 0:
        # Unknown VRAM: a conservative share of system memory, marked as such
        # by the hardware panel.
        usable = ram * 0.55
        reserve = 2048
    elif integrated:
        usable = min(float(vram), ram * 0.60)
        reserve = 1536
    else:
        usable = float(vram)
        reserve = 1536 if vram <= 4096 else 2048

    budget = usable * share
    budget = min(budget, usable - reserve)
    budget = min(budget, ram - 3072)
    budget = max(512, budget)
    budget = min(budget, 32768)
    return int(budget // 128) * 128


def _workers(hw: HardwareInfo | None, preset: str) -> int:
    cores = max(1, int(hw.cpu_cores) if hw is not None and hw.cpu_cores else 4)
    half = max(1, cores // 2)
    if preset == "Potato":
        return max(1, min(2, half))
    if preset == "Low":
        return max(1, min(4, half))
    if preset == "Medium":
        return max(2, min(8, half))
    return max(4, min(16, half))


def _extensions(hw: HardwareInfo | None) -> set[str]:
    gpu = _selected_gpu(hw)
    return set(gpu.extensions) if gpu is not None else set()


def _features(hw: HardwareInfo | None) -> dict[str, Any]:
    gpu = _selected_gpu(hw)
    return dict(gpu.features) if gpu is not None else {}


def _driver_text(hw: HardwareInfo | None) -> str:
    gpu = _selected_gpu(hw)
    if gpu is None:
        return ""
    return (gpu.driver_name or gpu.driver or gpu.vulkan_driver or "").casefold()


def _is_radv(hw: HardwareInfo | None) -> bool:
    return "radv" in _driver_text(hw)


def _has_extension(hw: HardwareInfo | None, name: str) -> bool:
    return name in _extensions(hw)


def _default_upscale(preset: str, base: tuple[int, int], output: tuple[int, int]) -> str:
    if preset in ("Potato", "Low", "Medium"):
        return "fsr"
    return "off"


def derive_presets(hw: HardwareInfo | None,
                   display: tuple[int, int] | None = None) -> dict[str, dict[str, Any]]:
    """Return a fresh mapping of preset name to settings for this hardware."""
    width, height = _base_resolution(hw, display)
    result: dict[str, dict[str, Any]] = {}
    gpu = _selected_gpu(hw)
    radv = _is_radv(hw)
    has_pipeline_libraries = _has_extension(hw, "VK_EXT_graphics_pipeline_library")
    has_ray_query = _has_extension(hw, "VK_KHR_ray_query")
    has_accel = _has_extension(hw, "VK_KHR_acceleration_structure")
    polaris = bool(gpu and gpu.is_polaris and radv)

    for preset in ("Potato", "Low", "Medium", "High"):
        scale = _SCALE[preset]
        out_w = _even(max(640, min(3840, round(width * scale))))
        out_h = _even(max(360, min(2160, round(height * scale))))
        settings = dict(DEFAULT_SETTINGS)
        settings.update({
            "preset": preset,
            "resolution_scale": scale,
            "output_width": out_w,
            "output_height": out_h,
            "upscale": _default_upscale(preset, (width, height), (out_w, out_h)),
            "async_pipelines": {"Potato": 0, "Low": 1, "Medium": 1, "High": 2}[preset],
            "compile_workers": _workers(hw, preset),
            "memory_budget_mb": 0 if preset == "High" else _budget_mb(hw, _BUDGET_SHARE[preset]),
            "pipeline_libraries": bool(has_pipeline_libraries and not radv and preset in ("Medium", "High")),
            "table_descriptor_writes": radv,
            "native_rt": "auto" if (has_ray_query and has_accel and preset in ("Medium", "High")) else "0",
            "polaris_workaround": polaris,
            "shader_cache": True,
        })
        result[preset] = settings

    custom = dict(DEFAULT_SETTINGS)
    custom["preset"] = "Custom"
    result["Custom"] = custom
    return result


def default_preset_name(hw: HardwareInfo | None) -> str:
    """Pick a conservative starting preset from detected capabilities."""
    if hw is None or not hw.gpus:
        return "Potato"
    gpu = _selected_gpu(hw)
    if hw.classification == "Untested":
        return "Low"
    if hw.classification == "Experimental":
        return "Low" if (gpu is None or (gpu.vram_mb or 0) < 4096) else "Medium"
    vram = int(gpu.vram_mb) if gpu is not None and gpu.vram_mb else 0
    ram = int(hw.ram_mb) if hw.ram_mb else 0
    if vram >= 8192 and ram >= 16384:
        return "High"
    if vram >= 4096 or (gpu is not None and gpu.is_integrated and ram >= 12288):
        return "Medium"
    return "Low"


def settings_env(settings: dict[str, Any]) -> dict[str, str]:
    """Translate a settings mapping into the runtime's documented variables."""
    env: dict[str, str] = {}
    try:
        width = int(settings.get("output_width", 0))
        height = int(settings.get("output_height", 0))
    except (TypeError, ValueError):
        width = height = 0
    if width > 0 and height > 0:
        env["APS5_OUTPUT_RESOLUTION"] = f"{width}x{height}"
    upscale = str(settings.get("upscale", "off"))
    if upscale in ("fsr", "cmaa2", "rcas"):
        env["ANYPS5_UPSCALE"] = upscale
        if upscale == "fsr":
            env["ANYPS5_FSR_SHARPNESS"] = f"{float(settings.get('fsr_sharpness', 0.2)):.2f}"
    env["KYTY_ASYNC_PIPELINES"] = str(int(settings.get("async_pipelines", 1)))
    env["KYTY_SHADER_CACHE"] = "1" if settings.get("shader_cache", True) else "0"
    env["KYTY_COMPILE_WORKERS"] = str(int(settings.get("compile_workers", 4)))
    budget = int(settings.get("memory_budget_mb", 0))
    if budget > 0:
        env["KYTY_MEMORY_BUDGET_MB"] = str(budget)
    env["KYTY_PIPELINE_LIBRARIES"] = "1" if settings.get("pipeline_libraries", False) else "0"
    env["KYTY_TABLE_DESCRIPTOR_WRITES"] = "1" if settings.get("table_descriptor_writes", True) else "0"
    native_rt = str(settings.get("native_rt", "auto"))
    if native_rt in ("0", "1"):
        env["KYTY_NATIVE_RT"] = native_rt
    if settings.get("polaris_workaround", False):
        # Conditional workaround: only the preset for a detected Polaris/RADV
        # device enables it.  It is never a global default.
        env["KYTY_DEVICE_MEMORY_REPORT"] = "0"
    return env


def preset_summary(settings: dict[str, Any]) -> str:
    return (
        f"{settings.get('preset', 'Custom')}: "
        f"{settings.get('output_width')}x{settings.get('output_height')}, "
        f"scale {float(settings.get('resolution_scale', 1.0)):.2f}, "
        f"async {settings.get('async_pipelines')}, "
        f"budget {settings.get('memory_budget_mb') or 'automatic'} MiB"
    )
