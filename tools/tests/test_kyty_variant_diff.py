import io
import json
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
import sys
import tempfile
import unittest


sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import kyty_variant_diff


SHADER = "0123456789abcdef"
OTHER = "fedcba9876543210"


def build(shader=SHADER, static=("00000001",), images=("0000000000000002",), buffers="0000000000000003",
          stage="CS", user_data_count=8, timestamp=100):
    static_words = ",".join(f"{index}:{value}" for index, value in enumerate(static))
    image_keys = ",".join(f"{index}:{value}" for index, value in enumerate(images))
    return (f"[kyty-variant] build stage={stage} shader={shader} module=1111111111111111 "
            f"user_data_count={user_data_count} static=2222222222222222 push_start=2 push_cursor=4 "
            f"buffers={buffers} images=3333333333333333 samplers=4444444444444444 "
            f"linked_code=5555555555555555 table=0 spirv_words=10 static_words=[{static_words}] "
            f"image_keys=[{image_keys}] @{timestamp}")


class KytyVariantDiffTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.before = Path(self.temporary.name) / "before.log"
        self.after = Path(self.temporary.name) / "after.log"

    def tearDown(self):
        self.temporary.cleanup()

    def compare(self, before, after):
        self.before.write_text("\n".join(before) + "\n", encoding="utf-8")
        self.after.write_text("\n".join(after) + "\n", encoding="utf-8")
        return kyty_variant_diff.compare(self.before, self.after)

    def test_reordered_builds_and_duplicates_are_same(self):
        first = build(static=("00000001",), timestamp=1)
        second = build(static=("00000002",), timestamp=2)
        report = self.compare([first, second, first], [second, first])
        self.assertEqual((report["before_build_lines"], report["after_build_lines"]), (3, 2))
        self.assertEqual((report["before_unique_variants"], report["after_unique_variants"]), (2, 2))
        self.assertEqual(report["groups"][0]["status"], "same")
        self.assertEqual(report["groups"][0]["matched_variants"], 2)

    def test_one_changed_variant_reports_indexed_differences(self):
        unchanged = build(static=("00000001",), images=(), buffers="0000000000000001")
        before = build(static=("00000001", "00000002"), images=("0000000000000003",))
        after = build(static=("00000001", "00000004", "00000005"), images=("0000000000000006",))
        row = self.compare([before, unchanged], [unchanged, after])["groups"][0]
        self.assertEqual(row["status"], "different")
        self.assertEqual(row["matched_variants"], 1)
        self.assertEqual(row["static_words"], [
            dict(index=1, before="00000002", after="00000004"),
            dict(index=2, before=None, after="00000005"),
        ])
        self.assertEqual(row["image_keys"], [dict(index=0, before="0000000000000003", after="0000000000000006")])
        self.assertEqual(row["other_key_fields"], [])

    def test_missing_build_is_unobserved(self):
        report = self.compare([build(), build(shader=OTHER)], [build(shader=OTHER)])
        self.assertEqual([row["shader"] for row in report["groups"]], [SHADER, OTHER])
        self.assertEqual(report["groups"][0]["status"], "unobserved")
        self.assertEqual((report["groups"][0]["before_variants"], report["groups"][0]["after_variants"]), (1, 0))
        self.assertEqual(report["groups"][1]["status"], "same")
        self.assertEqual(self.compare([build()], [])["groups"][0]["status"], "unobserved")

    def test_extra_build_and_ambiguous_variants_are_not_paired(self):
        shared = build()
        extra = build(static=("00000002",))
        first = self.compare([shared, extra], [shared])["groups"][0]
        self.assertEqual(first["status"], "unobserved")
        self.assertEqual((len(first["before_only"]), len(first["after_only"])), (1, 0))
        second = self.compare([build(static=("00000001",)), build(static=("00000002",))],
                              [build(static=("00000003",)), build(static=("00000004",))])["groups"][0]
        self.assertEqual(second["status"], "unpaired")
        self.assertEqual((len(second["before_only"]), len(second["after_only"])), (2, 2))

    def test_other_key_change_is_visible_without_indexed_difference(self):
        row = self.compare([build(buffers="0000000000000001")],
                           [build(buffers="0000000000000002")])["groups"][0]
        self.assertEqual(row["status"], "different")
        self.assertEqual(row["static_words"], [])
        self.assertEqual(row["image_keys"], [])
        self.assertEqual(row["other_key_fields"], [dict(field="buffers", before="0000000000000001",
                                                       after="0000000000000002")])

    def test_rejects_level_one_build_record(self):
        self.before.write_text(build().split(" static_words=", 1)[0] + " @100\n", encoding="utf-8")
        self.after.write_text(build() + "\n", encoding="utf-8")
        with redirect_stderr(io.StringIO()) as stderr:
            self.assertEqual(kyty_variant_diff.main([str(self.before), str(self.after)]), 2)
        self.assertIn("KYTY_SHADER_VARIANT_LOG=2", stderr.getvalue())

    def test_cli_json_is_deterministic(self):
        self.compare([build(shader=OTHER), build()], [build(), build(shader=OTHER)])
        first = io.StringIO()
        second = io.StringIO()
        with redirect_stdout(first):
            self.assertEqual(kyty_variant_diff.main([str(self.before), str(self.after)]), 0)
        with redirect_stdout(second):
            self.assertEqual(kyty_variant_diff.main([str(self.before), str(self.after)]), 0)
        self.assertEqual(first.getvalue(), second.getvalue())
        self.assertEqual([row["shader"] for row in json.loads(first.getvalue())["groups"]], [SHADER, OTHER])


if __name__ == "__main__":
    unittest.main()
