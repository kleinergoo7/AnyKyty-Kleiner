"""CPU feature policy shared conceptually with the Rust launcher."""

from __future__ import annotations

import os
from dataclasses import dataclass
from pathlib import Path

from .tool import ToolError, find_tool, run_json

_TRUE = {"1", "true", "yes", "on"}
_FALSE = {"0", "false", "no", "off"}


@dataclass(frozen=True)
class CpuFeatures:
    vendor: str = ""
    avx2: bool = False
    sse4a: bool = False
    clwb: bool = False

    @property
    def needs_intel_conversion(self) -> bool:
        return not self.sse4a or not self.clwb

    def to_intel_requested(self, env: dict[str, str] | None = None) -> bool:
        environment = os.environ if env is None else env
        value = (environment.get("ANYKYTY_TO_INTEL") or "").strip().casefold()
        if value in _TRUE:
            return True
        if value in _FALSE:
            return False
        return self.needs_intel_conversion

    def describe(self) -> str:
        yes_no = lambda value: "yes" if value else "no"
        return (
            f"vendor={self.vendor or 'unknown'} avx2={yes_no(self.avx2)} "
            f"sse4a={yes_no(self.sse4a)} clwb={yes_no(self.clwb)}"
        )


def parse_cpuinfo(text: str) -> CpuFeatures:
    vendor = ""
    flags: set[str] = set()
    for line in text.splitlines():
        if ":" not in line:
            continue
        key, value = line.split(":", 1)
        key = key.strip().casefold()
        if key == "vendor_id":
            vendor = value.strip()
        elif key in ("flags", "features"):
            flags.update(part.casefold() for part in value.split())
    return CpuFeatures(
        vendor=vendor,
        avx2="avx2" in flags,
        sse4a="sse4a" in flags,
        clwb="clwb" in flags,
    )


def _cpuinfo_text() -> str:
    try:
        return Path("/proc/cpuinfo").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def detect_features(
    cpuinfo_text: str | None = None,
    *,
    tool: str = "",
    source_root: str = "",
    env: dict[str, str] | None = None,
) -> CpuFeatures:
    if cpuinfo_text is not None:
        return parse_cpuinfo(cpuinfo_text)
    helper = find_tool(tool, source_root, env)
    if helper:
        try:
            data = run_json(helper, ["probe-cpu"], timeout=10)
            return CpuFeatures(
                vendor=str(data.get("vendor", "")),
                avx2=bool(data.get("avx2", False)),
                sse4a=bool(data.get("sse4a", False)),
                clwb=bool(data.get("clwb", False)),
            )
        except ToolError:
            pass
    return parse_cpuinfo(_cpuinfo_text())


def to_intel_requested(features: CpuFeatures, env: dict[str, str] | None = None) -> bool:
    return features.to_intel_requested(env)
