"""Replay a real nine-window QEMU smoke record and exercise rejection paths."""

import argparse
from copy import deepcopy
import csv
import io
from pathlib import Path
import unittest
from unittest.mock import patch

import s6archive as archive
import s6candidate as candidate
import s6sequence as driver
import s6sequence_report as report


class Sequence(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source, = archive.records(Path(__file__).resolve().parents[1] / "results" / "s6-sequence-smoke.jsonl.gz")
        cls.selection = [(1, candidate.T1, "window6")]

    def setUp(self):
        self.run_data = deepcopy(self.source)

    def test_expected_operations(self):
        results = report.audit([self.source], self.selection)
        self.assertEqual(len(results), 13)
        self.assertEqual(list(dict.fromkeys(r["phase"] for r in results)), list(driver.NAMES))
        self.assertEqual(sum(r["callbacks"] for r in results if r["operation"] == "sync"), 5)
        writes = sum(r["callbacks"] for r in results if r["operation"] == "write" and r["phase"].startswith("rand"))
        self.assertEqual(writes * 4096, self.source["stats"]["staged"])
        self.assertEqual(sum(r["post_sync_ms"] is not None for r in results), 2)
        with self.assertRaisesRegex(RuntimeError, "three"):
            report.summary(results)

    def test_schedule(self):
        all_cases = driver.selected(argparse.Namespace(mode=None, stack=None, rep=None))
        self.assertEqual(len(all_cases), 54)
        self.assertEqual(len(set(all_cases)), len(all_cases))
        self.assertEqual(all_cases[18], (2, candidate.T1, "fair"))
        with self.assertRaisesRegex(RuntimeError, "selection"):
            list(driver.order(1, ["base", "base"], driver.STACKS))
        with patch("os.geteuid", return_value=1000), patch.object(driver, "run") as run:
            with self.assertRaisesRegex(RuntimeError, "disposable"):
                candidate.guard()
            run.assert_not_called()

    def test_bad_evidence(self):
        for path, value in (
            (("rep",), True), (("mode",), "base"), (("cold_order",), [0, 1, 2, 3]),
            (("after",), "f" * 64), (("empty", "live"), 4096),
            (("stats", "append_batches"), 11), (("stats", "tier_recent_writes"), 0),
            (("stats", "staged"), 4096), (("stats", "workers"), 8), (("stats", "tier_errors"), 1),
            (("stats", "stripe_capacity"), 0), (("stats", "split_cache_rejects"), 1),
            (("windows", 4, "name"), "other"), (("windows", 1, "end", "in_flight"), 1),
            (("windows", 3, "end", "request_read_count"), 0), (("warm", "wall_ms"), 1e8),
            (("jobs", 2, "post_sync_ms"), 0), (("jobs", 3, "post_sync_ms"), None),
            (("jobs", 4, "tier", 1, "eligible"), 0), (("jobs", 4, "tier", 1, "hits"), 1 << 64),
            (("jobs", 2, "tier", 1, "errors"), 1), (("jobs", 0, "raw", "jobs", 0, "error"), 5),
        ):
            with self.subTest(path=path):
                record = deepcopy(self.source)
                cur = record
                for k in path[:-1]:
                    cur = cur[k]
                cur[path[-1]] = value
                with self.assertRaises((RuntimeError, ValueError)):
                    report.audit([record], self.selection)

    def test_summary_anchors_components_to_the_maximum(self):
        records = []
        for rep, maximum, lock in [(1, 10, 9), (2, 30, 3), (3, 20, 5)]:
            trial = dict.fromkeys(report.APPLICATION, None)
            trial.update(stack="shorafs-hdd", mode="base", rep=rep, phase="seq-read", operation="read",
                         callbacks=32, hints=0, callback_ge_s=0, MiB_s=30*rep)
            trial.update({"tier_" + k: None for k in report.TIER})
            trial.update({k[:-2] + "ms": 0 for k in report.TIMES})
            trial.update(total_max_ms=maximum, worst_lock_ms=lock, worst_hold_ms=maximum-lock)
            records.append(trial)
        row, = report.summary(records)
        self.assertEqual((row["worst_rep"], row["worst_lock_ms"], row["worst_hold_ms"]), (2, 3, 27))
        self.assertEqual((row["median_MiB_s"], row["callbacks"]), (60, 96))

    def test_tier_bounds(self):
        self.assertEqual(report.tier_delta(self.source["jobs"][2]["tier"], candidate.T1, {},
                                           1 << 20)[0]["hits"], 0)
        with self.assertRaisesRegex(RuntimeError, "exceeds"):
            report.tier_delta(self.source["jobs"][2]["tier"], candidate.T1, {}, 0)

    def test_members_must_match_across_a_round(self):
        self.run_data["image"] = "0" * 64
        with self.assertRaisesRegex(RuntimeError, "clone"):
            report.audit([self.source, self.run_data], self.selection * 2)

    def test_published_sequences(self):
        root = Path(__file__).resolve().parents[1] / "results"
        selection = driver.selected(argparse.Namespace(mode=None, stack=None, rep=None))
        cases = list(archive.records(root / "s6-sequence.jsonl.gz"))
        full = report.audit(cases, selection)
        self.assertEqual(len(full), 54 * 13)
        self.assertEqual(len({case["image"] for case in cases}), 3)
        self.assertEqual(sum(row["callbacks"] for row in full), 439608)
        self.assertEqual(sum(row["callback_ge_s"] for row in full), 2)
        for suffix, rows in (("", full), ("-summary", report.summary(full))):
            with self.subTest(suffix=suffix):
                data = io.StringIO()
                writer = csv.DictWriter(data, fieldnames=list(rows[0]), lineterminator="\n")
                writer.writeheader()
                writer.writerows(rows)
                self.assertEqual(data.getvalue(), (root / f"s6-sequence{suffix}.csv").read_text())


if __name__ == "__main__":
    unittest.main()
