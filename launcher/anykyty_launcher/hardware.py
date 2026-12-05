"""Hardware detection for the launcher.

The launcher reads /sys and lspci and, at a real user runtime only, can run a
read-only Vulkan capability query (``vulkaninfo``).  It never starts the
emulator, renders a frame, or runs a benchmark.  Every result carries the
evidence used to classify it as Supported, Experimental or Untested.
"""

from __future__ import annotations

import glob
import os
import re
import shutil
import subprocess
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Iterable

VENDOR_NAMES = {0x1002: "AMD", 0x10DE: "NVIDIA", 0x8086: "Intel", 0x106B: "Apple"}
SOFTWARE_RENDERERS = ("llvmpipe", "lavapipe", "swiftshader", "software rasterizer",
                      "softpipe", "mesa swrast")
SUPPORTED_DRIVERS = ("radv", "amdvlk", "nvidia", "anv", "vulkan")
EXPERIMENTAL_DRIVERS = ("amdvlk", "unknown")

CommandRunner = Callable[[list[str], int], tuple[int, str, str]]


@dataclass
class VulkanDevice:
    name: str = ""
    driver_name: str = ""
    driver_info: str = ""
    driver_id: str = ""
    api_version: str = ""
    device_id: int = 0
    vendor_id: int = 0
    device_type: str = ""
    extensions: set[str] = field(default_factory=set)
    features: dict[str, Any] = field(default_factory=dict)

    @property
    def is_software(self) -> bool:
        text = " ".join((self.name, self.driver_name, self.driver_info)).casefold()
        return any(word in text for word in SOFTWARE_RENDERERS)

    @property
    def is_integrated(self) -> bool:
        return "INTEGRATED" in self.device_type.upper()

    @property
    def driver_text(self) -> str:
        return " ".join(part for part in (self.driver_name, self.driver_info) if part).strip()


@dataclass
class GpuInfo:
    bdf: str = ""
    vendor: str = ""
    vendor_id: int = 0
    device_id: int = 0
    name: str = ""
    driver: str = ""
    driver_name: str = ""
    vram_mb: int = 0
    vulkan_api: str = ""
    device_type: str = ""
    is_integrated: bool = False
    is_software: bool = False
    is_polaris: bool = False
    boot_vga: bool = False
    extensions: set[str] = field(default_factory=set)
    features: dict[str, Any] = field(default_factory=dict)

    @property
    def driver_text(self) -> str:
        return " ".join(part for part in (self.driver_name, self.driver) if part).strip()


@dataclass
class HardwareInfo:
    cpu_vendor: str = ""
    cpu_model: str = ""
    cpu_cores: int = 0
    ram_mb: int = 0
    gpus: list[GpuInfo] = field(default_factory=list)
    selected_index: int = 0
    classification: str = "Untested"
    basis: list[str] = field(default_factory=list)
    vulkan_queried: bool = False
    vulkan_error: str = ""
    display_width: int = 0
    display_height: int = 0

    @property
    def selected_gpu(self) -> GpuInfo | None:
        if not self.gpus:
            return None
        index = min(max(self.selected_index, 0), len(self.gpus) - 1)
        return self.gpus[index]

    @property
    def ram_gib(self) -> float:
        return round(self.ram_mb / 1024.0, 1) if self.ram_mb else 0.0


def _read_text(path: Path, default: str = "") -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return default


def _read_int(path: Path, default: int = 0) -> int:
    text = _read_text(path).strip()
    if not text:
        return default
    try:
        return int(text, 0)
    except ValueError:
        try:
            return int(text.split()[0], 0)
        except (ValueError, IndexError):
            return default


def _run_command(argv: list[str], timeout: int,
                 runner: CommandRunner | None = None) -> tuple[int, str, str]:
    if runner is not None:
        try:
            return runner(argv, timeout)
        except Exception as error:  # injected runners are allowed to fail
            return 1, "", str(error)
    try:
        completed = subprocess.run(argv, capture_output=True, text=True, timeout=timeout,
                                   errors="replace", check=False)
        return completed.returncode, completed.stdout, completed.stderr
    except FileNotFoundError:
        return 127, "", f"{argv[0]} was not found"
    except subprocess.TimeoutExpired:
        return 124, "", f"{argv[0]} timed out after {timeout}s"
    except OSError as error:
        return 1, "", str(error)


def read_cpu(cpuinfo_text: str | None = None) -> tuple[str, str, int]:
    text = cpuinfo_text if cpuinfo_text is not None else _read_text(Path("/proc/cpuinfo"))
    model = ""
    vendor = ""
    for line in text.splitlines():
        if ":" not in line:
            continue
        key, value = line.split(":", 1)
        key = key.strip().casefold()
        value = value.strip()
        if key in ("model name", "model") and not model:
            model = re.sub(r"\s+@\s+[\d.]+GHz\s*$", "", value).strip()
        elif key in ("vendor_id", "vendor") and not vendor:
            vendor = value
    cores = 0
    for line in text.splitlines():
        if line.casefold().startswith("cpu cores"):
            try:
                cores = max(cores, int(line.split(":", 1)[1].strip()))
            except (ValueError, IndexError):
                pass
    if not cores:
        cores = os.cpu_count() or 0
    if not vendor:
        if "genuineintel" in text.casefold():
            vendor = "GenuineIntel"
        elif "authenticamd" in text.casefold():
            vendor = "AuthenticAMD"
    return vendor, model, cores


def read_ram_mb(meminfo_text: str | None = None) -> int:
    text = meminfo_text if meminfo_text is not None else _read_text(Path("/proc/meminfo"))
    match = re.search(r"^MemTotal:\s+(\d+)\s+kB", text, re.MULTILINE)
    if not match:
        return 0
    return int(int(match.group(1)) // 1024)


def parse_lspci(text: str) -> dict[str, dict[str, Any]]:
    result: dict[str, dict[str, Any]] = {}
    current: dict[str, Any] | None = None
    for raw in (text or "").splitlines():
        line = raw.strip()
        match = re.match(r"^([0-9A-Fa-f]{4}:[0-9A-Fa-f]{2}:[0-9A-Fa-f]{2}\.[0-7])\s+([^:]+):\s*(.*)$",
                         line)
        if match:
            bdf, klass, description = match.groups()
            ids = re.findall(r"\[([0-9A-Fa-f]{4}):([0-9A-Fa-f]{4})\]", description)
            class_match = re.search(r"\[(03[0-9A-Fa-f]{2})\]", klass + " " + description)
            vendor_id = int(ids[-1][0], 16) if ids else 0
            device_id = int(ids[-1][1], 16) if ids else 0
            name = re.sub(r"\s*\[[0-9A-Fa-f]{4}:[0-9A-Fa-f]{4}\].*$", "", description).strip()
            name = re.sub(r"\s*\(rev [^)]*\)\s*$", "", name).strip()
            current = {
                "bdf": bdf.lower(),
                "description": name,
                "class": class_match.group(1) if class_match else "",
                "vendor_id": vendor_id,
                "device_id": device_id,
                "driver": "",
            }
            result[bdf.lower()] = current
            continue
        if current is None:
            continue
        if line.casefold().startswith("kernel driver in use:"):
            current["driver"] = line.split(":", 1)[1].strip()
        elif line.casefold().startswith("kernel modules:"):
            current.setdefault("modules", line.split(":", 1)[1].strip())
    return result


def parse_vulkan_devices(text: str) -> list[VulkanDevice]:
    devices: list[VulkanDevice] = []
    current: VulkanDevice | None = None
    section = ""
    for raw in (text or "").splitlines():
        line = raw.strip()
        marker = re.match(r"^GPU(\d+):\s*(.*)$", line)
        if marker:
            current = VulkanDevice()
            devices.append(current)
            section = ""
            continue
        if current is None:
            continue
        low = line.casefold()
        if "instance extensions" in low:
            section = "instance"
            continue
        if "device extensions" in low:
            section = "device"
            continue
        if low.startswith("vkphysicaldevice") or low.startswith("vkqueuefamily"):
            section = "properties"
        if section != "instance":
            for token in re.findall(r"\bVK_[A-Za-z0-9_]+\b", line):
                current.extensions.add(token)
        match = re.match(r"^([A-Za-z][A-Za-z0-9_]*)\s*=\s*(.*?)\s*$", line)
        if not match:
            continue
        key, value = match.group(1), match.group(2).strip()
        folded = key.casefold()
        if folded == "devicename":
            current.name = value
        elif folded == "drivername":
            current.driver_name = value
        elif folded == "driverinfo":
            current.driver_info = value
        elif folded == "driverid":
            current.driver_id = value
        elif folded in ("apiversion", "deviceapiversion"):
            current.api_version = value
        elif folded == "deviceid":
            current.device_id = _to_int(value)
        elif folded == "vendorid":
            current.vendor_id = _to_int(value)
        elif folded == "devicetype":
            current.device_type = value
        elif value.casefold() in ("true", "false"):
            current.features[key] = value.casefold() == "true"
    return devices


def _to_int(value: str) -> int:
    try:
        return int(value.split()[0], 0)
    except (ValueError, IndexError):
        return 0


def version_tuple(text: str) -> tuple[int, ...]:
    parts = re.findall(r"\d+", text or "")
    return tuple(int(part) for part in parts[:3])


def _is_polaris(name: str, device_id: int) -> bool:
    folded = (name or "").casefold()
    if any(word in folded for word in ("polaris", "ellesmere", "baffin", "lexa")):
        return True
    # Common Polaris-generation PCI device ids.  This is a hardware family
    # condition, never a particular board or the local test machine.
    return device_id in {
        0x67C0, 0x67C1, 0x67C2, 0x67C4, 0x67C7, 0x67C8, 0x67C9, 0x67CA,
        0x67CC, 0x67CF, 0x67D0, 0x67DF, 0x67E0, 0x67E1, 0x67E3, 0x67E7,
        0x67E8, 0x67EB, 0x67EF, 0x67FF, 0x6FDF, 0x6FE0, 0x6FE1, 0x6FE3,
        0x6FE4, 0x6FE8, 0x6FE9, 0x6FEB, 0x6FEC, 0x6FED, 0x6FF0, 0x6FF3,
    }


def _sysfs_gpus(root: Path) -> list[GpuInfo]:
    devices_dir = root / "bus" / "pci" / "devices"
    if not devices_dir.is_dir():
        return []
    result: list[GpuInfo] = []
    for device_dir in sorted(devices_dir.iterdir()):
        if not device_dir.is_dir():
            continue
        pci_class = _read_text(device_dir / "class").strip().lower()
        if not pci_class.startswith("0x03"):
            continue
        vendor_id = _read_int(device_dir / "vendor")
        device_id = _read_int(device_dir / "device")
        uevent = _read_text(device_dir / "uevent")
        driver = ""
        driver_link = device_dir / "driver"
        try:
            if driver_link.is_symlink():
                driver = os.path.basename(os.readlink(driver_link))
        except OSError:
            driver = ""
        if not driver:
            match = re.search(r"^DRIVER=(.+)$", uevent, re.MULTILINE)
            if match:
                driver = match.group(1).strip()
        vram_bytes = 0
        for candidate in [device_dir / "mem_info_vram_total"]:
            vram_bytes = max(vram_bytes, _read_int(candidate))
        for candidate in glob.glob(str(device_dir / "drm" / "card*" / "device" / "mem_info_vram_total")):
            vram_bytes = max(vram_bytes, _read_int(Path(candidate)))
        boot = _read_int(device_dir / "boot_vga") == 1
        result.append(GpuInfo(
            bdf=device_dir.name.lower(),
            vendor=VENDOR_NAMES.get(vendor_id, "Other"),
            vendor_id=vendor_id,
            device_id=device_id,
            driver=driver,
            driver_name="",
            vram_mb=int(vram_bytes // (1024 * 1024)) if vram_bytes else 0,
            boot_vga=boot,
            is_integrated=driver.casefold() in ("i915", "xe"),
            device_type="",
        ))
    return result


def _parse_nvidia_smi(text: str) -> list[tuple[str, int, str]]:
    rows: list[tuple[str, int, str]] = []
    for line in (text or "").splitlines():
        parts = [part.strip() for part in line.split(",")]
        if len(parts) < 2:
            continue
        name = parts[0]
        memory = re.search(r"(\d+)", parts[1])
        driver = parts[2] if len(parts) > 2 else ""
        if memory:
            rows.append((name, int(memory.group(1)), driver))
    return rows


def _query_vulkan(env: dict[str, str], runner: CommandRunner | None) -> tuple[str, str]:
    mode = (env.get("ANYKYTY_VULKAN_QUERY") or "auto").strip().casefold()
    if mode in ("0", "off", "false", "no", "disabled"):
        return "", "Vulkan capability query disabled"
    executable = shutil.which("vulkaninfo")
    if not executable:
        return "", "vulkaninfo was not found; only /sys and lspci were used"
    rc, summary, error = _run_command([executable, "--summary"], 10, runner)
    text = summary if summary else ""
    detail = ""
    if mode != "summary":
        rc2, full, error2 = _run_command([executable], 25, runner)
        if full:
            text = text + "\n" + full
        elif error2:
            detail = error2
    if not text:
        return "", error or detail or "vulkaninfo returned no output"
    if rc not in (0,) and not text:
        return "", error or "vulkaninfo failed"
    return text, detail


def detect_hardware(sysfs_root: str | Path = "/sys", *,
                    cpuinfo_text: str | None = None,
                    meminfo_text: str | None = None,
                    lspci_text: str | None = None,
                    vulkan_text: str | None = None,
                    vulkan_error: str = "",
                    query_vulkan: bool = True,
                    command_runner: CommandRunner | None = None,
                    nvidia_smi_text: str | None = None,
                    env: dict[str, str] | None = None,
                    display_size: tuple[int, int] | None = None) -> HardwareInfo:
    """Detect CPU, RAM and display GPUs without any GPU workload."""
    environment = dict(os.environ if env is None else env)
    cpu_vendor, cpu_model, cpu_cores = read_cpu(cpuinfo_text)
    ram_mb = read_ram_mb(meminfo_text)

    if lspci_text is None:
        rc, out, _ = _run_command(["lspci", "-Dnnk"], 8, command_runner)
        lspci_text = out if rc == 0 else ""
    lspci = parse_lspci(lspci_text)
    gpus = _sysfs_gpus(Path(sysfs_root))

    for gpu in gpus:
        info = lspci.get(gpu.bdf)
        if info:
            gpu.name = info.get("description", "") or gpu.name
            gpu.vendor_id = gpu.vendor_id or int(info.get("vendor_id", 0) or 0)
            gpu.device_id = gpu.device_id or int(info.get("device_id", 0) or 0)
            gpu.vendor = VENDOR_NAMES.get(gpu.vendor_id, gpu.vendor or "Other")
            gpu.driver = gpu.driver or info.get("driver", "")

    if vulkan_text is None and query_vulkan:
        vulkan_text, vulkan_error = _query_vulkan(environment, command_runner)
    vulkan_devices = parse_vulkan_devices(vulkan_text or "")

    if nvidia_smi_text is None and query_vulkan:
        # Optional, read-only enrichment for NVIDIA cards; never a GPU
        # workload.  A missing tool is harmless.
        rc, out, _ = _run_command(["nvidia-smi", "--query-gpu=name,memory.total,driver_version",
                                  "--format=csv,noheader,nounits"], 8, command_runner)
        nvidia_smi_text = out if rc == 0 else ""
    nvidia_rows = _parse_nvidia_smi(nvidia_smi_text or "")

    used_vulkan: set[int] = set()
    for index, gpu in enumerate(gpus):
        candidates = [
            (position, device) for position, device in enumerate(vulkan_devices)
            if position not in used_vulkan
            and (not gpu.vendor_id or not device.vendor_id or device.vendor_id == gpu.vendor_id)
        ]
        exact = [
            (position, device) for position, device in candidates
            if gpu.device_id and device.device_id and device.device_id == gpu.device_id
        ]
        chosen = (exact or candidates or [(None, None)])[0]
        if chosen[1] is not None:
            position, device = chosen
            used_vulkan.add(position)
            gpu.name = device.name or gpu.name
            gpu.driver_name = device.driver_text
            gpu.vulkan_api = device.api_version
            gpu.device_type = device.device_type
            gpu.extensions = set(device.extensions)
            gpu.features = dict(device.features)
            gpu.is_software = device.is_software
            gpu.is_integrated = device.is_integrated or gpu.is_integrated
            gpu.vendor_id = gpu.vendor_id or device.vendor_id
            gpu.device_id = gpu.device_id or device.device_id
            gpu.vendor = VENDOR_NAMES.get(gpu.vendor_id, gpu.vendor or "Other")
            if gpu.vram_mb <= 0 and nvidia_rows:
                gpu.vram_mb = nvidia_rows[min(index, len(nvidia_rows) - 1)][1]
        if gpu.vendor_id == 0x8086:
            gpu.is_integrated = True
        gpu.is_polaris = _is_polaris(gpu.name, gpu.device_id)

    for position, device in enumerate(vulkan_devices):
        if position in used_vulkan:
            continue
        gpu = GpuInfo(
            vendor=VENDOR_NAMES.get(device.vendor_id, "Other"),
            vendor_id=device.vendor_id,
            device_id=device.device_id,
            name=device.name,
            driver_name=device.driver_text,
            vram_mb=0,
            vulkan_api=device.api_version,
            device_type=device.device_type,
            is_integrated=device.is_integrated,
            is_software=device.is_software,
            is_polaris=_is_polaris(device.name, device.device_id),
            extensions=set(device.extensions),
            features=dict(device.features),
        )
        if nvidia_rows and gpu.vendor == "NVIDIA":
            gpu.vram_mb = nvidia_rows[min(len(gpus), len(nvidia_rows) - 1)][1]
        gpus.append(gpu)

    if not gpus:
        for info in lspci.values():
            if not str(info.get("class", "")).startswith("03"):
                continue
            vendor_id = int(info.get("vendor_id", 0) or 0)
            device_id = int(info.get("device_id", 0) or 0)
            gpus.append(GpuInfo(
                bdf=info.get("bdf", ""),
                vendor=VENDOR_NAMES.get(vendor_id, "Other"),
                vendor_id=vendor_id,
                device_id=device_id,
                name=info.get("description", ""),
                driver=info.get("driver", ""),
                is_polaris=_is_polaris(info.get("description", ""), device_id),
            ))

    selected = 0
    if gpus:
        priority = []
        for index, gpu in enumerate(gpus):
            score = 0
            if not gpu.is_software:
                score += 10
            if not gpu.is_integrated:
                score += 4
            if gpu.boot_vga:
                score += 2
            if gpu.vulkan_api:
                score += 1
            priority.append((score, -index))
        selected = max(range(len(gpus)), key=lambda i: priority[i])

    hw = HardwareInfo(
        cpu_vendor=cpu_vendor,
        cpu_model=cpu_model,
        cpu_cores=cpu_cores,
        ram_mb=ram_mb,
        gpus=gpus,
        selected_index=selected,
        vulkan_queried=bool(vulkan_text),
        vulkan_error=vulkan_error,
    )
    if display_size:
        hw.display_width, hw.display_height = int(display_size[0]), int(display_size[1])
    hw.classification, hw.basis = _classify(hw)
    return hw


def _driver_family(gpu: GpuInfo) -> str:
    text = gpu.driver_text.casefold()
    if "radv" in text:
        return "radv"
    if "amdvlk" in text or "amd open-source" in text or "amd proprietary" in text:
        return "amdvlk"
    if "nvidia" in text:
        return "nvidia"
    if "anv" in text or "intel" in text:
        return "anv"
    if gpu.vendor == "AMD" and "mesa" in text:
        return "radv"
    if gpu.vendor == "NVIDIA":
        return "nvidia"
    if gpu.vendor == "Intel":
        return "anv"
    if gpu.driver:
        return gpu.driver.casefold()
    return "unknown"


def _classify(hw: HardwareInfo) -> tuple[str, list[str]]:
    gpu = hw.selected_gpu
    if gpu is None:
        return "Untested", [
            "No display-class GPU was found in /sys or lspci.",
            "Check that the GPU is visible to the operating system and that a Vulkan driver is installed.",
        ]

    basis = [
        f"vendor: {gpu.vendor or 'unknown'}",
        f"device: {gpu.name or 'unknown'}",
        f"driver: {gpu.driver_text or gpu.driver or 'unknown'}",
        f"Vulkan API: {gpu.vulkan_api or 'not reported'}",
        f"VRAM: {str(gpu.vram_mb) + ' MiB' if gpu.vram_mb else 'not reported'}",
        f"system RAM: {hw.ram_mb or 'unknown'} MiB",
    ]
    if not gpu.vulkan_api and not gpu.driver_name:
        basis.append("No Vulkan device was enumerated.")
        return "Untested", basis
    if gpu.is_software:
        basis.append("The enumerated device is a software renderer, not a hardware GPU.")
        return "Untested", basis
    if gpu.vendor not in ("AMD", "NVIDIA", "Intel", "Apple"):
        basis.append("The GPU vendor is not one of the currently recognized Vulkan vendors.")
        return "Untested", basis
    family = _driver_family(gpu)
    basis.append(f"driver family: {family}")
    if family in ("unknown", ""):
        basis.append("The Vulkan driver could not be identified.")
        return "Untested", basis
    api = version_tuple(gpu.vulkan_api)
    if api and api < (1, 1):
        basis.append("Vulkan 1.1 or newer was not reported.")
        return "Untested", basis

    vram_ok = gpu.vram_mb >= 4096 or (gpu.is_integrated and hw.ram_mb >= 12288)
    basis.append("VRAM threshold: " + ("met" if vram_ok else "not met (4 GiB discrete or 12 GiB shared)"))
    if not gpu.extensions and not gpu.features:
        basis.append("Vulkan extensions and features were not enumerated by the safe query.")
        return "Experimental", basis
    if api and api < (1, 2):
        basis.append("Vulkan 1.2 or newer was not reported.")
        return "Experimental", basis
    if family == "amdvlk":
        basis.append("The AMDVLK driver is treated as experimental until it is tested with this build.")
        return "Experimental", basis
    if not vram_ok:
        basis.append("The reported graphics memory is below the conservative preset threshold.")
        return "Experimental", basis
    barycentric = gpu.features.get("fragmentShaderBarycentric")
    has_barycentric_ext = "VK_KHR_fragment_shader_barycentric" in gpu.extensions
    if barycentric is False or (barycentric is None and not has_barycentric_ext):
        basis.append("Fragment-shader barycentric support was not confirmed; the GPU is classified experimental.")
        return "Experimental", basis
    basis.append("Recognized vendor and driver, Vulkan 1.2+, sufficient graphics memory, and barycentric support confirmed.")
    return "Supported", basis


def hardware_lines(hw: HardwareInfo | None) -> list[str]:
    if hw is None:
        return ["Hardware has not been detected yet."]
    lines = [
        f"CPU: {hw.cpu_model or 'unknown'} ({hw.cpu_cores or '?'} cores, {hw.cpu_vendor or 'unknown'})",
        f"System RAM: {hw.ram_gib or 'unknown'} GiB",
        f"Classification: {hw.classification}",
    ]
    if hw.vulkan_error:
        lines.append(f"Vulkan query note: {hw.vulkan_error}")
    for index, gpu in enumerate(hw.gpus):
        mark = " (selected)" if index == hw.selected_index else ""
        lines.append(
            f"GPU {index}: {gpu.name or 'unknown'}{mark}; vendor {gpu.vendor or 'unknown'}; "
            f"driver {gpu.driver_text or gpu.driver or 'unknown'}; "
            f"VRAM {str(gpu.vram_mb) + ' MiB' if gpu.vram_mb else 'unknown'}; "
            f"Vulkan {gpu.vulkan_api or 'unknown'}"
        )
    lines.append("Basis:")
    lines.extend(f"  - {item}" for item in hw.basis)
    return lines
