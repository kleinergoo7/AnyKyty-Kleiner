import tempfile
import unittest
from pathlib import Path
from unittest import mock

from anykyty_launcher.hardware import (detect_hardware, parse_lspci,
                                       parse_vulkan_devices)

CPUINFO = """processor: 0
vendor_id: AuthenticAMD
model name: Example CPU @ 3.50GHz
cpu cores: 8
"""
MEMINFO = "MemTotal:       16384000 kB\n"
LSPCI_AMD = """0000:03:00.0 VGA compatible controller [0300]: Example Vendor Example Card [1002:73ff] (rev c7)
\tKernel driver in use: amdgpu
"""
VULKAN_AMD = """GPU0:
deviceName = Example Radeon (RADV TEST)
driverName = radv
driverInfo = Mesa 99.0
apiVersion = 1.3.0
deviceID = 0x73ff
vendorID = 0x1002
deviceType = PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
Device Extensions:
VK_KHR_fragment_shader_barycentric
VK_EXT_graphics_pipeline_library
VK_KHR_ray_query
VK_KHR_acceleration_structure
fragmentShaderBarycentric = true
samplerAnisotropy = true
"""


class DetectionTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.sys = Path(self.temp.name)
        device = self.sys / "bus" / "pci" / "devices" / "0000:03:00.0"
        device.mkdir(parents=True)
        (device / "class").write_text("0x030000\n", encoding="utf-8")
        (device / "vendor").write_text("0x1002\n", encoding="utf-8")
        (device / "device").write_text("0x73ff\n", encoding="utf-8")
        (device / "boot_vga").write_text("1\n", encoding="utf-8")
        (device / "mem_info_vram_total").write_text(str(8 * 1024 ** 3), encoding="utf-8")

    def tearDown(self):
        self.temp.cleanup()

    def detect(self, **kwargs):
        values = dict(sysfs_root=self.sys, cpuinfo_text=CPUINFO, meminfo_text=MEMINFO,
                      lspci_text=LSPCI_AMD, vulkan_text=VULKAN_AMD, query_vulkan=False)
        values.update(kwargs)
        return detect_hardware(**values)

    def test_amd_device_is_detected_with_evidence(self):
        hw = self.detect()
        self.assertEqual(hw.ram_mb, 16000)
        self.assertEqual(hw.selected_gpu.vendor, "AMD")
        self.assertEqual(hw.selected_gpu.vram_mb, 8192)
        self.assertIn("radv", hw.selected_gpu.driver_text.casefold())
        self.assertEqual(hw.classification, "Supported")
        self.assertTrue(any("VRAM" in line for line in hw.basis))
        self.assertTrue(any("barycentric" in line.casefold() for line in hw.basis))

    def test_lspci_parser(self):
        parsed = parse_lspci(LSPCI_AMD)
        self.assertIn("0000:03:00.0", parsed)
        self.assertEqual(parsed["0000:03:00.0"]["vendor_id"], 0x1002)
        self.assertEqual(parsed["0000:03:00.0"]["driver"], "amdgpu")

    def test_vulkan_parser_keeps_extensions_and_features(self):
        devices = parse_vulkan_devices(VULKAN_AMD)
        self.assertEqual(len(devices), 1)
        self.assertIn("VK_KHR_fragment_shader_barycentric", devices[0].extensions)
        self.assertTrue(devices[0].features.get("fragmentShaderBarycentric"))

    def test_missing_vulkan_is_untested_not_supported(self):
        hw = self.detect(vulkan_text="")
        self.assertEqual(hw.classification, "Untested")
        self.assertTrue(any("No Vulkan" in line or "Vulkan" in line for line in hw.basis))

    def test_software_renderer_is_untested(self):
        text = VULKAN_AMD.replace("Example Radeon (RADV TEST)", "llvmpipe (LLVM 99.0)")
        hw = self.detect(vulkan_text=text)
        self.assertEqual(hw.classification, "Untested")
        self.assertTrue(any("software" in line.casefold() for line in hw.basis))

    def test_intel_integrated_uses_shared_policy(self):
        device = self.sys / "bus" / "pci" / "devices" / "0000:03:00.0"
        (device / "vendor").write_text("0x8086\n", encoding="utf-8")
        (device / "device").write_text("0x9a49\n", encoding="utf-8")
        (device / "mem_info_vram_total").write_text("0", encoding="utf-8")
        lspci = LSPCI_AMD.replace("[1002:73ff]", "[8086:9a49]").replace("Example Vendor", "Intel")
        text = VULKAN_AMD.replace("Example Radeon (RADV TEST)", "Intel Iris Xe (ANV)")
        text = text.replace("driverName = radv", "driverName = anv")
        text = text.replace("vendorID = 0x1002", "vendorID = 0x8086")
        text = text.replace("deviceID = 0x73ff", "deviceID = 0x9a49")
        text = text.replace("PHYSICAL_DEVICE_TYPE_DISCRETE_GPU", "PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU")
        hw = self.detect(lspci_text=lspci, vulkan_text=text)
        self.assertEqual(hw.selected_gpu.vendor, "Intel")
        self.assertTrue(hw.selected_gpu.is_integrated)
        self.assertEqual(hw.classification, "Supported")

    def test_no_gpu_is_untested(self):
        empty = self.sys / "empty"
        empty.mkdir()
        hw = detect_hardware(sysfs_root=empty, cpuinfo_text=CPUINFO, meminfo_text=MEMINFO,
                             lspci_text="", vulkan_text="", query_vulkan=False)
        self.assertEqual(hw.classification, "Untested")
        self.assertIsNone(hw.selected_gpu)

    def test_safe_query_is_only_run_when_enabled(self):
        calls = []

        def runner(argv, timeout):
            calls.append(list(argv))
            if argv[0].endswith("vulkaninfo"):
                return 0, VULKAN_AMD, ""
            return 1, "", "missing"

        with mock.patch("anykyty_launcher.hardware.shutil.which",
                        return_value="/usr/bin/vulkaninfo"):
            hw = detect_hardware(sysfs_root=self.sys, cpuinfo_text=CPUINFO,
                                 meminfo_text=MEMINFO, lspci_text=LSPCI_AMD,
                                 query_vulkan=True, command_runner=runner)
        self.assertTrue(hw.vulkan_queried)
        self.assertTrue(any("vulkaninfo" in call[0] for call in calls))
        self.assertTrue(any("--summary" in call for call in calls))

        calls.clear()
        with mock.patch("anykyty_launcher.hardware.shutil.which",
                        return_value="/usr/bin/vulkaninfo"):
            detect_hardware(sysfs_root=self.sys, cpuinfo_text=CPUINFO,
                            meminfo_text=MEMINFO, lspci_text=LSPCI_AMD,
                            query_vulkan=False, command_runner=runner)
        self.assertFalse(any("vulkaninfo" in call[0] for call in calls))


if __name__ == "__main__":
    unittest.main()
