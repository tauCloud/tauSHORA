"""Replay the RAID6 fragment-joining comparison, including unfavorable traces."""

import csv
from pathlib import Path
import unittest


DATA = Path(__file__).parent / "results/s6-raid6-read-order.csv"


def schedule():
    for order in ("ordered", "paired", "rare", "late", "swap", "reverse"):
        yield order, 47011, 1024
    for seed in range(47011, 47021):
        for order in ("shuffle4", "shuffle16", "random"):
            yield order, seed, 1024
    for order in ("ordered", "shuffle4", "random"):
        yield order, 47011, 128
    yield "random", 47011, 4


class ReadOrder(unittest.TestCase):
    def setUp(self):
        with DATA.open() as src:
            self.rows = [{k: value if k == "order" else int(value) for k, value in row.items()}
                         for row in csv.DictReader(src, strict=True)]

    def test_schedule_and_read_budgets(self):
        self.assertEqual([(r["order"], r["seed"], r["request_kib"], r["join"]) for r in self.rows],
                         [(*case, join) for case in schedule() for join in (0, 1)])
        for r in self.rows:
            with self.subTest(order=r["order"], seed=r["seed"], size=r["request_kib"], join=r["join"]):
                self.assertEqual(r["length_kib"], 128 * 1024)
                small = r["request_kib"] == 4
                self.assertEqual(r["requests"], 4096 if small else r["length_kib"] // r["request_kib"])
                self.assertEqual(r["hints"], 4096 if small else 0)
                self.assertEqual(r["fs_bytes"], r["requests"] * max(64, r["request_kib"]) * 1024)
                self.assertEqual((r["m2_kib"], r["m3_kib"], r["all"]), (0, 0, 0))
                issued = r["m0_kib"] + r["m1_kib"]
                self.assertEqual(issued % 64, 0)
                self.assertGreaterEqual(issued * 1024, r["fs_bytes"])
                self.assertLessEqual(r["commands"] * 64, issued)
                self.assertLessEqual(r["backwards"], r["gaps"])
                self.assertLessEqual(r["cache_hits"], r["prefetched"])
                self.assertLessEqual(r["peak_member_kib"], r["busy_kib"])
                self.assertGreaterEqual(r["peak_extra_kib"], issued - r["requests"] * r["request_kib"])

    def test_reordered_and_cold_paths(self):
        for old, new in zip(self.rows[::2], self.rows[1::2], strict=True):
            order, size = old["order"], old["request_kib"]
            if order == "reverse" or size == 4:
                self.assertEqual(old, dict(new, join=0))
            if size == 4:
                self.assertEqual(old["commands"], old["cache_hits"])
                self.assertEqual(old["m0_kib"] + old["m1_kib"], 4096 * 64)
            if order in ("ordered", "shuffle4"):
                self.assertLess(new["commands"], old["commands"])
                self.assertEqual(new["m0_kib"] + new["m1_kib"], new["length_kib"])
            if (order, size, old["seed"]) == ("random", 1024, 47013):
                self.assertEqual(new["m0_kib"] + new["m1_kib"] - old["m0_kib"] - old["m1_kib"], 256)


if __name__ == "__main__":
    unittest.main()
