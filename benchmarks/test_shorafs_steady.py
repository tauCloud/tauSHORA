"""Check the published S4 workload matrices and reject damaged measurements."""
import csv
from pathlib import Path
import runpy
import unittest

ROOT = Path(__file__).resolve().parent
PACING = runpy.run_path(str(ROOT / "shorafs-pacing.py"))
WRITEBACK = runpy.run_path(str(ROOT / "shorafs-writeback.py"))
PRESSURE = runpy.run_path(str(ROOT / "shorafs-pressure.py"))
RESET = runpy.run_path(str(ROOT / "shorafs-reset.py"))
STEADY = runpy.run_path(str(ROOT / "shorafs-steady.py"))


def records(backend, prefix="s4-shorafs"):
    with (ROOT / "results" / f"{prefix}-{backend}.csv").open() as source:
        return list(csv.DictReader(source))


class SteadyTests(unittest.TestCase):
    def test_pacing_study(self):
        tables = [records(k, "s4-pacing") for k in ("windows", "tails", "members")]
        PACING["check"](*tables)
        for table, field, value in ((0, "trial", "0"), (0, "urgent", "1"), (0, "overlapping_writes", "1025"),
                                    (0, "delay_ns", "1"), (0, "max_payload0_ns", "0"),
                                    (1, "pointer1_ns", "999999999999"), (1, "write_overlap2_ns", "999999999999"),
                                    (1, "overlap_ticket", "99999999"), (2, "paced", "2")):
            with self.subTest(field=field), self.assertRaises(ValueError):
                damaged = tables.copy()
                first, *rest = tables[table]
                damaged[table] = [{**first, field: value}, *rest]
                PACING["check"](*damaged)
        shared = next(r for r in tables[1] if int(r["write_overlap0_ns"]))
        for field in ("writes0", "reset_overlap_ns", "overlap_groups", "overlap_ticket"):
            with self.subTest(field=field), self.assertRaises(ValueError):
                PACING["validate"]({**shared, field: "0"})
        with self.assertRaises(ValueError):
            PACING["check"](tables[0][1:], tables[1], tables[2])

    def test_writeback_study(self):
        tables = [records(k, "s4-writeback") for k in ("windows", "tails", "members")]
        WRITEBACK["check"](*tables)
        for table, field, value in ((0, "early_writeback", "2"), (0, "wb_bytes", "4096"),
                                    (0, "wb_dropped", "1"), (0, "max_fsync1_ns", "0"),
                                    (1, "prior0_ns", "1"), (1, "lock1_ns", "999999999999"),
                                    (1, "worker2_ns", "1"), (2, "probe", "2")):
            with self.subTest(field=field), self.assertRaises(ValueError):
                damaged = tables.copy()
                first, *rest = tables[table]
                damaged[table] = [{**first, field: value}, *rest]
                WRITEBACK["check"](*damaged)
        sample = next(r for r in tables[1] if r["early_writeback"] == "1" and r["probe"] == "1"
                      and int(r["issued0"]))
        for field in ("worker0_ns", "prior0_ns", "wb_submit0_ns", "wb_wait0_ns", "fsync0_ns", "issued0"):
            with self.subTest(field=field), self.assertRaises(ValueError):
                WRITEBACK["validate"]({**sample, field: "0"}, 1, 1)
        with self.assertRaises(ValueError):
            WRITEBACK["check"](tables[0], tables[1], tables[2][1:])

    def test_pressure_study(self):
        tables = [records(k, "s4-pressure") for k in ("windows", "tails", "members")]
        PRESSURE["check"](*tables)
        self.assertTrue(any(int(r["merged_flushes"]) for r in tables[0]))
        self.assertTrue(any(int(r["competing_mib"]) for r in tables[0]))
        for table, name, value in ((0, "reserve", "1"), (0, "merged_flushes", "999999"),
                                   (0, "competing_mib", "999999"), (1, "data_queue0_ns", "999999999999"),
                                   (1, "data_service2_ns", "-1"), (2, "slot", "4"), (2, "flush_ns", "0"),
                                   (2, "certificate_ns", "999999999999"), (2, "queued_ops", "32")):
            with self.subTest(field=name), self.assertRaises(ValueError):
                damaged = tables.copy()
                first, *rest = tables[table]
                damaged[table] = [{**first, name: value}, *rest]
                PRESSURE["check"](*damaged)
        with self.assertRaises(ValueError):
            PRESSURE["check"](tables[0], tables[1], tables[2][1:])

    def test_schedule_under_load(self):
        rows = records("windows", "s4-schedule-40")
        tails = records("tails", "s4-schedule-40")
        RESET["check"](rows, tails, True, {40: 4})
        with self.assertRaises(ValueError):
            RESET["check"](rows, [r for r in tails if r["op"] != "640"], True, {40: 4})
        with self.assertRaises(ValueError):
            RESET["check"](rows, tails, True)

    def test_schedule_matrix(self):
        rows = records("windows", "s4-schedule")
        tails = records("tails", "s4-schedule")
        RESET["check"](rows, tails, True)
        grouped = next(i for i, r in enumerate(rows) if int(r["reset_groups"]) < int(r["queued"]))
        self.assertTrue(any(int(r["reserve_limits"]) for r in rows))
        self.assertTrue(any(int(r["range_fua"]) for r in rows))
        self.assertTrue(any(int(r["early_checkpoints"]) for r in rows))
        for i, field, value in ((0, "scheduled", "1"), (0, "range_fua", "1"), (grouped, "depth", "0"),
                                (grouped, "reset_groups", rows[grouped]["queued"]), (grouped, "fsyncs", "0"),
                                (grouped, "range_fua", "99999"), (grouped, "early_checkpoints", "99999"),
                                (grouped, "reset_yields", "99999"), (grouped, "reserve_limits", "-1"),
                                (grouped, "drain_wait_ns", "999999999999")):
            with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                changed = rows.copy()
                changed[i] = {**rows[i], field: value}
                RESET["check"](changed, tails, True)
        with self.assertRaises(ValueError):
            RESET["check"](rows, [dict(tails[0], depth="0"), *tails[1:]], True)

    def test_physical_reset_matrix(self):
        rows = records("windows", "s4-reset")
        tails = records("tails", "s4-reset")
        RESET["check"](rows, tails)
        for field, value in (("stalls", "1025"), ("p999_us", "0"), ("queued", "1234"), ("peak", "9"),
                             ("checkpoint_flush_ns", "999999999999"), ("gc", "0")):
            with self.subTest(field=field), self.assertRaises(ValueError):
                RESET["check"]([{**rows[0], field: value}, *rows[1:]], tails)
        for broken in (tails[:-1], tails + tails[:1], [dict(tails[0], wait_ns="999999999999"), *tails[1:]]):
            with self.assertRaises(ValueError):
                RESET["check"](rows, broken)

    def test_reset_request_accounting(self):
        verify = RESET["verify_request"]
        row = {k: 0 for k in RESET["TOTALS"]}
        row.update(us=1000, lock_us=10, gc=1, queued=1, peak=1, service_ns=2000000,
                   max_service_ns=2000000, wait_ns=500000, checkpoint_ns=490000, checkpoint_flush_ns=250000)
        # Overlapping background service and nested flush must not be added to wall time.
        verify(row, 8)
        for field, value in (("inline", 1), ("queued", 0), ("wait_ns", 501000), ("us", "nan"),
                             ("checkpoint_flush_ns", 490001), ("max_service_ns", 2000001)):
            with self.subTest(field=field), self.assertRaises(ValueError):
                verify({**row, field: value}, 8)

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
