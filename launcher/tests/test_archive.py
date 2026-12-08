import struct
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from anykyty_launcher.archive import (FolderStream, ZarStream, create_save_directories,
                                      find_app0_zar, input_kind, is_zar_file, merge_tree,
                                      open_input_stream, stage_app0_from_folder, stage_sce_sys)
from anykyty_launcher.pkgstream import discover_package
from anykyty_launcher.util import identity_for_input


class FolderStreamTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        (self.root / "app0" / "sce_sys" / "trophy2").mkdir(parents=True)
        (self.root / "app0" / "sce_sys" / "param.json").write_text("{}", encoding="utf-8")
        (self.root / "app0" / "sce_sys" / "trophy2" / "trophy00.ucp").write_bytes(b"trophy")
        (self.root / "app0" / "sce_module").mkdir(parents=True)
        (self.root / "app0" / "sce_module" / "libc.prx").write_bytes(b"\x7fELF" + b"\0" * 8)

    def tearDown(self):
        self.temp.cleanup()

    def test_folder_stream_exposes_directories_and_ranges(self):
        stream = FolderStream(self.root / "app0")
        self.assertEqual(stream.lookup_ci("sce_sys/param.json").size, 2)
        entry = stream.lookup_ci("sce_module/libc.prx")
        self.assertEqual(stream.read(entry.handle, 0, 4), b"\x7fELF")
        self.assertEqual([item.path for item in stream.list_path("sce_module")],
                         ["sce_module/libc.prx"])

    def test_stage_sce_sys_includes_trophy_metadata(self):
        stream = FolderStream(self.root / "app0")
        target = self.root / "run" / "app0"
        count = stage_sce_sys(stream, target)
        self.assertEqual(count, 2)
        self.assertEqual((target / "sce_sys" / "trophy2" / "trophy00.ucp").read_bytes(), b"trophy")

    def test_stage_app0_from_folder_copies_the_tree(self):
        target = self.root / "run" / "app0"
        count = stage_app0_from_folder(self.root, target)
        self.assertGreaterEqual(count, 3)
        self.assertTrue((target / "sce_sys" / "trophy2" / "trophy00.ucp").is_file())
        self.assertTrue((target / "sce_module" / "libc.prx").is_file())

    def test_folder_app0_zar_is_detected_and_not_staged(self):
        source = self.root / "archive-only"
        source.mkdir()
        archive = source / "app0.zar"
        archive.write_bytes(b"archive")
        self.assertEqual(find_app0_zar(source), archive)
        sibling = self.root / "sibling"
        (sibling / "app0").mkdir(parents=True)
        sibling_archive = sibling / "app0.zar"
        sibling_archive.write_bytes(b"archive")
        self.assertEqual(find_app0_zar(sibling / "app0"), sibling_archive)
        target = self.root / "run" / "app0"
        stage_app0_from_folder(source, target)
        self.assertFalse((target / "app0.zar").exists())

    def test_folder_discovery_finds_app_elf_and_bare_eboot(self):
        for name in ("app.elf", "eboot"):
            folder = self.root / name.replace(".", "-")
            folder.mkdir()
            (folder / name).write_bytes(b"\x7fELF" + b"\0" * 8)
            scan = discover_package(FolderStream(folder), str(folder))
            self.assertEqual(scan.selected, name)

    def test_merge_tree_lets_relinker_output_replace_generated_files(self):
        target = self.root / "run" / "app0"
        target.mkdir(parents=True)
        (target / "sce_module").mkdir()
        (target / "sce_module" / "libc.prx").write_bytes(b"original")
        generated = self.root / "work" / "app0" / "sce_module"
        generated.mkdir(parents=True)
        (generated / "libc.prx").write_bytes(b"converted")
        (generated / "libc.prx.guest.prx").write_bytes(b"guest")
        self.assertEqual(merge_tree(self.root / "work" / "app0", target), 2)
        self.assertEqual((target / "sce_module" / "libc.prx").read_bytes(), b"converted")
        self.assertEqual((target / "sce_module" / "libc.prx.guest.prx").read_bytes(), b"guest")



class ZarStreamTests(unittest.TestCase):
    def test_adapter_uses_the_rust_reader_contract(self):
        entries = {
            "entries": [
                {"path": "sce_sys", "is_dir": True, "size": 0},
                {"path": "sce_sys/param.json", "is_dir": False, "size": 2},
                {"path": "sce_sys/trophy2", "is_dir": True, "size": 0},
                {"path": "sce_sys/trophy2/trophy00.ucp", "is_dir": False, "size": 6},
                {"path": "eboot.bin", "is_dir": False, "size": 4},
            ]
        }
        with tempfile.TemporaryDirectory() as temporary:
            archive = Path(temporary) / "anything.zar"
            archive.write_bytes(b"archive")
            with mock.patch("anykyty_launcher.archive.find_tool", return_value="/tool"), \
                 mock.patch("anykyty_launcher.archive.run_json", return_value=entries), \
                 mock.patch("anykyty_launcher.archive.run_bytes", return_value=b"\x7fELF"):
                stream = ZarStream(archive)
                self.assertEqual([item.path for item in stream.list_path("sce_sys")],
                                 ["sce_sys/param.json", "sce_sys/trophy2"])
                param = stream.lookup_ci("SCE_SYS/PARAM.JSON")
                self.assertEqual(param.size, 2)
                self.assertEqual(stream.read(stream.lookup("eboot.bin").handle, 0, 4), b"\x7fELF")


class FolderArchiveRoutingTests(unittest.TestCase):
    def test_archive_only_folder_falls_back_to_app0_zar(self):
        fixture = Path(__file__).resolve().parents[2] / "rust/anykyty-core/tests/fixtures/small.zar"
        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            archive = folder / "app0.zar"
            archive.write_bytes(fixture.read_bytes())
            self.assertFalse(discover_package(FolderStream(folder), str(folder)).selected)
            found = find_app0_zar(folder)
            self.assertEqual(found, archive)
            self.assertEqual(discover_package(ZarStream(found), str(found)).selected, "eboot.bin")


class InputKindTests(unittest.TestCase):
    def test_zar_footer_detection(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "anything.bin"
            footer = bytearray(144)
            struct.pack_into(">I", footer, 136, 0x61BF3A01)
            struct.pack_into(">I", footer, 140, 0x169F52D6)
            path.write_bytes(b"\0" * 32 + bytes(footer))
            self.assertTrue(is_zar_file(path))
            self.assertEqual(input_kind(path), "zar")

    def test_zar_extension_is_detected_without_a_valid_footer(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "renamed.zar"
            path.write_bytes(b"not a zarchive")
            self.assertFalse(is_zar_file(path))
            self.assertEqual(input_kind(path), "zar")

    def test_folder_detection(self):
        with tempfile.TemporaryDirectory() as temporary:
            self.assertEqual(input_kind(Path(temporary)), "folder")
            self.assertIsInstance(open_input_stream(temporary), FolderStream)

    def test_folder_identity_changes_with_the_executable_contents(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "app0" / "sce_module").mkdir(parents=True)
            executable = root / "app0" / "eboot.bin"
            executable.write_bytes(b"\x7fELF one")
            before = identity_for_input(root, "folder")["fingerprint"]
            executable.write_bytes(b"\x7fELF two")
            after = identity_for_input(root, "folder")["fingerprint"]
            self.assertNotEqual(before, after)

    def test_save_directories_are_created(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            create_save_directories(root)
            self.assertTrue((root / "_sd" / "SAVEDATAPlayer").is_dir())
            self.assertTrue((root / "_sd" / "SAVEDATASettingsProfileSettings").is_dir())


if __name__ == "__main__":
    unittest.main()
