#!/usr/bin/env python3
"""Check shoraFS write traces, live occupancy, recovery and rejected evidence."""
import copy
import json
from pathlib import Path
import runpy
import unittest

HERE = Path(__file__).parent
REPORT = runpy.run_path(str(HERE / "shorafs-capacity-report.py"))
BENCH = REPORT["bench"]
MIB = BENCH["MIB"]


class Capacity(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.matrices = {}
        for policy in ("initial", "revised"):
            path = HERE / "results" / ("s4-hc620-capacity-" + policy + ".jsonl")
            cls.matrices[policy] = [json.loads(line) for line in path.read_text().splitlines()]

    def test_reproduction(self):
        for policy, rows in self.matrices.items():
            path = HERE / "results" / ("s4-hc620-capacity-" + policy + ".csv")
            self.assertEqual(REPORT["summary"](rows), path.read_text())
        self.assertEqual([r["remount"] for r in self.matrices["initial"]],
                         [r["remount"] for r in self.matrices["revised"]])

    def test_coverage(self):
        burst = list(BENCH["plan"](False))[2]
        self.assertEqual(sorted(burst[2]), list(range(64 * 16, 640 * 16)))
        size, pages = BENCH["expected"](True)
        self.assertEqual(size, 19 * 1024 * MIB)
        self.assertEqual(len(pages), BENCH["HOT"] // 4096)
        self.assertEqual(max(pages), BENCH["HOT"] // 4096 - 1)

    def test_incomplete(self):
        rows = self.matrices["initial"]
        for invalid in (rows[:3], rows[::-1], rows[:3] + self.matrices["revised"][3:]):
            with self.assertRaises(ValueError):
                REPORT["summary"](invalid)

    def test_mirror_read_routing(self):
        low = copy.deepcopy(self.matrices["revised"][0])
        low["io"][0][:2] = [0, 0]
        REPORT["validate"](low)
        for device, counter in ((0, 1), (0, 2), (0, 3), (4, 0), (4, 2)):
            row = copy.deepcopy(low)
            row["io"][device][counter] = 1 if counter == 1 else 0
            with self.subTest(device=device, counter=counter), self.assertRaises(ValueError):
                REPORT["validate"](row)
        high = copy.deepcopy(self.matrices["revised"][-1])
        for disk in high["io"][:4]:
            disk[:2] = [0, 0]
        with self.assertRaisesRegex(ValueError, "evacuation reads"):
            REPORT["validate"](high)

    def test_corrupt_evidence(self):
        for field in ("syncs", "calls", "elapsed", "peak", "slot_writes", "staged", "packed_runs", "dirty",
                      "volume", "live", "io", "remount", "drain_ns", "gc_move_us", "overwrite_bytes",
                      "overwrite_batches", "pipelined", "resets"):
            row = copy.deepcopy(self.matrices["revised"][-1])
            if field in ("syncs", "calls", "elapsed"):
                row["phases"][0][field] = 1 if field == "elapsed" else []
            elif field in ("volume", "live"):
                row["phases"][-1]["space"][field] -= 4096
            elif field in ("io", "remount"):
                row[field] = []
            else:
                row["counters"][field] = 1 if field == "dirty" else 0
            with self.subTest(field=field), self.assertRaises(ValueError):
                REPORT["validate"](row)


if __name__ == "__main__":
    unittest.main()
