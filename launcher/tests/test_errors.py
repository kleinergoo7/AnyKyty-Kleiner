import os
import signal
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from anykyty_launcher.cpu import CpuFeatures
from anykyty_launcher.errors import decode_status, write_summary


class ErrorSummaryTests(unittest.TestCase):
    def test_decodes_illegal_instruction(self):
        status, meaning = decode_status(-1073741795)
        self.assertEqual(status, 0xC000001D)
        self.assertIn("illegal instruction", meaning)

    @unittest.skipIf(os.name == "nt", "signals are a POSIX exit convention")
    def test_decodes_posix_signals(self):
        status, meaning = decode_status(-signal.SIGSEGV)
        self.assertEqual(status, 128 + signal.SIGSEGV)
        self.assertIn("SIGSEGV", meaning)

    @unittest.skipIf(os.name == "nt", "signals are a POSIX exit convention")
    def test_signal_exit_uses_the_local_fallback(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "run.log").write_text("fatal\n", encoding="utf-8")
            cpu = CpuFeatures(vendor="AuthenticAMD", avx2=True, sse4a=True, clwb=True)
            with mock.patch("anykyty_launcher.errors.find_tool", return_value="/tool") as find:
                summary = write_summary(root, -signal.SIGSEGV, False, cpu)
            find.assert_not_called()
            self.assertIn("SIGSEGV", summary.message)
            self.assertTrue((root / "error.log").is_file())

    def test_fallback_writes_summary_and_last_log_line(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            run_log = root / "run.log"
            run_log.write_text("first\nFATAL: unhandled exception 0xc000001d\n", encoding="utf-8")
            cpu = CpuFeatures(vendor="GenuineIntel", avx2=True, sse4a=False, clwb=True)

            with mock.patch("anykyty_launcher.errors.find_tool", return_value=""):
                summary = write_summary(
                    root, -1073741795, True, cpu,
                    run_log=run_log,
                    console_log=root / "console.log",
                    prepare_log=root / "prepare.log",
                    build_info=root / "build-info.json",
                )

            text = summary.path.read_text(encoding="utf-8")
            self.assertIn("0xC000001D", text)
            self.assertIn("illegal instruction", text)
            self.assertIn("vendor=GenuineIntel", text)
            self.assertIn("FATAL: unhandled exception 0xc000001d", summary.message)
            self.assertIn("error.log", summary.message)


if __name__ == "__main__":
    unittest.main()
