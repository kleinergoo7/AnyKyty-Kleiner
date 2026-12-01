import contextlib
import io
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET


sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import lavapipe_validation_report as report


INSERTION = '1854: [Vulkan Loader] INFO | LAYER:   Insert instance layer "VK_LAYER_KHRONOS_validation" (C:\\VulkanSDK\\1.4.350.0\\Bin\\VkLayer_khronos_validation.dll)'
MISSING = 'ERROR: [Loader Message] Code 0 : Layer "VK_LAYER_KHRONOS_validatiox" was not found but was requested by env var VK_INSTANCE_LAYERS!'
RAW_ERROR = '1854: Validation Error: [ VUID-VkDeviceCreateInfo-pProperties-04451 ] | MessageID = 0x3a3b6ca0'


class LavapipeValidationReportTests(unittest.TestCase):
    def execute(self, cases=None, log="", smoke=INSERTION, known=None, test_layer=True):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            junit = directory / "validation.xml"
            test_log = directory / "validation.log"
            smoke_log = directory / "validation-layer-smoke.log"
            summary = directory / "validation-summary.md"
            root = ET.Element("testsuite")
            entries = cases if cases is not None else [{"name": "probe"}]
            for index, entry in enumerate(entries):
                case = ET.SubElement(root, "testcase", name=entry["name"], status=entry.get("status", "run"))
                if entry.get("failure") is not None:
                    ET.SubElement(case, "failure").text = entry["failure"]
                if entry.get("skipped"):
                    ET.SubElement(case, "skipped")
                ET.SubElement(case, "system-out").text = entry.get("out", "")
                stderr = entry.get("err", "")
                if index == 0 and test_layer:
                    stderr += "\n" + INSERTION
                ET.SubElement(case, "system-err").text = stderr
            ET.ElementTree(root).write(junit, encoding="utf-8")
            if log is not None:
                test_log.write_text(log, encoding="utf-8")
            if smoke is not None:
                smoke_log.write_text(smoke, encoding="utf-8")
            arguments = [str(junit), str(test_log), "--layer-smoke", str(smoke_log), "--summary", str(summary)]
            if known is not None:
                known_file = directory / "known.txt"
                known_file.write_text(known, encoding="utf-8")
                arguments += ["--known", str(known_file)]
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                status = report.main(arguments)
            return status, summary.read_text(encoding="utf-8"), output.getvalue()

    def test_clean_passing_case_and_smoke_succeed(self):
        status, summary, output = self.execute([{"name": "probe", "out": "probe passed"}])
        self.assertEqual(status, 0)
        self.assertIn("1 tests passed", summary)
        self.assertIn("0 findings", summary)
        self.assertEqual(output, "")

    def test_real_validation_error_in_passing_stdout_fails(self):
        status, summary, output = self.execute([{"name": "probe", "out": RAW_ERROR}])
        self.assertEqual(status, 1)
        self.assertIn("1 tests passed", summary)
        self.assertIn("VUID-VkDeviceCreateInfo-pProperties-04451", summary)
        self.assertIn("probe fails under the validation layer", output)

    def test_log_only_diagnostic_fails(self):
        for diagnostic in (RAW_ERROR, "Validation Warning: [ VUID-Fixture-00001 ] fixture",
                           "[Vulkan][W][123]: SYNC-HAZARD-WRITE_AFTER_WRITE fixture"):
            with self.subTest(diagnostic=diagnostic):
                status, summary, output = self.execute(log=diagnostic)
                self.assertEqual(status, 1)
                self.assertIn("validation log:", summary)
                self.assertIn("validation log:", output)

    def test_known_junit_diagnostic_repeated_in_log_is_not_a_new_problem(self):
        known = "probe\tVUID-VkDeviceCreateInfo-pProperties-04451\taccepted baseline finding\n"
        case = {"name": "probe", "out": RAW_ERROR}
        status, summary, output = self.execute([case], log=RAW_ERROR, known=known)
        self.assertEqual(status, 0)
        self.assertIn("1 findings (1 known), 0 gate problems", summary)
        self.assertEqual(output, "")
        status, summary, output = self.execute([case], log=RAW_ERROR + " extra log-only detail", known=known)
        self.assertEqual(status, 1)
        self.assertIn("validation log:", summary)
        self.assertIn("validation log:", output)
        status, summary, output = self.execute([case], log=RAW_ERROR + "\n" + RAW_ERROR, known=known)
        self.assertEqual(status, 1)
        self.assertIn("validation log:", summary)
        self.assertIn("validation log:", output)

    def test_passing_stderr_sync_and_unassigned_diagnostics_fail(self):
        diagnostics = "\n".join((
            "Validation Warning: [ SYNC-HAZARD-WRITE_AFTER_WRITE ] image write after write",
            "Validation Error: [ UNASSIGNED-Device address out of bounds ] invalid address",
            "[Vulkan][E][123]: VUID-VkImageViewCreateInfo-image-01003 invalid image",
            "VUID-VkDeviceCreateInfo-pProperties-04451 (ERROR / SPEC): msgNum: 1",
        ))
        status, summary, output = self.execute([{"name": "probe", "err": diagnostics}])
        self.assertEqual(status, 1)
        for identifier in ("SYNC-HAZARD-WRITE_AFTER_WRITE", "UNASSIGNED-Device address out of bounds",
                           "VUID-VkImageViewCreateInfo-image-01003", "VUID-VkDeviceCreateInfo-pProperties-04451"):
            self.assertIn(identifier, summary)
        self.assertEqual(output.count("probe fails under the validation layer"), 4)

    def test_other_bracketed_validation_ids_fail(self):
        diagnostics = "\n".join((
            "Validation Error: [ Undefined-Value-ShaderFragmentOutputMismatch ] invalid interface",
            "Validation Performance Warning: [ BestPractices-vkBindBufferMemory-small-dedicated-allocation ] inefficient allocation",
            "Validation Warning: [ WARNING-Shader-OutputNotConsumed ] unused output",
            "Validation Error: [ SubmitValidation-WaitEvents-WrongQueue ] wrong queue",
        ))
        status, summary, _ = self.execute([{"name": "probe", "err": diagnostics}])
        self.assertEqual(status, 1)
        for identifier in ("Undefined-Value-ShaderFragmentOutputMismatch",
                           "BestPractices-vkBindBufferMemory-small-dedicated-allocation",
                           "WARNING-Shader-OutputNotConsumed", "SubmitValidation-WaitEvents-WrongQueue"):
            self.assertIn(identifier, summary)

    def test_deprecated_sync_setting_warning_fails(self):
        warning = ("Validation Warning: [ VALIDATION-SETTINGS ] | MessageID = 0x7f1922d7\n"
                   "vkCreateInstance(): Application is using deprecated enables (VK_LAYER_ENABLES) layer settings.")
        status, summary, _ = self.execute([{"name": "probe", "err": warning}])
        self.assertEqual(status, 1)
        self.assertIn("VALIDATION-SETTINGS", summary)

    def test_vulkan_callback_without_message_id_fails(self):
        warning = "[Vulkan][W][123]: synthetic warning without identifier"
        for location in ("out", "err", "log", "smoke"):
            with self.subTest(location=location):
                case = {"name": "probe"}
                log = ""
                smoke = INSERTION
                if location in ("out", "err"):
                    case[location] = warning
                elif location == "log":
                    log = warning
                else:
                    smoke += "\n" + warning
                status, summary, output = self.execute([case], log=log, smoke=smoke)
                self.assertEqual(status, 1)
                self.assertIn("Vulkan diagnostic lacks message id", summary)
                self.assertIn("Vulkan diagnostic lacks message id", output)

    def test_echoed_identifiers_without_validation_messages_do_not_fail(self):
        echoed = "\n".join((
            "environment: VK_INSTANCE_LAYERS=VUID-Fake-Configuration",
            "expected id: SYNC-HAZARD-Fake",
            "config value: UNASSIGNED-Fake-Configuration",
            "The Vulkan spec states: https://docs.vulkan.org/spec/latest/#VUID-VkDeviceCreateInfo-pProperties-04451",
        ))
        status, summary, _ = self.execute([{"name": "probe", "out": echoed, "err": echoed}])
        self.assertEqual(status, 0)
        self.assertIn("0 findings", summary)

    def test_known_validation_is_exact_by_test_and_identifier(self):
        known = "probe\tVUID-VkDeviceCreateInfo-pProperties-04451\taccepted baseline finding\n"
        status, summary, _ = self.execute([{"name": "probe", "out": RAW_ERROR}], known=known)
        self.assertEqual(status, 0)
        self.assertIn("1 known", summary)
        for name, error in (("other", RAW_ERROR),
                            ("probe", "Validation Error: [ VUID-Other-00001 ] | MessageID = 0x1")):
            with self.subTest(name=name, error=error):
                status, summary, _ = self.execute([{"name": name, "out": error}], known=known)
                self.assertEqual(status, 1)
                self.assertIn("0 known", summary)

    def test_known_id_can_account_for_failed_case_without_masking_other_ids(self):
        known = "probe\tVUID-VkDeviceCreateInfo-pProperties-04451\taccepted baseline finding\n"
        case = {"name": "probe", "failure": "validation failed", "out": RAW_ERROR}
        status, summary, _ = self.execute([case], known=known)
        self.assertEqual(status, 1)
        self.assertIn("1 known", summary)
        self.assertIn("CTest testcase failed", summary)
        case["err"] = "Validation Error: [ VUID-Other-00001 ] new finding"
        status, summary, _ = self.execute([case], known=known)
        self.assertEqual(status, 1)
        self.assertIn("VUID-Other-00001", summary)

    def test_legacy_known_entry_is_informational_for_failure_without_id(self):
        known = "probe\tpreexisting failure without validation id\n"
        status, summary, _ = self.execute([{"name": "probe", "failure": "failure text"}], known=known)
        self.assertEqual(status, 1)
        self.assertIn("1 known", summary)
        status, _, _ = self.execute([{"name": "probe", "out": RAW_ERROR}], known=known)
        self.assertEqual(status, 1)

    def test_missing_layer_warning_in_junit_channels_or_log_fails(self):
        for location in ("out", "err", "log"):
            with self.subTest(location=location):
                case = {"name": "probe"}
                log = ""
                if location == "log":
                    log = MISSING
                else:
                    case[location] = MISSING
                status, summary, _ = self.execute([case], log=log)
                self.assertEqual(status, 1)
                self.assertIn("validation layer missing", summary)

    def test_smoke_requires_loader_insertion_and_no_missing_warning(self):
        for smoke in (None, "VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation",
                      'echo Insert instance layer "VK_LAYER_KHRONOS_validation"',
                      INSERTION + "\n" + MISSING):
            with self.subTest(smoke=smoke):
                status, summary, _ = self.execute(smoke=smoke)
                self.assertEqual(status, 1)
                self.assertIn("Gate problems", summary)

    def test_smoke_accepts_documented_linux_loader_insertion_format(self):
        linux = "[Vulkan Loader] INFO | LAYER : Insert instance layer VK_LAYER_KHRONOS_validation (libVkLayer_khronos_validation.so)"
        status, _, _ = self.execute(smoke=linux)
        self.assertEqual(status, 0)

    def test_smoke_accepts_loader_line_without_process_prefix(self):
        linux = 'INFO | LAYER: Insert instance layer "VK_LAYER_KHRONOS_validation" (libVkLayer_khronos_validation.so)'
        status, _, _ = self.execute(smoke=linux)
        self.assertEqual(status, 0)

    def test_smoke_validation_diagnostic_fails(self):
        status, summary, _ = self.execute(smoke=INSERTION + "\n" + RAW_ERROR)
        self.assertEqual(status, 1)
        self.assertIn("validation layer smoke log: VUID-VkDeviceCreateInfo-pProperties-04451", summary)

    def test_testcase_loader_insertion_is_required(self):
        status, summary, _ = self.execute([{"name": "probe", "out": "probe passed"}], test_layer=False)
        self.assertEqual(status, 1)
        self.assertIn("JUnit testcase output lacks Vulkan loader insertion", summary)

    def test_disabled_case_is_not_counted_as_passed(self):
        cases = [{"name": "disabled", "status": "disabled"}, {"name": "probe", "err": INSERTION}]
        status, summary, _ = self.execute(cases, test_layer=False)
        self.assertEqual(status, 0)
        self.assertIn("1 tests passed, 1 skipped", summary)

    def test_missing_validation_log_and_truncated_junit_fail(self):
        status, summary, _ = self.execute(log=None)
        self.assertEqual(status, 1)
        self.assertIn("validation log", summary)
        truncated = "[This part of the test output was removed since it exceeds the threshold of 1024 bytes.]"
        status, summary, _ = self.execute([{"name": "probe", "out": truncated}])
        self.assertEqual(status, 1)
        self.assertIn("JUnit output was truncated", summary)

    def test_empty_junit_fails(self):
        status, summary, _ = self.execute([])
        self.assertEqual(status, 1)
        self.assertIn("no testcases", summary)

    def test_real_ctest_junit_captures_passing_stderr_diagnostic(self):
        if shutil.which("ctest") is None:
            self.skipTest("CTest is required to write a real JUnit report")
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            program = directory / "probe.py"
            program.write_text(f"import sys\nprint({INSERTION!r})\nprint('x' * 12000)\nprint({RAW_ERROR!r}, file=sys.stderr)\n",
                               encoding="utf-8")
            (directory / "CTestTestfile.cmake").write_text(
                f'add_test(probe "{Path(sys.executable).as_posix()}" "{program.as_posix()}")\n',
                encoding="utf-8")
            junit = directory / "validation.xml"
            log = directory / "validation.log"
            smoke = directory / "smoke.log"
            summary = directory / "summary.md"
            smoke.write_text(INSERTION, encoding="utf-8")
            result = subprocess.run(["ctest", "--test-dir", str(directory), "--output-junit", str(junit),
                                     "--output-log", str(log), "--test-output-size-passed", "0",
                                     "--test-output-size-failed", "0"],
                                    capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            root = ET.parse(junit).getroot()
            case = next(root.iter("testcase"))
            self.assertIsNone(case.find("failure"))
            self.assertIn(RAW_ERROR, case.findtext("system-out") or "")
            self.assertIn("x" * 12000, case.findtext("system-out") or "")
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                status = report.main([str(junit), str(log), "--layer-smoke", str(smoke),
                                      "--summary", str(summary)])
            self.assertEqual(status, 1)
            self.assertIn("VUID-VkDeviceCreateInfo-pProperties-04451", summary.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
