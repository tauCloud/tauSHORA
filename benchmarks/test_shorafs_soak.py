#!/usr/bin/env python3
"""Check the soak workload and validate recorded hardware evidence."""
import copy
import csv
from pathlib import Path
import runpy
import unittest

HERE = Path(__file__).parent
REPORT = runpy.run_path(str(HERE / "shorafs-soak-report.py"))
SOAK = REPORT["soak"]


class Soak(unittest.TestCase):
    def test_burst_and_restore(self):
        group = SOAK["BURST_INTERVAL"]
        whole = list(SOAK["layout"](group, False))
        name, size, offsets, batch, _ = whole[0]
        self.assertEqual(name, "burst64")
        self.assertEqual(batch, len(offsets))
        self.assertEqual(batch * size, 576 * SOAK["MIB"])
        stretch = SOAK["HOT"] // size
        self.assertEqual(sorted(offsets[:stretch]), list(range(stretch)))
        self.assertEqual(len(set(offsets[stretch:])), stretch // 2)
        self.assertEqual(offsets, SOAK["burst"](group))
        self.assertEqual(list(SOAK["layout"](group, True)), list(SOAK["work"]["plan"](True))[1:])
        for _, size, offsets, batch, _ in whole:
            self.assertGreaterEqual(min(offsets), 0)
            self.assertLessEqual((max(offsets) + 1) * size, SOAK["HOT"])
            self.assertEqual(len(offsets) % batch, 0)

    def test_reject_wrong_target(self):
        class BadSize:
            st_size = 0

            def stat(self):
                return self

        with self.assertRaisesRegex(ValueError, "payload size"):
            SOAK["replay"](BadSize(), None, None)
        BadSize.st_size = 19 * 1024 * SOAK["MIB"]
        with self.assertRaisesRegex(ValueError, "95% live space"):
            SOAK["replay"](BadSize(), lambda _: dict(live=0, volume=0), None)


class HardwareEvidence(unittest.TestCase):
    def test_published_reports(self):
        for policy in ("sliced", "assisted", "reserve", "grouped", "paced", "mixed"):
            base = HERE / "results" / ("s4-hc620-soak-" + policy)
            trace, phases = REPORT["read_trace"](base.with_suffix(".jsonl.gz"))
            self.assertEqual(trace["policy"], policy)
            summary = REPORT["summary"](trace, phases)
            self.assertEqual(summary, base.with_suffix(".csv").read_text())
            if policy in ("paced", "mixed"):
                prefix = [r for r in csv.DictReader(summary.splitlines()) if r["window"] == "first32groups"]
                self.assertEqual(sum(int(r["MiB"]) for r in prefix), 32 * 1600 + 7 * 576)
                if trace["groups"] <= 45:
                    continue
            same_work = [r for r in csv.DictReader(summary.splitlines()) if r["window"] == "first45groups"]
            self.assertEqual(sum(int(r["MiB"]) for r in same_work), 78336)
            self.assertEqual(sum(int(r["writes"]) for r in same_work), 1046016)
            self.assertEqual(sum(int(r["syncs"]) for r in same_work), 2711)

    def test_reserve_accounting(self):
        trace, phases = REPORT["read_trace"](HERE / "results" / "s4-hc620-soak-reserve.jsonl.gz")
        c = trace["counters"]
        self.assertGreater(c["gc_partial_slices"], 0)
        self.assertGreater(c["gc_early_slices"], 0)
        for key, bad in (
            ("gc_partial_slices", c["gc_slices"] + 1),
            ("gc_early_slices", -1),
            ("gc_partial_loans", c["gc_loans"] + 1),
            ("gc_borrowed_bytes", c["gc_loans"] * 8 * SOAK["MIB"] + 1),
            ("gc_sync_blocking", c["gc_blocking"] + 1),
            ("gc_blocking_tail", c["gc_blocking_free"] + 1),
        ):
            with self.subTest(key=key), self.assertRaises(ValueError):
                REPORT["validate"](dict(trace, counters={**c, key: bad}), phases)

    def test_reject_gaps(self):
        trace, phases = REPORT["read_trace"](HERE / "results" / "s4-hc620-soak-assisted.jsonl.gz")
        validate = REPORT["validate"]
        for invalid in (phases[1:], phases[:-1], phases[:-12], phases[::-1]):
            with self.assertRaises(ValueError):
                validate(trace, invalid)
        for field in ("calls", "syncs", "elapsed", "space"):
            first = dict(phases[0])
            first[field] = dict(first[field], live=0) if field == "space" else 0 if field == "elapsed" else []
            with self.subTest(field=field), self.assertRaises(ValueError):
                validate(trace, [first, *phases[1:]])
        for field in ("max_barrier_ns", "gc_read_us", "gc_slice_max_us", "gc_yields", "gc_assists",
                      "staged", "syncs", "gc_move_us", "capacity", "dirty"):
            broken = copy.deepcopy(trace)
            broken["counters"][field] = 1 if field == "dirty" else 0
            with self.subTest(field=field), self.assertRaises(ValueError):
                validate(broken, phases)
        with self.assertRaises(ValueError):
            validate(dict(trace, remount="0" * 64), phases)


if __name__ == "__main__":
    unittest.main()
