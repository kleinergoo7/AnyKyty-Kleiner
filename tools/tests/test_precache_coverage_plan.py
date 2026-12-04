#!/usr/bin/env python3
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "precache"))
import coverage  # noqa: E402
import coverage_plan  # noqa: E402

HEADER = "# kyty pipeline manifest v1\n"


def write(directory, name, body):
    path = Path(directory) / name
    path.write_text(HEADER + body, encoding="utf-8")
    return path


class CoveragePlanTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        body = "M a vs code=1\nM b ps code=2\n" + "".join(
            f"P v=a p=b n={index}\n" for index in range(5))
        self.source = write(self.tmp.name, "source.kpm", body)
        self.parsed = coverage.parse_manifest(self.source)
        report = coverage.compare(self.parsed, [])
        self.plan = coverage.make_plan(self.source, self.parsed, report, 2)

    def test_valid_plan(self):
        errors = coverage_plan.verify(self.plan, self.source)
        self.assertEqual(errors, [])
        self.assertEqual(coverage_plan.next_pending(self.plan)["id"], "0001")

    def test_tampered_hash_and_modules(self):
        plan = json.loads(json.dumps(self.plan))
        plan["batches"][0]["pipelines"][0] = "P v=a p=b n=9"
        plan["batches"][1]["modules"] = ["nope"]
        errors = coverage_plan.verify(plan, self.source)
        self.assertTrue(any("sha256 mismatch" in error for error in errors))
        self.assertTrue(any("unknown module" in error for error in errors))

    def test_advance_and_resume(self):
        state = Path(self.tmp.name) / "state.json"
        coverage_plan.advance(self.plan, state, "0001")
        self.assertEqual(json.loads(state.read_text())["done"], ["0001"])
        report = coverage.compare(self.parsed, [])
        resumed = coverage.make_plan(self.source, self.parsed, report, 2, state)
        self.assertEqual(resumed["next_batch"], "0002")
        self.assertEqual(coverage_plan.verify(resumed, self.source), [])

    def test_resume_hash_mismatch_reopens_batch(self):
        state = Path(self.tmp.name) / "state.json"
        coverage_plan.advance(self.plan, state, "0001")
        data = json.loads(state.read_text())
        data["done_hashes"]["0001"] = "0" * 64
        state.write_text(json.dumps(data))
        report = coverage.compare(self.parsed, [])
        resumed = coverage.make_plan(self.source, self.parsed, report, 2, state)
        self.assertEqual(resumed["next_batch"], "0001")
        errors = coverage_plan.verify(resumed, self.source)
        self.assertEqual(errors, [])

    def test_advance_does_not_recertify_stale_batch(self):
        state = Path(self.tmp.name) / "state.json"
        state.write_text(json.dumps({"done": ["0001"], "done_hashes": {"0001": "0" * 64}}))
        result = coverage_plan.advance(self.plan, state, "0002")
        self.assertEqual(result["done"], ["0002"])
        self.assertNotIn("0001", result["done_hashes"])

    def test_done_status_requires_hash(self):
        plan = json.loads(json.dumps(self.plan))
        plan["batches"][0]["status"] = "done"
        plan["done"] = ["0001"]
        plan["next_batch"] = "0002"
        self.assertTrue(any("hash does not match" in error for error in coverage_plan.verify(plan, self.source)))

    def test_duplicate_and_bad_next(self):
        plan = json.loads(json.dumps(self.plan))
        plan["batches"][1]["pipelines"].append(plan["batches"][0]["pipelines"][0])
        plan["next_batch"] = "9999"
        errors = coverage_plan.verify(plan, self.source)
        self.assertTrue(any("duplicate pipeline" in error for error in errors))
        self.assertTrue(any("next_batch" in error for error in errors))


if __name__ == "__main__":
    unittest.main()
