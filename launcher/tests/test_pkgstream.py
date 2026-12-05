import json
import struct
import tempfile
import unittest
from pathlib import Path

from anykyty_launcher.pkgstream import (LIBPKGSTREAM_FILENAME, PkgStream, PkgStreamError, SELF_MAGIC,
                                       TESTED_LIBPKGSTREAM_DATE, TESTED_LIBPKGSTREAM_SHA256,
                                       check_libpkgstream, detect_magic, discover_package,
                                       find_libpkgstream, locate_libpkgstream, parse_sfo)
from anykyty_launcher.util import sha256_file
from tests.support import FakeStream, make_sfo


class PackageTests(unittest.TestCase):
    def setUp(self):
        self.param = json.dumps({
            "titleId": "GAME00000",
            "contentVersion": "01.000.000",
            "localizedParameters": {
                "defaultLanguage": "en-US",
                "en-US": {"titleName": "Example"},
            },
        }).encode()
        self.files = {
            "sce_sys/param.json": self.param,
            "eboot.bin": struct.pack("<I", SELF_MAGIC) + b"\x00" * 64,
            "sce_module/lib.prx": b"\x7fELF" + b"\x00" * 64,
            "data/ignored.dat": b"ignored",
        }

    def test_discovers_metadata_executable_and_modules(self):
        stream = FakeStream(self.files)
        scan = discover_package(stream, "example.pkg")
        self.assertEqual(scan.title_id, "GAME00000")
        self.assertEqual(scan.content_version, "01.000.000")
        self.assertEqual(scan.title_name, "Example")
        self.assertEqual(scan.selected, "eboot.bin")
        self.assertEqual([module.path for module in scan.modules], ["sce_module/lib.prx"])
        self.assertEqual(scan.metadata_source, "sce_sys/param.json")

    def test_case_insensitive_metadata_read(self):
        stream = FakeStream(self.files)
        self.assertIn("GAME00000", stream.read_text("SCE_SYS/PARAM.JSON"))

    def test_falls_back_to_param_sfo(self):
        files = {
            "sce_sys/param.sfo": make_sfo({"TITLE_ID": "GAME00001", "TITLE": "Fallback",
                                           "CONTENT_VERSION": "01.001.000"}),
            "eboot.elf": b"\x7fELF" + b"\x00" * 64,
            "sce_module/a.prx": b"\x7fELF" + b"\x00" * 16,
        }
        scan = discover_package(FakeStream(files), "fallback.pkg")
        self.assertEqual(scan.title_id, "GAME00001")
        self.assertEqual(scan.title_name, "Fallback")
        self.assertEqual(scan.metadata_source, "sce_sys/param.sfo")

    def test_nested_image_layout_is_found(self):
        files = {
            "image0/sce_sys/param.json": self.param,
            "image0/eboot.bin": b"\x7fELF" + b"\x00" * 64,
            "image0/sce_module/lib.prx": b"\x7fELF" + b"\x00" * 16,
        }
        scan = discover_package(FakeStream(files), "nested.pkg")
        self.assertEqual(scan.title_id, "GAME00000")
        self.assertEqual(scan.selected, "image0/eboot.bin")
        self.assertEqual([module.path for module in scan.modules],
                         ["image0/sce_module/lib.prx"])

    def test_missing_executable_is_reported(self):
        stream = FakeStream({"sce_sys/param.json": self.param, "readme.txt": b"x"})
        scan = discover_package(stream, "empty.pkg")
        self.assertEqual(scan.selected, "")
        self.assertTrue(any("No eboot" in warning for warning in scan.warnings))

    def test_magic_detection(self):
        self.assertEqual(detect_magic(b"\x7fELF"), "elf")
        self.assertEqual(detect_magic(struct.pack("<I", SELF_MAGIC)), "self")
        self.assertEqual(detect_magic(b"xxxx"), "unknown")

    def test_sfo_parser(self):
        values = parse_sfo(make_sfo({"TITLE": "Example", "TITLE_ID": "GAME00000"}))
        self.assertEqual(values["TITLE"], "Example")
        self.assertEqual(values["TITLE_ID"], "GAME00000")
        self.assertEqual(parse_sfo(b"bad"), {})

    def test_find_libpkgstream(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / LIBPKGSTREAM_FILENAME
            path.write_bytes(b"not a real library")
            self.assertEqual(find_libpkgstream(str(path)), str(path))
            self.assertEqual(find_libpkgstream("", "", env={}, extra_candidates=[]), "")

    def test_shipped_library_check(self):
        with tempfile.TemporaryDirectory() as temporary:
            library = Path(temporary) / LIBPKGSTREAM_FILENAME
            library.write_bytes(b"shipped runtime library bytes")
            digest = sha256_file(library)
            check = check_libpkgstream(library, digest)
            self.assertTrue(check.ok)
            self.assertTrue(check.matches_expected)
            self.assertFalse(check.matches_tested)
            self.assertIn("audited", check.message)
            mismatch = check_libpkgstream(library, "0" * 64)
            self.assertFalse(mismatch.ok)
            self.assertIn("does not match", mismatch.message)
            missing = check_libpkgstream(Path(temporary) / "missing.so")
            self.assertFalse(missing.ok)
            self.assertIn("incomplete", missing.message)
            env_check = locate_libpkgstream("", "", env={"ANYPS5_PKGSTREAM": str(library)},
                                             expected_sha256=digest)
            self.assertEqual(env_check.path, str(library))
            self.assertTrue(env_check.ok)

    def test_tested_library_metadata(self):
        self.assertEqual(len(TESTED_LIBPKGSTREAM_SHA256), 64)
        self.assertRegex(TESTED_LIBPKGSTREAM_DATE, r"^\d{4}-\d{2}-\d{2}$")

    def test_install_layout_and_override(self):
        with tempfile.TemporaryDirectory() as temporary:
            install = Path(temporary) / "release"
            runtime = install / "runtime"
            runtime.mkdir(parents=True)
            library = runtime / LIBPKGSTREAM_FILENAME
            library.write_bytes(b"shipped runtime library")
            self.assertEqual(find_libpkgstream("", "", env={}, install_root=install),
                             str(library))
            check = locate_libpkgstream("", "", env={}, install_root=install)
            self.assertTrue(check.ok)
            override = locate_libpkgstream("", "", env={"ANYPS5_PKGSTREAM": str(library)},
                                           install_root=Path(temporary) / "elsewhere")
            self.assertEqual(override.path, str(library))
            missing = locate_libpkgstream("", "", env={}, install_root=Path(temporary) / "empty")
            self.assertFalse(missing.ok)
            self.assertIn(f"runtime/{LIBPKGSTREAM_FILENAME}", missing.message)
            broken_override = locate_libpkgstream(
                "", "", env={"ANYPS5_PKGSTREAM": str(Path(temporary) / "broken.so")},
                install_root=install)
            self.assertFalse(broken_override.ok)
            self.assertIn("broken.so", broken_override.message)

    def test_missing_package_is_actionable(self):
        with tempfile.TemporaryDirectory() as temporary:
            library = Path(temporary) / LIBPKGSTREAM_FILENAME
            library.write_bytes(b"not a real library")
            with self.assertRaises(PkgStreamError) as caught:
                PkgStream(library, Path(temporary) / "missing.pkg")
            self.assertIn("does not exist", str(caught.exception))


if __name__ == "__main__":
    unittest.main()
