"""Validation for persisted configuration and launch overrides."""

from __future__ import annotations

import re
from typing import Any

from .presets import PRESET_NAMES

ENV_NAME = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
LOG_LEVELS = ("Normal", "Debug", "Quiet")
UPSCALERS = ("off", "fsr", "cmaa2", "rcas")
NATIVE_RT = ("auto", "0", "1")
KNOWN_PLACEHOLDERS = {
    "app_elf", "pkg", "profile", "run_dir", "libpkgstream", "libs",
}


class ValidationError(ValueError):
    """A value cannot be used as configured."""


def validate_env_name(name: str) -> str:
    if not isinstance(name, str) or not ENV_NAME.match(name):
        raise ValidationError(f"invalid environment variable name: {name!r}")
    return name


def validate_env_value(value: str) -> str:
    if not isinstance(value, str):
        raise ValidationError("environment variable values must be text")
    if "\x00" in value or "\n" in value or "\r" in value:
        raise ValidationError("environment variable values cannot contain NUL or a line break")
    return value


def parse_env_lines(text: str) -> dict[str, str]:
    result: dict[str, str] = {}
    for number, raw in enumerate((text or "").splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            raise ValidationError(f"line {number}: expected KEY=VALUE")
        name, value = line.split("=", 1)
        name = name.strip()
        validate_env_name(name)
        result[name] = validate_env_value(value)
    return result


def validate_resolution(width: Any, height: Any) -> tuple[int, int]:
    try:
        w = int(width)
        h = int(height)
    except (TypeError, ValueError) as error:
        raise ValidationError("output resolution must be two whole numbers") from error
    if not (320 <= w <= 7680 and 180 <= h <= 4320):
        raise ValidationError("output resolution must be between 320x180 and 7680x4320")
    if w % 2 or h % 2:
        raise ValidationError("output resolution width and height must be even")
    return w, h


def validate_settings(settings: dict[str, Any]) -> dict[str, Any]:
    if not isinstance(settings, dict):
        raise ValidationError("graphics settings must be an object")
    result = dict(settings)
    preset = str(result.get("preset", "Custom"))
    if preset not in PRESET_NAMES:
        raise ValidationError(f"unknown graphics preset: {preset}")
    result["preset"] = preset

    try:
        scale = float(result.get("resolution_scale", 1.0))
    except (TypeError, ValueError) as error:
        raise ValidationError("resolution scale must be a number") from error
    if not 0.25 <= scale <= 1.0:
        raise ValidationError("resolution scale must be between 0.25 and 1.0")
    result["resolution_scale"] = scale

    result["output_width"], result["output_height"] = validate_resolution(
        result.get("output_width", 1920), result.get("output_height", 1080))

    upscale = str(result.get("upscale", "off"))
    if upscale not in UPSCALERS:
        raise ValidationError(f"unknown upscaler: {upscale}")
    result["upscale"] = upscale
    try:
        sharpness = float(result.get("fsr_sharpness", 0.2))
    except (TypeError, ValueError) as error:
        raise ValidationError("FSR sharpness must be a number") from error
    if not 0.0 <= sharpness <= 2.0:
        raise ValidationError("FSR sharpness must be between 0 and 2")
    result["fsr_sharpness"] = sharpness

    try:
        async_pipelines = int(result.get("async_pipelines", 1))
    except (TypeError, ValueError) as error:
        raise ValidationError("async pipeline mode must be 0, 1 or 2") from error
    if async_pipelines not in (0, 1, 2):
        raise ValidationError("async pipeline mode must be 0, 1 or 2")
    result["async_pipelines"] = async_pipelines

    result["shader_cache"] = bool(result.get("shader_cache", True))

    try:
        workers = int(result.get("compile_workers", 4))
    except (TypeError, ValueError) as error:
        raise ValidationError("compile workers must be a whole number") from error
    if not 1 <= workers <= 16:
        raise ValidationError("compile workers must be between 1 and 16")
    result["compile_workers"] = workers

    try:
        budget = int(result.get("memory_budget_mb", 0))
    except (TypeError, ValueError) as error:
        raise ValidationError("memory budget must be a whole number of MiB") from error
    if budget != 0 and not 256 <= budget <= 65536:
        raise ValidationError("memory budget must be 0 (automatic) or between 256 and 65536 MiB")
    result["memory_budget_mb"] = budget

    result["pipeline_libraries"] = bool(result.get("pipeline_libraries", False))
    result["table_descriptor_writes"] = bool(result.get("table_descriptor_writes", True))
    native_rt = str(result.get("native_rt", "auto"))
    if native_rt not in NATIVE_RT:
        raise ValidationError("native ray tracing mode must be auto, 0 or 1")
    result["native_rt"] = native_rt
    result["polaris_workaround"] = bool(result.get("polaris_workaround", False))

    for key in ("left_deadzone", "right_deadzone"):
        try:
            value = int(result.get(key, 0))
        except (TypeError, ValueError) as error:
            raise ValidationError(f"{key} must be a whole number") from error
        if not 0 <= value <= 90:
            raise ValidationError(f"{key} must be between 0 and 90")
        result[key] = value

    try:
        sensitivity = float(result.get("mouse_sensitivity", 1.0))
    except (TypeError, ValueError) as error:
        raise ValidationError("mouse sensitivity must be a number") from error
    if not 0.05 <= sensitivity <= 10.0:
        raise ValidationError("mouse sensitivity must be between 0.05 and 10")
    result["mouse_sensitivity"] = sensitivity

    result["swap_confirm_cancel"] = bool(result.get("swap_confirm_cancel", False))
    mapping = str(result.get("mapping_file", "") or "")
    result["mapping_file"] = mapping
    return result


def validate_advanced(advanced: dict[str, Any]) -> dict[str, Any]:
    if not isinstance(advanced, dict):
        raise ValidationError("advanced settings must be an object")
    result = dict(advanced)
    command = str(result.get("launch_command", "{app_elf}") or "{app_elf}")
    for placeholder in re.findall(r"\{([A-Za-z_][A-Za-z0-9_]*)\}", command):
        if placeholder not in KNOWN_PLACEHOLDERS:
            raise ValidationError(f"unknown launch command placeholder: {{{placeholder}}}")
    result["launch_command"] = command
    result["extra_args"] = str(result.get("extra_args", "") or "")
    result["relinker_extra_args"] = str(result.get("relinker_extra_args", "") or "")
    level = str(result.get("log_level", "Normal"))
    if level not in LOG_LEVELS:
        raise ValidationError(f"log level must be one of {', '.join(LOG_LEVELS)}")
    result["log_level"] = level
    result["to_intel"] = str(result.get("to_intel", "auto"))
    if result["to_intel"] not in ("auto", "off", "on"):
        raise ValidationError("to_intel must be auto, off or on")
    result["skip_modules"] = bool(result.get("skip_modules", False))
    result["registry"] = bool(result.get("registry", False))
    result["allow_untested"] = bool(result.get("allow_untested", False))
    overrides = result.get("env", {})
    if not isinstance(overrides, dict):
        raise ValidationError("environment overrides must be an object")
    clean: dict[str, str] = {}
    for name, value in overrides.items():
        clean[validate_env_name(str(name))] = validate_env_value(str(value))
    result["env"] = clean
    return result


def validate_profile(profile: dict[str, Any]) -> dict[str, Any]:
    result = dict(profile)
    key = str(result.get("key", ""))
    if not re.match(r"^[A-Za-z0-9._-]{1,120}$", key) or ".." in key:
        raise ValidationError("profile key is not a safe directory name")
    for field_name in ("package_path", "title_id", "content_version", "title_name",
                       "executable_path"):
        result[field_name] = str(result.get(field_name, "") or "")
    if not result["package_path"]:
        raise ValidationError("profile has no package path")
    result["settings"] = validate_settings(result.get("settings", {}))
    result["advanced"] = validate_advanced(result.get("advanced", {}))
    return result
