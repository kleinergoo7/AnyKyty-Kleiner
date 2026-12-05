import os
import stat
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from anykyty_launcher.pkgstream import SELF_MAGIC, discover_package
from anykyty_launcher.relinker import (PrepareError, PrepareOptions,
                                       build_relinker_command, find_relinker,
                                       find_unwrap_helper, prepare_executable)
from tests.support import FakeStream

ELF = b"\x7fELF" + b"\x00" * 64


def write_executable(path: Path, text: str) -> None:
    path.write_text(text, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)


class RelinkerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.helper = self.root / "unwrap_self.py"
        write_executable(self.helper, """#!/usr/bin/env python3
import sys
from pathlib import Path
Path(sys.argv[2]).write_bytes(b'\\x7fELF' + b'\\x00' * 64)
print('unwrapped')
""")
        self.relinker = self.root / "relinker"
        write_executable(self.relinker, """#!/usr/bin/env python3
import sys
from pathlib import Path
out = sys.argv[-1]
Path(out).write_bytes(b'\\x7fELF' + b'\\x00' * 64)
print('relinker ok')
print('modules: ' + sys.argv[sys.argv.index('--sce-module-path') + 1])
""")

    def tearDown(self):
        self.temp.cleanup()

    def package(self, self_executable: bool = False):
        files = {
            "sce_sys/param.json": b'{"titleId":"GAME00000","contentVersion":"01.000.000"}',
            "eboot.bin": (struct.pack("<I", SELF_MAGIC) + b"\x00" * 64
                          if self_executable else ELF),
            "sce_module/lib.prx": ELF,
        }
        return FakeStream(files)

    def options(self, helper: str = "") -> PrepareOptions:
        return PrepareOptions(
            relinker=str(self.relinker),
            output_elf=self.root / "run" / "app.elf",
            workdir=self.root / "work",
            helper=helper,
        )

    def test_command_order(self):
        command = build_relinker_command("/opt/relinker", "/in/eboot.elf", "/out/app.elf",
                                         "/work/inputs", to_intel=True, registry=True,
                                         extra_args=["--function-symbol-roots"])
        self.assertEqual(command[0], "/opt/relinker")
        self.assertIn("--sce-module-path", command)
        self.assertIn("--to-intel", command)
        self.assertIn("--registry", command)
        self.assertEqual(command[-3:-1], ["--", "/in/eboot.elf"])
        self.assertEqual(command[-1], "/out/app.elf")

    def test_prepare_elf_end_to_end_without_full_extraction(self):
        stream = self.package(False)
        scan = discover_package(stream, "example.pkg")
        result = prepare_executable(stream, scan, self.options())
        self.assertTrue(Path(result.app_elf).is_file())
        self.assertEqual(result.modules, ["sce_module/lib.prx"])
        self.assertEqual(stream.extract_calls, ["eboot.bin", "sce_module/lib.prx"])
        self.assertNotIn("sce_sys/param.json", stream.extract_calls)

    def test_self_requires_a_helper(self):
        stream = self.package(True)
        scan = discover_package(stream, "example.pkg")
        with self.assertRaises(PrepareError) as caught:
            prepare_executable(stream, scan, self.options(""))
        self.assertIn("unwrap_self.py", str(caught.exception))

    def test_self_helper_is_invoked(self):
        stream = self.package(True)
        scan = discover_package(stream, "example.pkg")
        result = prepare_executable(stream, scan, self.options(str(self.helper)))
        self.assertTrue(Path(result.app_elf).is_file())

    def test_relinker_failure_is_actionable(self):
        failed = self.root / "failed-relinker"
        write_executable(failed, "#!/usr/bin/env python3\nimport sys\nprint('conversion failed: a module was not found')\nsys.exit(2)\n")
        stream = self.package(False)
        scan = discover_package(stream, "example.pkg")
        options = self.options()
        options.relinker = str(failed)
        with self.assertRaises(PrepareError) as caught:
            prepare_executable(stream, scan, options)
        self.assertIn("exit code 2", str(caught.exception))

    def test_missing_relinker_is_actionable(self):
        stream = self.package(False)
        scan = discover_package(stream, "example.pkg")
        options = self.options()
        options.relinker = str(self.root / "missing-relinker")
        with self.assertRaises(PrepareError) as caught:
            prepare_executable(stream, scan, options)
        self.assertIn("relinker", str(caught.exception).casefold())

    def test_finders(self):
        self.assertEqual(find_relinker(str(self.relinker)), str(self.relinker))
        self.assertEqual(find_unwrap_helper(str(self.helper)), str(self.helper))
        with mock.patch("anykyty_launcher.relinker.shutil.which", return_value=None):
            self.assertEqual(find_relinker("", "", env={}), "")


if __name__ == "__main__":
    unittest.main()
