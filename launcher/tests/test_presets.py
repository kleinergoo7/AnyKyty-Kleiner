import unittest

from anykyty_launcher.hardware import GpuInfo, HardwareInfo
from anykyty_launcher.presets import (PRESET_NAMES, default_preset_name,
                                      derive_presets, settings_env)


def hardware(vendor="AMD", driver="radv", vram=8192, ram=16384, cores=8,
             classification="Supported", integrated=False, polaris=False,
             extensions=None, features=None, name="Test GPU"):
    extensions = set(extensions or {
        "VK_KHR_fragment_shader_barycentric",
        "VK_EXT_graphics_pipeline_library",
        "VK_KHR_ray_query",
        "VK_KHR_acceleration_structure",
    })
    features = dict(features or {"fragmentShaderBarycentric": True})
    gpu = GpuInfo(vendor=vendor, name=name, driver_name=driver, vram_mb=vram,
                  is_integrated=integrated, is_polaris=polaris,
                  extensions=extensions, features=features, vulkan_api="1.3.0")
    return HardwareInfo(cpu_vendor="AuthenticAMD", cpu_model="Test CPU", cpu_cores=cores,
                        ram_mb=ram, gpus=[gpu], classification=classification,
                        basis=["test"], vulkan_queried=True)


class PresetTests(unittest.TestCase):
    def test_all_presets_present_and_scales_increase(self):
        presets = derive_presets(hardware(), (1920, 1080))
        self.assertEqual(set(presets), set(PRESET_NAMES))
        scales = [presets[name]["resolution_scale"] for name in ("Potato", "Low", "Medium", "High")]
        self.assertEqual(scales, sorted(scales))
        self.assertGreater(presets["High"]["output_width"], presets["Potato"]["output_width"])

    def test_budget_changes_with_hardware(self):
        low = derive_presets(hardware(vram=2048, ram=8192, classification="Experimental"),
                             (1920, 1080))
        high = derive_presets(hardware(vram=16384, ram=32768), (1920, 1080))
        self.assertNotEqual(low["Medium"]["memory_budget_mb"],
                            high["Medium"]["memory_budget_mb"])
        self.assertLess(low["Medium"]["memory_budget_mb"],
                        high["Medium"]["memory_budget_mb"])

    def test_high_and_custom_defer_to_the_runtime_limit(self):
        presets = derive_presets(hardware(vram=16384, ram=32768), (1920, 1080))
        self.assertEqual(presets["High"]["memory_budget_mb"], 0)
        self.assertEqual(presets["Custom"]["memory_budget_mb"], 0)
        self.assertNotIn("KYTY_MEMORY_BUDGET_MB", settings_env(presets["High"]))

    def test_budget_bounded_by_vram_and_ram(self):
        presets = derive_presets(hardware(vram=4096, ram=8192), (1920, 1080))
        for name, settings in presets.items():
            budget = settings["memory_budget_mb"]
            if name in ("High", "Custom"):
                self.assertEqual(budget, 0)
                continue
            self.assertGreaterEqual(budget, 512)
            self.assertLessEqual(budget, 32768)

    def test_default_presets_follow_detected_capability(self):
        self.assertEqual(default_preset_name(hardware(vram=16384, ram=32768)), "High")
        self.assertEqual(default_preset_name(hardware(vram=6144, ram=16384)), "Medium")
        self.assertEqual(default_preset_name(hardware(vram=2048, ram=8192,
                                                       classification="Experimental")), "Low")
        self.assertEqual(default_preset_name(None), "Potato")

    def test_polaris_workaround_is_conditional(self):
        polaris = derive_presets(hardware(polaris=True), (1920, 1080))
        newer = derive_presets(hardware(polaris=False), (1920, 1080))
        self.assertTrue(polaris["High"]["polaris_workaround"])
        self.assertFalse(newer["High"]["polaris_workaround"])
        self.assertIn("KYTY_DEVICE_MEMORY_REPORT", settings_env(polaris["High"]))
        self.assertNotIn("KYTY_DEVICE_MEMORY_REPORT", settings_env(newer["High"]))

    def test_environment_contains_exposed_settings(self):
        settings = derive_presets(hardware(), (1920, 1080))["Medium"]
        env = settings_env(settings)
        self.assertEqual(env["APS5_OUTPUT_RESOLUTION"],
                         f"{settings['output_width']}x{settings['output_height']}")
        self.assertIn("KYTY_MEMORY_BUDGET_MB", env)
        self.assertIn("KYTY_ASYNC_PIPELINES", env)
        self.assertIn("KYTY_COMPILE_WORKERS", env)
        self.assertIn("ANYPS5_UPSCALE", env)
        self.assertTrue(env["KYTY_MEMORY_BUDGET_MB"])

    def test_integrated_gpu_uses_shared_memory_policy(self):
        integrated = derive_presets(hardware(vram=0, ram=16384, integrated=True), (1920, 1080))
        self.assertGreater(integrated["Medium"]["memory_budget_mb"], 512)
        self.assertFalse(integrated["High"]["pipeline_libraries"])


if __name__ == "__main__":
    unittest.main()
