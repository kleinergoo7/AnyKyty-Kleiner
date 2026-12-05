import unittest

from anykyty_launcher.presets import DEFAULT_SETTINGS
from anykyty_launcher.validation import (ValidationError, parse_env_lines,
                                          validate_advanced, validate_env_name,
                                          validate_settings)


class ValidationTests(unittest.TestCase):
    def test_default_settings_validate(self):
        result = validate_settings(dict(DEFAULT_SETTINGS))
        self.assertEqual(result["preset"], "Medium")
        self.assertEqual(result["memory_budget_mb"], 0)  # automatic

    def test_bad_preset_rejected(self):
        with self.assertRaises(ValidationError):
            validate_settings({"preset": "Ultra"})

    def test_resolution_must_be_even_and_in_range(self):
        bad = dict(DEFAULT_SETTINGS, output_width=1601, output_height=900)
        with self.assertRaises(ValidationError):
            validate_settings(bad)
        bad = dict(DEFAULT_SETTINGS, output_width=100, output_height=100)
        with self.assertRaises(ValidationError):
            validate_settings(bad)

    def test_environment_lines(self):
        values = parse_env_lines("A=1\n# comment\nB=two words\n")
        self.assertEqual(values, {"A": "1", "B": "two words"})
        with self.assertRaises(ValidationError):
            parse_env_lines("not-an-assignment")
        with self.assertRaises(ValidationError):
            parse_env_lines("BAD-NAME=1")
        with self.assertRaises(ValidationError):
            validate_env_name("1ABC")

    def test_env_value_rejects_line_breaks(self):
        with self.assertRaises(ValidationError):
            parse_env_lines("A=line\nbreak")

    def test_launch_command_placeholders(self):
        advanced = validate_advanced({"launch_command": "gamemoderun {app_elf}", "env": {"A": "1"}})
        self.assertEqual(advanced["launch_command"], "gamemoderun {app_elf}")
        with self.assertRaises(ValidationError):
            validate_advanced({"launch_command": "x {unknown}"})

    def test_numeric_ranges(self):
        for key, value in (("memory_budget_mb", 128), ("compile_workers", 99),
                           ("resolution_scale", 2.0), ("async_pipelines", 3)):
            with self.subTest(key=key):
                with self.assertRaises(ValidationError):
                    validate_settings(dict(DEFAULT_SETTINGS, **{key: value}))


if __name__ == "__main__":
    unittest.main()
