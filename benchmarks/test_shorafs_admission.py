"""Check the matched order, byte counts and timing distributions of the queue trials."""

import csv
import gzip
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parent / "results"


def schedule(cycles):
    orders = ("dfg", "fgd", "gdf", "gfd", "fdg", "dgf")
    policy = dict(d="default", f="fifo", g="grace")
    profiles = [(p, "none") for p in ("noop", "2ms", "8ms", "mixed-hold")]
    profiles += [(p, raid) for raid in ("raid10", "raid0", "raid5", "raid6") for p in ("seq-read", "mixed-read")]
    for profile, layout in profiles:
        for round_no, order in enumerate(orders * cycles, 1):
            for mode in order:
                yield profile, layout, str(round_no), policy[mode]


def separate_runs():
    for run, queue in enumerate(("list", "stack", "stack", "list"), 1):
        for key in schedule(1):
            yield str(run), queue, *key


def pairs():
    for key in schedule(4):
        index = int(key[2]) - 1
        # Reverse the starting version every six rounds so each order
        # in the schedule runs with either version leading equally often.
        reverse = (index % 2) != ((index // 6) % 2)
        for queue in (("stack", "list") if reverse else ("list", "stack")):
            yield queue, *key


class Admission(unittest.TestCase):
    def test_queues(self):
        for run in ("queue", "repeat"):
            with self.subTest(run=run):
                self.check_order(run, separate_runs(), ("run", "queue"))

    def test_pairs(self):
        for run in ("pairs", "recheck"):
            with self.subTest(run=run):
                self.check_order(run, pairs(), ("queue",))

    def check_order(self, run, keys, prefix):
        with gzip.open(ROOT / f"s6-admission-{run}.csv.gz", "rt") as f:
            for r, expected in zip(csv.DictReader(f, strict=True), keys, strict=True):
                self.assertEqual(tuple(r[k] for k in (*prefix, "profile", "layout", "round", "mode")), expected)
                self.check_metrics(r)

    def check_metrics(self, r):
        profile, mode = r["profile"], r["mode"]
        count = {"noop": 65536, "seq-read": 256, "mixed-read": 512}.get(profile, 160)
        self.assertEqual(int(r["count"]), count)
        size = {"seq-read": 1, "mixed-read": (1 + 3 / 256) / 4}.get(profile, 0)
        self.assertGreater(float(r["iops"]), 0)
        self.assertAlmostEqual(float(r["MiBps"]), size * float(r["iops"]), delta=0.001)
        self.assertIn(int(r["peak"]), (0,) if mode == "default" else range(1, 5))
        self.assertIn(int(r["passes"]), range(count) if mode == "grace" else (0,))
        self.assertIn(int(r["displaced"]), range(count))
        distributions = {}
        for key in ("wait", "hold", "callback", "qd"):
            series = [float(r[f"{key}_{p}_us"]) for p in ("p50", "p99", "max")]
            self.assertEqual(series, sorted(series))
            self.assertGreaterEqual(series[0], 0)
            distributions[key] = series
        for wait, hold, callback, qd in zip(*distributions.values()):
            self.assertLessEqual(max(wait, hold), callback)
            self.assertLessEqual(callback, qd)
