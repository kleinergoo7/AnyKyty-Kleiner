#!/usr/bin/env python3
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "precache"))
import coverage  # noqa: E402

HEADER = "# kyty pipeline manifest v1\n"


def write(directory, name, body):
    path = Path(directory) / name
    path.write_text(HEADER + body, encoding="utf-8")
    return path


class CoverageTest(unittest.TestCase):
    def test_module_and_pipeline_gap(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = write(tmp, "source.kpm", "M a vs code=1\nM b ps code=2\nP a+b\nP a\n")
            covered = write(tmp, "covered.kpm", "M a vs code=1\nP a\n")
            report = coverage.compare(coverage.parse_manifest(source),
                                      [coverage.parse_manifest(covered)])
            self.assertEqual(report["source"]["modules"], 2)
            self.assertEqual(report["source"]["pipelines"], 2)
            self.assertEqual(report["missing"]["modules"], 1)
            self.assertEqual(report["missing"]["module_ids"], ["b"])
            self.assertEqual(report["missing"]["pipeline_lines"], ["P a+b"])

    def test_complete_coverage(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = write(tmp, "source.kpm", "M a vs code=1\nP a\n")
            covered = write(tmp, "covered.kpm", "M a vs code=1\nP a\n")
            report = coverage.compare(coverage.parse_manifest(source),
                                      [coverage.parse_manifest(covered)])
            self.assertEqual(report["missing"]["modules"], 0)
            self.assertEqual(report["missing"]["pipelines"], 0)

    def test_plan_batches_and_resume(self):
        with tempfile.TemporaryDirectory() as tmp:
            body = "M a vs code=1\nM b ps code=2\n" + "".join(
                f"P v=a p=b n={index}\n" for index in range(5))
            source = write(tmp, "source.kpm", body)
            covered = write(tmp, "covered.kpm", "")
            parsed = coverage.parse_manifest(source)
            report = coverage.compare(parsed, [coverage.parse_manifest(covered)])
            plan = coverage.make_plan(source, parsed, report, 2)
            self.assertEqual(plan["format"], "kyty-coverage-plan 1")
            self.assertEqual(len(plan["batches"]), 3)
            self.assertEqual([len(batch["pipelines"]) for batch in plan["batches"]], [2, 2, 1])
            self.assertEqual(plan["next_batch"], "0001")
            self.assertEqual(plan["batches"][0]["modules"], ["a", "b"])
            flattened = [line for batch in plan["batches"] for line in batch["pipelines"]]
            self.assertEqual(sorted(flattened), sorted(report["missing"]["pipeline_lines"]))
            state = Path(tmp) / "state.json"
            state.write_text(json.dumps({"done": ["0001"]}), encoding="utf-8")
            resumed = coverage.make_plan(source, parsed, report, 2, state)
            self.assertEqual(resumed["batches"][0]["status"], "done")
            self.assertEqual(resumed["next_batch"], "0002")

    def test_rejects_foreign_manifest(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "bad.kpm"
            path.write_text("not a manifest\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                coverage.parse_manifest(path)


if __name__ == "__main__":
    unittest.main()
