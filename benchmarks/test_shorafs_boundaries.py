"""Reconcile controlled four-caller appends with the v9 member counters."""

import csv
from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parent / "results"
LAYOUTS = {"raid10": (2, 2), "raid6": (2, 3), "raid5": (3, 2), "raid0": (4, 1)}


class AppendBoundaries(unittest.TestCase):
    def check_series(self, size):
        large = size == "full"
        orders = ["ordered", "prefix", "swap"] + ([] if large else ["pairs"])
        expected = [(layout, order, stage, align) for layout in LAYOUTS for order in orders
                    for stage in (0, 1) for align in (0, 1)]
        with (ROOT / f"s6-append-boundary-{size}.csv").open(newline="") as src:
            rows = list(csv.DictReader(src, strict=True))
        self.assertEqual(len(rows), len(expected))
        for row, (layout, order, stage, align) in zip(rows, expected, strict=True):
            fields = {k: int(v) for k, v in row.items() if k not in ("layout", "order")}
            self.assertEqual((row["layout"], row["order"], fields["staged"], fields["align"]),
                             (layout, order, stage, align))
            self.assertTrue(all(v >= 0 for v in fields.values()))
            data, copies = LAYOUTS[layout]
            window = 6 if layout == "raid5" else 8
            self.assertEqual(fields["window_MiB"], window)
            self.assertEqual(fields["member_capacity_MiB"], 256 if large else 6)
            self.assertEqual(fields["MiB"], 256 * data + 2 * window if large else 32)
            self.assertEqual(fields["dirty_pages"], 8192 if large else 172)
            self.assertLessEqual(fields["append_groups"], fields["append_calls"])
            self.assertLessEqual(fields["append_calls"], fields["MiB"])
            self.assertEqual(fields["reads"] + fields["read_bytes"] + fields["checkpoints"] +
                             fields["file_staged"], 0)
            if not stage:
                self.assertEqual(fields["stripe_staged"], 0)
            self.assertEqual(fields["flush"], 4 * fields["journal"])
            self.assertEqual(fields["flush"], fields["pre_flush"] + 4)
            for counter in ("fua", "metadata"):
                self.assertEqual(fields[counter], copies * fields["journal"])
                self.assertEqual(fields[counter], fields["pre_" + counter] + copies)
            self.assertEqual(fields["close"] % 4, 0)
            self.assertGreaterEqual(fields["reports"], 2 * fields["close"])
            if align:
                self.assertEqual(fields["pre_flush"], 0)
        for control, trial in zip(rows[::2], rows[1::2], strict=True):
            self.assertEqual(control["data_bytes"], trial["data_bytes"])
            for key in ("flush", "close", "journal"):
                self.assertLessEqual(int(trial[key]), int(control[key]))
            if large and trial["order"] == "ordered":
                self.assertEqual(dict(control, align="1"), trial)
        return rows

    def test_small(self):
        data = self.check_series("small")
        # Retain the extra member write per disk under repeated RAID5 swaps.
        self.assertEqual([int(r["member_writes"]) for r in data
                          if r["layout"] == "raid5" and r["order"] == "pairs"], [40, 44, 40, 44])

    def test_full(self):
        data = self.check_series("full")
        for field, totals in [("pre_flush", (88, 0)), ("close", (248, 96)), ("reports", (752, 448))]:
            self.assertEqual(tuple(sum(int(r[field]) for r in data[i::2]) for i in range(2)), totals)


if __name__ == "__main__":
    unittest.main()
