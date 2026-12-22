"""Check the published S4 workload matrices and reject damaged measurements."""
import csv
from pathlib import Path
import runpy
import unittest

ROOT = Path(__file__).resolve().parent
STEADY = runpy.run_path(str(ROOT / "shorafs-steady.py"))


def records(backend):
    with (ROOT / "results" / f"s4-shorafs-{backend}.csv").open() as source:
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
