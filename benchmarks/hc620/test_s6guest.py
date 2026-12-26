"""Offline checks for the disposable S6-B guest and its published smoke results."""
import copy
import csv
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import s6guest as guest
import s6guest_report as report

BASE = Path(__file__).resolve().parents[1] / "results" / "s6-guest"


class Guest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cases = report.read(BASE.with_suffix(".jsonl.gz"))

    def test_guest_guard(self):
        with patch("sys.argv", ["s6guest", "/bin"]), patch("os.geteuid", return_value=1000), \
                patch.object(guest, "run") as run:
            with self.assertRaisesRegex(RuntimeError, "disposable QEMU"):
                guest.main()
            run.assert_not_called()

    def test_random_write_drain_failure(self):
        jobs = guest.matrix.jobs("raid10", "shorafs-t1", 1, smoke=True)
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "payload"
            with path.open("wb") as f:
                f.truncate(guest.SIZE)
            for job in jobs:
                if job["op"] == "randwrite":
                    with patch.object(guest, "run"), patch("os.fdatasync", side_effect=OSError("sync failed")):
                        with self.assertRaisesRegex(OSError, "sync failed"):
                            guest.workload(job, path, Path(d) / "unused")

    def test_cache_removal_and_geometry(self):
        original = next(c for c in self.cases if c["stack"] == "shorafs-t1")
        for key in ("staged", "drained", "tier_writes", "stripe_stage_writes", "slot_writes"):
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                report.case_rows(dict(original, stats=dict(original["stats"], **{key: 0})))
        for key in ("dirty", "failures", "tier_errors", "stripe_stage_used_bytes", "stripe_stage_corrupt"):
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                report.case_rows(dict(original, stats=dict(original["stats"], **{key: 1})))
        with self.assertRaisesRegex(RuntimeError, "readback"):
            report.case_rows(dict(original, after="0" * 64))
        with self.assertRaisesRegex(RuntimeError, "volume"):
            report.case_rows(dict(original, volume=dict(original["volume"], capacity_blocks=0)))

    def test_order_and_post_sync(self):
        case = copy.deepcopy(self.cases[0])
        with self.assertRaisesRegex(RuntimeError, "order"):
            report.case_rows(dict(case, tests=case["tests"][::-1]))
        with self.assertRaisesRegex(RuntimeError, "incomplete"):
            report.case_rows(dict(case, tests=case["tests"][:-1]))
        case["tests"][-1]["post_sync_ms"] = None
        with self.assertRaisesRegex(RuntimeError, "sync timing"):
            report.case_rows(case)

    def test_matrix(self):
        self.assertEqual(len(self.cases), 24)
        text = report.render(self.cases)
        self.assertEqual(text, BASE.with_suffix(".csv").read_text())
        rows = list(csv.DictReader(text.splitlines()))
        self.assertEqual(len(rows), 48)
        self.assertTrue(all(row["rounds"] == "3" for row in rows))
        for invalid in (self.cases[:-1], [*self.cases, self.cases[0]]):
            with self.assertRaises(ValueError):
                report.render(invalid)


if __name__ == "__main__":
    unittest.main()
