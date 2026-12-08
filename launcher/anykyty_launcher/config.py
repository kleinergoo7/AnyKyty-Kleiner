"""Application configuration and per-game profile persistence.

Profiles are stored in a user data directory that defaults to the XDG data
location on Linux.  Every profile is keyed by metadata plus a content
fingerprint of the selected package, so two different games can never share
one directory even when a title id is missing or reused.
"""

from __future__ import annotations

import os
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from .presets import DEFAULT_SETTINGS
from .util import (ensure_dir, file_identity, now_iso, read_json, safe_component,
                   atomic_write_json)
from .validation import (ValidationError, validate_advanced, validate_profile,
                         validate_settings)

APP_NAME = "AnyKytyLauncher"
VERSION = "0.3.0"
PROFILE_VERSION = 1


class ConfigError(RuntimeError):
    """A configuration file exists but cannot be used."""


def default_data_dir(env: dict[str, str] | None = None) -> Path:
    environment = os.environ if env is None else env
    configured = (environment.get("ANYKYTY_LAUNCHER_DATA") or "").strip()
    if configured:
        return Path(configured).expanduser()
    xdg = (environment.get("XDG_DATA_HOME") or "").strip()
    if xdg and os.path.isabs(xdg):
        return Path(xdg) / APP_NAME
    home = environment.get("HOME") or str(Path.home())
    return Path(home) / ".local" / "share" / APP_NAME


def default_advanced() -> dict[str, Any]:
    return {
        "launch_command": "{app_elf}",
        "extra_args": "",
        "relinker_extra_args": "",
        "log_level": "Normal",
        "to_intel": "auto",
        "skip_modules": False,
        "registry": False,
        "allow_untested": False,
        "env": {},
    }


def default_profile_settings() -> dict[str, Any]:
    return dict(DEFAULT_SETTINGS)


@dataclass
class AppConfig:
    data_dir: str = ""
    source_root: str = ""
    relinker_path: str = ""
    libpkgstream_path: str = ""
    libpkgstream_sha256: str = ""
    unwrap_helper: str = ""
    libraries_path: str = ""
    vulkan_query: bool = True
    allow_untested: bool = False
    log_level: str = "Normal"
    last_package: str = ""
    last_profile: str = ""
    display_width: int = 0
    display_height: int = 0
    version: int = 1

    @classmethod
    def from_dict(cls, data: dict[str, Any], data_dir: str = "") -> "AppConfig":
        data = data if isinstance(data, dict) else {}
        value = cls()
        value.data_dir = str(data.get("data_dir", "") or data_dir)
        for name in ("source_root", "relinker_path", "libpkgstream_path",
                     "libpkgstream_sha256", "unwrap_helper",
                     "libraries_path", "last_package", "last_profile"):
            setattr(value, name, str(data.get(name, "") or ""))
        value.vulkan_query = bool(data.get("vulkan_query", True))
        value.allow_untested = bool(data.get("allow_untested", False))
        value.log_level = str(data.get("log_level", "Normal") or "Normal")
        if value.log_level not in ("Normal", "Debug", "Quiet"):
            value.log_level = "Normal"
        for name in ("display_width", "display_height"):
            try:
                setattr(value, name, int(data.get(name, 0) or 0))
            except (TypeError, ValueError):
                setattr(value, name, 0)
        try:
            value.version = int(data.get("version", 1) or 1)
        except (TypeError, ValueError):
            value.version = 1
        return value

    def to_dict(self) -> dict[str, Any]:
        return {
            "version": self.version,
            "data_dir": self.data_dir,
            "source_root": self.source_root,
            "relinker_path": self.relinker_path,
            "libpkgstream_path": self.libpkgstream_path,
            "libpkgstream_sha256": self.libpkgstream_sha256,
            "unwrap_helper": self.unwrap_helper,
            "libraries_path": self.libraries_path,
            "vulkan_query": self.vulkan_query,
            "allow_untested": self.allow_untested,
            "log_level": self.log_level,
            "last_package": self.last_package,
            "last_profile": self.last_profile,
            "display_width": self.display_width,
            "display_height": self.display_height,
        }


@dataclass
class Profile:
    key: str
    package_path: str
    input_kind: str = "pkg"
    game_dir: str = ""
    package_size: int = 0
    package_mtime_ns: int = 0
    fingerprint: str = ""
    title_id: str = ""
    content_version: str = ""
    title_name: str = ""
    executable_path: str = ""
    candidates: list[dict[str, Any]] = field(default_factory=list)
    settings: dict[str, Any] = field(default_factory=default_profile_settings)
    advanced: dict[str, Any] = field(default_factory=default_advanced)
    prepared: dict[str, Any] = field(default_factory=dict)
    created: str = ""
    updated: str = ""
    version: int = PROFILE_VERSION

    def to_dict(self) -> dict[str, Any]:
        return {
            "version": self.version,
            "key": self.key,
            "package_path": self.package_path,
            "input_kind": self.input_kind,
            "game_dir": self.game_dir,
            "package_size": self.package_size,
            "package_mtime_ns": self.package_mtime_ns,
            "fingerprint": self.fingerprint,
            "title_id": self.title_id,
            "content_version": self.content_version,
            "title_name": self.title_name,
            "executable_path": self.executable_path,
            "candidates": list(self.candidates),
            "settings": dict(self.settings),
            "advanced": dict(self.advanced),
            "prepared": dict(self.prepared),
            "created": self.created,
            "updated": self.updated,
        }

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> "Profile":
        data = data if isinstance(data, dict) else {}
        profile = cls(
            key=str(data.get("key", "")),
            package_path=str(data.get("package_path", "")),
            input_kind=str(data.get("input_kind", "") or ""),
            game_dir=str(data.get("game_dir", "") or ""),
            package_size=int(data.get("package_size", 0) or 0),
            package_mtime_ns=int(data.get("package_mtime_ns", 0) or 0),
            fingerprint=str(data.get("fingerprint", "") or ""),
            title_id=str(data.get("title_id", "") or ""),
            content_version=str(data.get("content_version", "") or ""),
            title_name=str(data.get("title_name", "") or ""),
            executable_path=str(data.get("executable_path", "") or ""),
            candidates=list(data.get("candidates", []) or []),
            settings=validate_settings(data.get("settings", {})),
            advanced=validate_advanced(data.get("advanced", {})),
            prepared=dict(data.get("prepared", {}) or {}),
            created=str(data.get("created", "") or ""),
            updated=str(data.get("updated", "") or ""),
            version=int(data.get("version", 1) or 1),
        )
        if profile.input_kind not in ("pkg", "zar", "folder"):
            path = Path(profile.package_path) if profile.package_path else None
            if path is not None and path.is_dir():
                profile.input_kind = "folder"
            elif path is not None and path.suffix.casefold() == ".zar":
                profile.input_kind = "zar"
            else:
                profile.input_kind = "pkg"
        return profile


def make_profile_key(title_id: str, content_version: str, fingerprint: str) -> str:
    title = safe_component(title_id, "title", 32)
    version = safe_component(content_version, "version", 32)
    identity = safe_component(fingerprint[:16], "package", 24)
    return safe_component(f"{title}-{version}-{identity}", "game", 100)


class ConfigStore:
    def __init__(self, data_dir: str | Path | None = None, env: dict[str, str] | None = None):
        self.data_dir = Path(data_dir) if data_dir else default_data_dir(env)
        self.data_dir = self.data_dir.expanduser()
        self.app_path = self.data_dir / "launcher.json"
        self.profiles_dir = self.data_dir / "profiles"

    # -- application config -------------------------------------------------
    def load_app_config(self) -> AppConfig:
        if not self.app_path.is_file():
            return AppConfig(data_dir=str(self.data_dir))
        try:
            data = read_json(self.app_path, {})
        except (OSError, ValueError) as error:
            raise ConfigError(f"cannot read {self.app_path}: {error}") from error
        if not isinstance(data, dict):
            raise ConfigError(f"{self.app_path} does not contain a JSON object")
        config = AppConfig.from_dict(data, str(self.data_dir))
        if not config.data_dir:
            config.data_dir = str(self.data_dir)
        return config

    def save_app_config(self, config: AppConfig) -> None:
        config.data_dir = str(self.data_dir)
        ensure_dir(self.data_dir)
        atomic_write_json(self.app_path, config.to_dict())

    # -- profiles -----------------------------------------------------------
    def profile_dir(self, key: str) -> Path:
        return self.profiles_dir / safe_component(key, "game", 120)

    def work_dir(self, key: str) -> Path:
        return self.profile_dir(key) / "work"

    def run_dir(self, key: str) -> Path:
        return self.profile_dir(key) / "run"

    def logs_dir(self, key: str) -> Path:
        return self.profile_dir(key) / "logs"

    def ensure_profile_dirs(self, key: str) -> None:
        for path in (self.profile_dir(key), self.work_dir(key), self.run_dir(key), self.logs_dir(key)):
            ensure_dir(path)

    def load_profile(self, key: str) -> Profile | None:
        path = self.profile_dir(key) / "profile.json"
        if not path.is_file():
            return None
        try:
            data = read_json(path, None)
        except (OSError, ValueError) as error:
            raise ConfigError(f"cannot read profile {path}: {error}") from error
        if not isinstance(data, dict):
            raise ConfigError(f"profile {path} does not contain a JSON object")
        try:
            return Profile.from_dict(data)
        except (ValidationError, TypeError, ValueError) as error:
            raise ConfigError(f"profile {path} is invalid: {error}") from error

    def save_profile(self, profile: Profile) -> None:
        profile.updated = now_iso()
        if not profile.created:
            profile.created = profile.updated
        ensure_dir(self.profile_dir(profile.key))
        atomic_write_json(self.profile_dir(profile.key) / "profile.json", profile.to_dict())
        ensure_dir(self.logs_dir(profile.key))

    def list_profile_keys(self) -> list[str]:
        if not self.profiles_dir.is_dir():
            return []
        return sorted(
            entry.name for entry in self.profiles_dir.iterdir()
            if entry.is_dir() and (entry / "profile.json").is_file()
        )

    def create_profile(self, package_path: str | Path, identity: dict[str, Any],
                       metadata: dict[str, Any], candidate: str = "",
                       input_kind: str = "pkg", game_dir: str = "") -> Profile:
        title_id = str(metadata.get("title_id", "") or "")
        content_version = str(metadata.get("content_version", "") or "")
        fingerprint = str(identity.get("fingerprint", "") or "")
        key = make_profile_key(title_id, content_version, fingerprint)
        settings = default_profile_settings()
        profile = Profile(
            key=key,
            package_path=str(Path(package_path).expanduser()),
            input_kind=input_kind,
            game_dir=game_dir,
            package_size=int(identity.get("size", 0) or 0),
            package_mtime_ns=int(identity.get("mtime_ns", 0) or 0),
            fingerprint=fingerprint,
            title_id=title_id,
            content_version=content_version,
            title_name=str(metadata.get("title_name", "") or ""),
            executable_path=candidate,
            candidates=list(metadata.get("candidates", []) or []),
            settings=settings,
            advanced=default_advanced(),
            created=now_iso(),
            updated=now_iso(),
        )
        return profile


def identity_for_package(path: str | Path) -> dict[str, Any]:
    return file_identity(Path(path))
