import os
import stat
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from anykyty_launcher.pkgstream import (SELF_MAGIC, ModuleEntry, PackageScan,
                                        discover_package)
from anykyty_launcher.relinker import (PrepareError, PrepareOptions,
                                       build_relinker_command,
                                       find_folder_executable, find_relinker,
                                       find_unwrap_helper, prepare_executable,
                                       stage_inputs_folder)
from anykyty_launcher.archive import ZarStream
from anykyty_launcher.tool import find_tool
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


    @unittest.skipUnless(find_tool(source_root=str(Path(__file__).resolve().parents[2])),
                         "anykyty-tool is not built")
    def test_zar_prepare_uses_the_shared_reader(self):
        fixture = Path(__file__).resolve().parents[2] / "rust/anykyty-core/tests/fixtures/small.zar"
        stream = ZarStream(fixture)
        scan = discover_package(stream, str(fixture))
        self.assertEqual(scan.selected, "eboot.bin")
        self.assertEqual([module.path for module in scan.modules], ["sce_module/lib.prx"])
        result = prepare_executable(stream, scan, self.options())
        self.assertTrue(Path(result.app_elf).is_file())
        self.assertEqual(result.modules, ["sce_module/lib.prx"])

    def test_prepare_clears_stale_work_trees(self):
        stale_app0 = self.root / "work" / "app0" / "stale.guest.prx"
        stale_inputs = self.root / "work" / "inputs" / "stale.prx"
        stale_app0.parent.mkdir(parents=True)
        stale_inputs.parent.mkdir(parents=True)
        stale_app0.write_bytes(b"stale")
        stale_inputs.write_bytes(b"stale")
        stream = self.package(False)
        scan = discover_package(stream, "example.pkg")
        prepare_executable(stream, scan, self.options())
        self.assertFalse(stale_app0.exists())
        self.assertFalse(stale_inputs.exists())

    def test_unsafe_module_path_is_rejected(self):
        stream = self.package(False)
        scan = PackageScan(selected="eboot.bin",
                           modules=[ModuleEntry("sce_module/../evil.prx", 4, "elf")])
        with self.assertRaises(PrepareError) as caught:
            prepare_executable(stream, scan, self.options())
        self.assertIn("not safe", str(caught.exception))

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

    def test_folder_unwraps_self_executable_and_modules(self):
        game = self.root / "game"
        (game / "sce_module").mkdir(parents=True)
        (game / "Media" / "Modules").mkdir(parents=True)
        (game / "sce_sys").mkdir()
        self_executable = struct.pack("<I", SELF_MAGIC) + b"\x00" * 64
        (game / "eboot.bin").write_bytes(self_executable)
        (game / "sce_module" / "lib.prx").write_bytes(self_executable)
        (game / "Media" / "Modules" / "plugin.prx").write_bytes(ELF)
        (game / "sce_sys" / "param.json").write_text("{}", encoding="utf-8")

        staged = stage_inputs_folder(game, str(self.helper), self.root / "work" / "inputs")

        self.assertEqual(staged.executable.name, "eboot.elf")
        self.assertTrue(staged.executable.read_bytes().startswith(b"\x7fELF"))
        self.assertTrue((self.root / "work" / "inputs" / "sce_module" / "lib.prx")
                        .read_bytes().startswith(b"\x7fELF"))
        self.assertEqual((self.root / "work" / "inputs" / "Media" / "Modules" /
                         "plugin.prx").read_bytes(), ELF)
        self.assertEqual(staged.module_dirs, ["sce_module", "Media/Modules"])
        self.assertEqual(staged.modules, ["sce_module/lib.prx", "Media/Modules/plugin.prx"])
        self.assertEqual(staged.source_root, game)
        self.assertEqual((game / "eboot.bin").read_bytes(), self_executable)
        self.assertEqual((game / "sce_module" / "lib.prx").read_bytes(), self_executable)

    def test_folder_accepts_plain_elf_without_a_helper(self):
        game = self.root / "plain"
        game.mkdir()
        (game / "eboot.bin").write_bytes(ELF)
        staged = stage_inputs_folder(game, "", self.root / "work" / "inputs")
        self.assertEqual(staged.executable.name, "eboot.elf")
        self.assertEqual(staged.executable.read_bytes(), ELF)
        self.assertEqual(staged.modules, [])

    def test_folder_self_needs_the_unwrap_helper(self):
        game = self.root / "self"
        game.mkdir()
        (game / "eboot.bin").write_bytes(struct.pack("<I", SELF_MAGIC) + b"\x00" * 64)
        with self.assertRaises(PrepareError) as caught:
            stage_inputs_folder(game, "", self.root / "work" / "inputs")
        self.assertIn("unwrap_self.py", str(caught.exception))

    def test_folder_finds_executable_inside_app0(self):
        game = self.root / "app0-tree"
        (game / "app0").mkdir(parents=True)
        (game / "app0" / "eboot.bin").write_bytes(ELF)
        self.assertEqual(find_folder_executable(game), (game / "app0" / "eboot.bin").resolve())
        self.assertEqual(find_folder_executable(game / "app0"), (game / "app0" / "eboot.bin").resolve())

    def test_finders(self):
        self.assertEqual(find_relinker(str(self.relinker)), str(self.relinker))
        self.assertEqual(find_unwrap_helper(str(self.helper)), str(self.helper))
        with mock.patch("anykyty_launcher.relinker.shutil.which", return_value=None):
            self.assertEqual(find_relinker("", "", env={}), "")


if __name__ == "__main__":
    unittest.main()
