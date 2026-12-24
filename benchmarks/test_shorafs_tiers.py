#!/usr/bin/env python3
"""Check the mounted T1 comparison and reject incomplete or mismatched evidence."""
import copy
import json
from pathlib import Path
import runpy
import unittest

HERE = Path(__file__).parent
REPORT = runpy.run_path(str(HERE / "shorafs-tier-report.py"))
RESULTS = HERE / "results"


class Tiers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.matrix = [json.loads(row) for row in (RESULTS / "s4-hc620-tiers.jsonl").read_text().splitlines()]

    def test_reproduction(self):
        self.assertEqual(REPORT["summary"](self.matrix), (RESULTS / "s4-hc620-tiers.csv").read_text())

    def test_optimized(self):
        matrix = [json.loads(row) for row in (RESULTS / "s4-hc620-optimized.jsonl").read_text().splitlines()]
        self.assertEqual(REPORT["summary"](matrix), (RESULTS / "s4-hc620-optimized.csv").read_text())
        for field in ("append_calls", "append_batches", "append_bytes", "syncs", "drain_ns", "max_barrier_ns",
                      "filled", "bypass_overwrites", "proactive", "staged", "bypass"):
            rows = copy.deepcopy(matrix)
            rows[2]["counters"][field] = 1 if field == "filled" else 0
            with self.subTest(field=field), self.assertRaises(ValueError):
                REPORT["validate"](rows)
        matrix[0] = self.matrix[0]
        with self.assertRaises(ValueError):
            REPORT["validate"](matrix)

    def test_missing_run(self):
        with self.assertRaises(ValueError):
            REPORT["validate"](self.matrix[:-1])

    def test_bad_trace(self):
        for field in ("elapsed", "samples", "syncs"):
            rows = copy.deepcopy(self.matrix)
            phase = rows[0]["results"]["write4"]
            phase[field] = 0 if field == "elapsed" else phase[field][1:]
            with self.subTest(field=field), self.assertRaises(ValueError):
                REPORT["validate"](rows)

    def test_missing_recovery_or_paths(self):
        for field in ("peak", "remount", "tier_hits", "dirty", "drained", "io", "bypass"):
            rows = copy.deepcopy(self.matrix)
            row = rows[2]
            if field in ("io", "remount"):
                row[field] = []
            else:
                row["counters"][field] = 1 if field == "dirty" else 0
            with self.subTest(field=field), self.assertRaises(ValueError):
                REPORT["validate"](rows)


if __name__ == "__main__":
    unittest.main()
