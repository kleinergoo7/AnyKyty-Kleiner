import json
import os
import tempfile
import unittest
from pathlib import Path

from anykyty_launcher.config import (AppConfig, ConfigError, ConfigStore, Profile,
                                     default_data_dir, make_profile_key)


class ConfigTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)

    def tearDown(self):
        self.temp.cleanup()

    def test_default_data_dir_xdg(self):
        env = {"HOME": "/home/example", "XDG_DATA_HOME": "/tmp/xdg"}
        self.assertEqual(default_data_dir(env), Path("/tmp/xdg/AnyKytyLauncher"))
        env = {"HOME": "/home/example"}
        self.assertEqual(default_data_dir(env), Path("/home/example/.local/share/AnyKytyLauncher"))

    def test_profile_key_is_stable_and_separates_games(self):
        first = make_profile_key("GAME00000", "01.000.000", "a" * 64)
        same = make_profile_key("GAME00000", "01.000.000", "a" * 64)
        other = make_profile_key("GAME00001", "01.000.000", "b" * 64)
        self.assertEqual(first, same)
        self.assertNotEqual(first, other)
        self.assertNotIn("..", first)
        self.assertNotIn("/", first)

    def test_profile_key_handles_missing_metadata(self):
        key = make_profile_key("", "", "c" * 64)
        self.assertTrue(key)
        self.assertNotIn("..", key)
        self.assertNotIn("/", key)

    def test_app_config_round_trip(self):
        store = ConfigStore(self.root)
        config = AppConfig(data_dir=str(self.root), relinker_path="/opt/relinker",
                           libraries_path="/opt/libs", allow_untested=True)
        store.save_app_config(config)
        loaded = store.load_app_config()
        self.assertEqual(loaded.relinker_path, "/opt/relinker")
        self.assertTrue(loaded.allow_untested)
        self.assertEqual(loaded.data_dir, str(self.root))

    def test_profile_round_trip(self):
        store = ConfigStore(self.root)
        identity = {"size": 123, "mtime_ns": 456, "fingerprint": "f" * 64}
        profile = store.create_profile("/games/example.pkg", identity,
                                       {"title_id": "GAME00000",
                                        "content_version": "01.000.000",
                                        "title_name": "Example",
                                        "candidates": []})
        store.ensure_profile_dirs(profile.key)
        store.save_profile(profile)
        loaded = store.load_profile(profile.key)
        self.assertIsNotNone(loaded)
        self.assertEqual(loaded.title_id, "GAME00000")
        self.assertEqual(loaded.package_path, "/games/example.pkg")
        self.assertEqual(loaded.settings["preset"], "Medium")

    def test_corrupt_config_is_preserved(self):
        store = ConfigStore(self.root)
        store.data_dir.mkdir(parents=True, exist_ok=True)
        store.app_path.write_text("{not json", encoding="utf-8")
        with self.assertRaises(ConfigError):
            store.load_app_config()
        self.assertEqual(store.app_path.read_text(encoding="utf-8"), "{not json")

    def test_old_profiles_infer_folder_and_zar_input_kinds(self):
        folder = Profile(key="old", package_path=str(self.root)).to_dict()
        folder.pop("input_kind")
        self.assertEqual(Profile.from_dict(folder).input_kind, "folder")
        archive = Profile(key="old", package_path=str(self.root / "app0.zar")).to_dict()
        archive.pop("input_kind")
        self.assertEqual(Profile.from_dict(archive).input_kind, "zar")
        empty = Profile(key="old", package_path="").to_dict()
        empty.pop("input_kind")
        self.assertEqual(Profile.from_dict(empty).input_kind, "pkg")

    def test_profile_directories_are_separate(self):
        store = ConfigStore(self.root)
        self.assertNotEqual(store.profile_dir("a"), store.profile_dir("b"))
        store.ensure_profile_dirs("a")
        store.ensure_profile_dirs("b")
        self.assertTrue(store.run_dir("a").is_dir())
        self.assertTrue(store.run_dir("b").is_dir())
        self.assertNotEqual(store.run_dir("a"), store.run_dir("b"))


if __name__ == "__main__":
    unittest.main()
