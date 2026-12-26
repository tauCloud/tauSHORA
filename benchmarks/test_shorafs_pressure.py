"""Check recovery, writeback and timed samples from the S6 sparse pressure trace."""

import csv
import tempfile
import unittest
from pathlib import Path

import shorafs_pressure as pressure


class Pressure(unittest.TestCase):
    path = Path(__file__).parent / "results/s6-pressure.csv"

    def test_recorded_run(self):
        rows = pressure.read(self.path)
        self.assertEqual(len(rows), 96)
        self.assertEqual(len(list(pressure.summarize(rows))), 16)
        self.assertEqual(sum(r["replayed_bytes"] for r in rows), 1254 << 20)
        # The paired counters apply to the archived trace only. Later GC policies can change them.
        for a, b in zip((r for r in rows if not r["split"]), (r for r in rows if r["split"]), strict=True):
            self.assertEqual((a["resets"], a["relocated_bytes"]), (b["resets"], b["relocated_bytes"]))
            self.assertEqual(b["payload_read_bytes"], b["relocated_bytes"])

    def test_invalid_measurements(self):
        first = pressure.read(self.path)[0]
        expected = ("raid0", 0, 0, 1)
        for k, v in (("window", 2), ("replayed_bytes", 0), ("host_MiB_s", "nan"), ("live", 0),
                     ("syncs", 127), ("sync_max_us", 0), ("write_ge_1s", 1), ("relocated_bytes", 0),
                     ("staged_bytes", 1), ("stripe_stage_writes", 1), ("split_misses", 1)):
            row = {**first, k: v}
            with self.subTest(k=k), self.assertRaises(ValueError):
                pressure.window([str(row[f]) for f in pressure.COLUMNS], expected)

    def test_truncated_and_duplicate(self):
        with self.path.open(newline="") as stream:
            rows = list(csv.reader(stream))
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "bad.csv"
            for data in (rows[:-1], rows + rows[-1:], rows[:-1] + rows[1:2]):
                with path.open("w", newline="") as stream:
                    csv.writer(stream).writerows(data)
                with self.assertRaises(ValueError):
                    pressure.read(path)
