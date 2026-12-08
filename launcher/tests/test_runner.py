import json
import os
import struct
import tempfile
import unittest
from pathlib import Path

from anykyty_launcher.config import AppConfig, ConfigStore
from anykyty_launcher.pkgstream import LIBPKGSTREAM_FILENAME
from anykyty_launcher.runner import (CacheResetError, LaunchError, build_input_ini,
                                     build_launch_context, cache_summary, collect_fps,
                                     reset_cache)
from anykyty_launcher.presets import derive_presets


class RunnerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.store = ConfigStore(self.root)
        self.package = self.root / "example.pkg"
        self.package.write_bytes(b"FPKG" + b"\x00" * 128)
        self.lib = self.root / LIBPKGSTREAM_FILENAME
        self.lib.write_bytes(b"library")
        self.libraries = self.root / "libraries"
        self.libraries.mkdir()
        (self.libraries / "libc.prx").write_bytes(b"prx")
        identity = {"size": self.package.stat().st_size, "mtime_ns": 0, "fingerprint": "a" * 64}
        self.profile = self.store.create_profile(self.package, identity, {
            "title_id": "GAME00000", "content_version": "01.000.000",
            "title_name": "Example",
        })
        self.store.ensure_profile_dirs(self.profile.key)
        self.run_dir = self.store.run_dir(self.profile.key)
        (self.run_dir / "app.elf").write_bytes(b"\x7fELF" + b"\x00" * 64)
        self.profile.prepared = {
            "app_elf": str(self.run_dir / "app.elf"),
            "run_dir": str(self.run_dir),
            "prepared_at": "20260101-000000",
        }
        self.config = AppConfig(data_dir=str(self.root), libpkgstream_path=str(self.lib),
                                libraries_path=str(self.libraries))
        self.settings = derive_presets(None, (1920, 1080))["Medium"]

    def tearDown(self):
        self.temp.cleanup()

    def test_launch_environment_uses_package_streaming(self):
        context = build_launch_context(self.profile, self.config, None, self.settings)
        self.assertEqual(context.command, [str(self.run_dir / "app.elf")])
        self.assertEqual(context.env["ANYPS5_PKG"], str(self.package))
        self.assertEqual(context.env["ANYPS5_PKGSTREAM"], str(self.lib))
        self.assertEqual(context.env["ANYPS5_INPUT_CONFIG"], str(self.run_dir / "anyps5-input.ini"))
        self.assertEqual(context.cwd, str(self.run_dir))
        self.assertTrue((self.run_dir / "libs").is_symlink())
        self.assertTrue(Path(context.input_path).is_file())

    def test_zar_input_launch_environment(self):
        archive = self.root / "anything.zar"
        archive.write_bytes(b"\0" * 32)
        self.profile.input_kind = "zar"
        self.profile.package_path = str(archive)
        self.config.libpkgstream_path = ""
        context = build_launch_context(self.profile, self.config, None, self.settings)
        self.assertEqual(context.input_kind, "zar")
        self.assertEqual(context.env["ANYPS5_APP0_ZAR"], str(archive))
        self.assertNotIn("ANYPS5_PKG", context.env)
        self.assertNotIn("ANYPS5_APP0_ZAR_NONE", context.env)

    def test_folder_input_launch_environment(self):
        folder = self.root / "game"
        folder.mkdir()
        self.profile.input_kind = "folder"
        self.profile.package_path = str(folder)
        self.config.libpkgstream_path = ""
        context = build_launch_context(self.profile, self.config, None, self.settings)
        self.assertEqual(context.input_kind, "folder")
        self.assertNotIn("ANYPS5_PKG", context.env)
        self.assertNotIn("ANYPS5_APP0_ZAR", context.env)
        self.assertEqual(context.env["ANYPS5_APP0_ZAR_NONE"], "1")

    def test_folder_with_app0_zar_uses_the_archive(self):
        folder = self.root / "game-with-archive"
        (folder / "app0").mkdir(parents=True)
        (folder / "app0" / "eboot.bin").write_bytes(b"\x7fELF")
        archive = folder / "app0.zar"
        footer = bytearray(144)
        struct.pack_into(">I", footer, 136, 0x61BF3A01)
        struct.pack_into(">I", footer, 140, 0x169F52D6)
        archive.write_bytes(b"\0" * 32 + bytes(footer))
        self.profile.input_kind = "folder"
        self.profile.package_path = str(folder)
        self.config.libpkgstream_path = ""
        context = build_launch_context(self.profile, self.config, None, self.settings)
        self.assertEqual(context.env["ANYPS5_APP0_ZAR"], str(archive))
        self.assertNotIn("ANYPS5_APP0_ZAR_NONE", context.env)

    def test_custom_launch_command_placeholders(self):
        self.profile.advanced = {
            "launch_command": "env TEST=1 {app_elf}",
            "extra_args": "--demo",
            "env": {"CUSTOM": "value"},
        }
        context = build_launch_context(self.profile, self.config, None, self.settings)
        self.assertEqual(context.command, ["env", "TEST=1", str(self.run_dir / "app.elf"), "--demo"])
        self.assertEqual(context.env["CUSTOM"], "value")

    def test_libpkgstream_hash_mismatch_blocks_launch(self):
        self.config.libpkgstream_sha256 = "0" * 64
        with self.assertRaises(LaunchError) as caught:
            build_launch_context(self.profile, self.config, None, self.settings)
        self.assertIn("SHA-256", str(caught.exception))

    def test_missing_package_blocks_launch(self):
        self.profile.package_path = str(self.root / "missing.pkg")
        with self.assertRaises(LaunchError) as caught:
            build_launch_context(self.profile, self.config, None, self.settings)
        self.assertIn("missing", str(caught.exception).casefold())

    def test_missing_libraries_is_actionable(self):
        self.config.libraries_path = str(self.root / "missing")
        with self.assertRaises(LaunchError) as caught:
            build_launch_context(self.profile, self.config, None, self.settings)
        self.assertIn("libraries", str(caught.exception).casefold())

    def test_input_mapping(self):
        text = build_input_ini({"left_deadzone": 5, "right_deadzone": 6,
                                "mouse_sensitivity": 2.0, "swap_confirm_cancel": True})
        self.assertIn("LeftStickDeadzone = 5", text)
        self.assertIn("RightStickDeadzone = 6", text)
        self.assertIn("MouseSensitivity = 2.00", text)
        self.assertIn("Cross = KEY:C", text)
        self.assertIn("Circle = KEY:Return", text)

    def test_cache_reset_only_removes_known_caches(self):
        cache = self.run_dir / "_PipelineCache"
        cache.mkdir()
        (cache / "shader.bin").write_bytes(b"cache")
        user = self.run_dir / "saved-game.dat"
        user.write_bytes(b"user data")
        rows = cache_summary(self.profile)
        self.assertTrue(any(row["exists"] for row in rows))
        with self.assertRaises(CacheResetError):
            reset_cache(self.profile, False)
        self.assertTrue(cache.exists())
        messages = reset_cache(self.profile, True)
        self.assertFalse(cache.exists())
        self.assertTrue(user.exists())
        self.assertTrue(messages)

    def test_cache_reset_refuses_symlink(self):
        target = self.root / "outside"
        target.mkdir()
        (target / "keep.txt").write_text("keep", encoding="utf-8")
        os.symlink(target, self.run_dir / "_PipelineCache", target_is_directory=True)
        with self.assertRaises(CacheResetError):
            reset_cache(self.profile, True)
        self.assertTrue((target / "keep.txt").is_file())

    def test_collect_fps_separates_rendered_and_presentation(self):
        report = {
            "run": {"framesPresented": 60, "averageFps": 60.0, "fpsWindowSeconds": 1.0,
                    "stage": "presents"},
            "game": {"titleId": "GAME00000"},
            "shaders": {"compiled": 4, "failed": 0},
        }
        (self.run_dir / "anyps5-report.json").write_text(json.dumps(report), encoding="utf-8")
        profile_dir = self.run_dir / "_FrameProfile" / "20260101-000000"
        profile_dir.mkdir(parents=True)
        (profile_dir / "summary.json").write_text(json.dumps({
            "fps": 30.0, "frames": 300, "seconds": 10.0,
            "rendering": {"status": "no_failures_observed"},
        }), encoding="utf-8")
        bundle = collect_fps(self.profile, self.config)
        self.assertAlmostEqual(bundle.rendered.rendered_fps, 30.0)
        self.assertAlmostEqual(bundle.presentation.presentation_fps, 60.0)
        self.assertIn("Rendered FPS", bundle.line())
        self.assertIn("Presentation FPS", bundle.line())


if __name__ == "__main__":
    unittest.main()
