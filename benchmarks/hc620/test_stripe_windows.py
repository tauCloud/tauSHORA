"""Replay native stripe samples against the measured FUSE and device intervals."""

import copy
import csv
import io
from pathlib import Path
import unittest
from unittest.mock import patch

import s6archive as archive
import s6zoned_report as report
from stripe_windows import StripeWindows

ROOT = Path(archive.__file__).resolve().parents[1] / "results"


def load(layout):
    return list(archive.records(ROOT / f"s6-stripe-{layout}.jsonl.gz"))


def order(layout):
    return [(layout, "shorafs-t1", "group", r) for r in (1, 2, 3)]


class Replay(unittest.TestCase):
    def test_records(self):
        for layout in ("raid10", "raid6"):
            cases = load(layout)
            rows = report.native_reads(cases, order(layout))
            self.assertEqual(len(rows), 27)
            buffer = io.StringIO()
            table = csv.DictWriter(buffer, fieldnames=list(rows[0]), lineterminator="\n")
            table.writeheader()
            table.writerows(rows)
            self.assertEqual(buffer.getvalue(), (ROOT / f"s6-stripe-{layout}.csv").read_text())
            for case in cases:
                reads = {r["phase"]: r for r in rows if r["rep"] == case["rep"]}
                self.assertEqual(reads["seq-read"]["data_read_bytes"], 32 << 20)
                for name in ("randread-qd1", "randread-qd32"):
                    self.assertGreater(reads[name]["cache_hits"], 0)
                    self.assertGreater(reads[name]["member_reads"], 0)

    def test_broken_evidence(self):
        cases = load("raid10")
        for k in ("member_reads", "cached_bytes", "end_ns", "retries"):
            damaged = copy.deepcopy(cases)
            del damaged[0]["reads"][0]["before"][k]
            with self.subTest(field=k), self.assertRaises(RuntimeError):
                report.native_reads(damaged, order("raid10"))
        damaged = copy.deepcopy(cases)
        damaged[-1]["reads"].pop()
        with self.assertRaises(RuntimeError):
            report.native_reads(damaged, order("raid10"))
        damaged = copy.deepcopy(cases)
        damaged[0]["reads"][0]["after"]["member_reads"] = 2**63
        with self.assertRaises(RuntimeError):
            report.native_reads(damaged, order("raid10"))
        cases[0]["after"] = "9" * 64
        with self.assertRaises(RuntimeError):
            report.native_reads(cases, order("raid10"))

    def test_invalid_phase_before_io(self):
        capture = StripeWindows("cli", "socket", ("warm",))
        with patch("subprocess.check_output") as probe:
            with self.assertRaises(RuntimeError), capture.phase("read"):
                self.fail("unplanned workload ran")
            probe.assert_not_called()
        with patch("subprocess.check_output", return_value=b'{"cache_hits":1,"cache_hits":2}'):
            with self.assertRaises(ValueError), capture.phase("warm"):
                self.fail("workload ran after invalid counters")


if __name__ == "__main__":
    unittest.main()
