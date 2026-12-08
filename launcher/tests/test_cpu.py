import json
import tempfile
import unittest
from pathlib import Path

from anykyty_launcher.cpu import (CpuFeatures, allow_no_avx2, avx2_required,
                                  build_march, detect_features, parse_cpuinfo,
                                  to_intel_requested)

INTEL_CPUINFO = """processor: 0
vendor_id: GenuineIntel
flags: fpu sse sse2 ssse3 sse4_1 sse4_2 avx avx2 fma bmi1 bmi2 clflushopt
"""
AMD_CPUINFO = """processor: 0
vendor_id: AuthenticAMD
flags: fpu sse sse2 ssse3 sse4_1 sse4_2 avx avx2 fma bmi1 bmi2 sse4a clwb
"""


class CpuFeatureTests(unittest.TestCase):
    def test_intel_without_sse4a_needs_conversion(self):
        features = parse_cpuinfo(INTEL_CPUINFO)
        self.assertEqual(features.vendor, "GenuineIntel")
        self.assertTrue(features.avx2)
        self.assertFalse(features.sse4a)
        self.assertTrue(features.needs_intel_conversion)
        self.assertTrue(features.to_intel_requested(env={}))

    def test_amd_with_sse4a_and_clwb_does_not_need_conversion(self):
        features = parse_cpuinfo(AMD_CPUINFO)
        self.assertFalse(features.needs_intel_conversion)
        self.assertFalse(features.to_intel_requested(env={}))

    def test_environment_override_wins(self):
        features = parse_cpuinfo(INTEL_CPUINFO)
        self.assertFalse(features.to_intel_requested(env={"ANYKYTY_TO_INTEL": "0"}))
        amd = parse_cpuinfo(AMD_CPUINFO)
        self.assertTrue(amd.to_intel_requested(env={"ANYKYTY_TO_INTEL": "1"}))

    def test_detect_from_supplied_text_does_not_run_a_tool(self):
        features = detect_features(cpuinfo_text=AMD_CPUINFO)
        self.assertEqual(features, parse_cpuinfo(AMD_CPUINFO))

    def test_avx2_policy_follows_the_build_target(self):
        with tempfile.TemporaryDirectory() as temporary:
            manifest = Path(temporary) / "build-info.json"
            manifest.write_text(json.dumps({"march": "x86-64-v2"}), encoding="utf-8")
            self.assertEqual(build_march(manifest), "x86-64-v2")
            self.assertFalse(avx2_required(build_march(manifest)))
            manifest.write_text(json.dumps({"march": "x86-64-v3"}), encoding="utf-8")
            self.assertTrue(avx2_required(build_march(manifest)))
        self.assertEqual(build_march(Path(temporary) / "missing.json"), "")

    def test_allow_no_avx2_override(self):
        self.assertTrue(allow_no_avx2({"ANYKYTY_ALLOW_NO_AVX2": "1"}))
        self.assertFalse(allow_no_avx2({}))

    def test_constructed_features_are_data_only(self):
        features = CpuFeatures(vendor="GenuineIntel", avx2=True, sse4a=False, clwb=True)
        self.assertTrue(features.needs_intel_conversion)
        self.assertIn("vendor=GenuineIntel", features.describe())


if __name__ == "__main__":
    unittest.main()
