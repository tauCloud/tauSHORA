"""Check the published S4 workload matrices and reject damaged measurements."""
import csv
from pathlib import Path
import runpy
import unittest

ROOT = Path(__file__).resolve().parent
STEADY = runpy.run_path(str(ROOT / "shorafs-steady.py"))


def records(backend, prefix="s4-shorafs"):
    with (ROOT / "results" / f"{prefix}-{backend}.csv").open() as source:
        return list(csv.DictReader(source))


class SteadyTests(unittest.TestCase):
    def test_controls(self):
        ram, disk = records("ram"), records("disk")
        STEADY["check"](ram, "ram")
        STEADY["check"](disk, "disk")

        def counters(rows):
            return {(r["workload"], r["seed"], r["window"]):
                    tuple(r[k] for k in ("hits", "gc_calls", "resets", "packs", "copied", "reclaimed", "written"))
                    for r in rows if r["cache"] == "auto"}

        self.assertEqual(counters(ram), counters(disk))

    def test_paired_retest(self):
        for prefix in ("s4-gc", "s4-gc-quiet"):
            with self.subTest(prefix=prefix):
                before = records("before", prefix)
                after = records("after", prefix)
                STEADY["check"](before, "disk")
                STEADY["check"](after, "disk")
                STEADY["paired"](after, before)
                with self.assertRaises(ValueError):
                    STEADY["paired"](before, after)
                with self.assertRaises(ValueError):
                    STEADY["paired"]([dict(after[0], hits="0"), *after[1:]], before)

    def test_background_metrics(self):
        rows = records("ram", "s4-gc")
        STEADY["check"](rows, "ram")
        for name, value in {
            "batches": "0", "proactive_resets": "10000", "proactive": "10000", "reserve": "0",
            "loans": "1025", "borrowed_bytes": "1", "cooled_bytes": "13", "wait_max_us": "10000000",
            "read_max_us": "0",
        }.items():
            with self.subTest(metric=name), self.assertRaises(ValueError):
                STEADY["check"]([{**rows[0], name: value}, *rows[1:]], "ram")

    def test_incomplete_or_duplicate(self):
        rows = records("ram")
        for broken in (rows[:-1], rows + rows[:1]):
            with self.assertRaises(ValueError):
                STEADY["check"](broken, "ram")

    def test_bad_metrics(self):
        rows = records("ram")
        for name, value in {
            "hits": "1025", "live": "0", "capacity": "0", "written": "0", "seconds": "nan",
            "write_mib_s": "0", "logical_wa": "1", "gc_calls": "0", "resets": "1", "packs": "0",
            "gc_flush_us": "1000000000", "p99_us": "0", "reopen_ms": "0",
        }.items():
            with self.subTest(metric=name), self.assertRaises(ValueError):
                STEADY["check"]([{**rows[0], name: value}, *rows[1:]], "ram")


if __name__ == "__main__":
    unittest.main()
