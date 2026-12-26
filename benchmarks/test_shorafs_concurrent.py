#!/usr/bin/env python3
"""Concurrent overwrite geometry, recovery and trace validation."""
import csv
from pathlib import Path
import runpy
import unittest
from unittest.mock import MagicMock, patch

HERE = Path(__file__).parent
REPORT = runpy.run_path(str(HERE / "shorafs-concurrent-report.py"))
BENCH = REPORT["bench"]


class Concurrent(unittest.TestCase):
    def test_disjoint_deterministic_work(self):
        serials = set()
        for group, lanes in enumerate(BENCH["LANES"]):
            for index, (name, size, total, batch) in enumerate(BENCH["PLAN"]):
                width = (BENCH["HOT"] if name == "hot4" else BENCH["WIDTH"]) // lanes
                count = total // lanes
                self.assertEqual(count % (batch or count), 0)
                for lane in range(lanes):
                    args = group, index, lane
                    jobs = BENCH["requests"](*args)
                    self.assertEqual(jobs, BENCH["requests"](*args))
                    self.assertEqual(len(jobs), count)
                    self.assertTrue(all(lane * width <= pos <= (lane + 1) * width - size and pos % size == 0
                                        for pos, _ in jobs))
                    if name == "burst64":
                        self.assertEqual(len(set(pos for pos, _ in jobs)), count)
                    serials.update(value for _, value in jobs)
        self.assertEqual(len(serials), sum(p[2] for p in BENCH["PLAN"]) * len(BENCH["LANES"]))

    def test_no_restore_after_corruption(self):
        path = MagicMock()
        path.stat.return_value.st_size = 19 * BENCH["WIDTH"]
        file = path.open.return_value.__enter__.return_value
        file.read.return_value = bytes(BENCH["MIB"])
        with self.assertRaisesRegex(ValueError, "mismatch at MiB 0"):
            BENCH["check_restore"](path, {0: 123})
        file.write.assert_not_called()

    def test_failed_write_and_sync(self):
        jobs = [[(0, 1)], [(4096, 2)]]
        with patch("os.pwrite", return_value=2048), patch("os.fsync") as sync:
            with BENCH["ThreadPoolExecutor"](max_workers=2) as pool:
                with self.assertRaisesRegex(ValueError, "short concurrent write"):
                    BENCH["phase"](pool, -1, jobs, 4096, 1)
            sync.assert_not_called()
        with patch("os.pwrite", return_value=4096), patch("os.fsync", side_effect=OSError("sync error")):
            with BENCH["ThreadPoolExecutor"](max_workers=2) as pool:
                with self.assertRaisesRegex(OSError, "sync error"):
                    BENCH["phase"](pool, -1, jobs, 4096, 1)

    def test_conservative_overlap(self):
        sec = 10**9
        first = dict(start=0, end=4*sec, calls=[sec], syncs=[2*sec])
        # With a second of slack, the sync is known to cover [2, 3).
        second = dict(start=2*sec, end=4*sec, calls=[sec], syncs=[sec])
        peak = REPORT["simultaneous"]
        self.assertEqual(peak([first, second], 0), 2)
        # Touching at the endpoint gives no proof of simultaneous waiting.
        self.assertEqual(peak([first, dict(second, start=3*sec, end=5*sec)], 0), 1)
        self.assertEqual(peak([dict(first, end=5*sec)], 0), 0)

    def test_callback_join(self):
        client = dict(start=0, end=7600, tid=12, starts=list(range(0, 255 * 8, 8)) + [2050, 4800],
                      calls=[8] * 255 + [2500], syncs=[2800])
        phases = [dict(clients=[client])]
        trace = dict(counters=dict(gc_blocking=0, gc_slices=1, drain_ns=800, barrier_ns=700,
                                   gc_move_us=1, gc_barrier_us=0, gc_reset_us=0))
        lines = [f"IO 12 W {i} {i + 1} {i + 7} 0 0 0 0 0" for i in range(0, 255 * 8, 8)] + [
            "IO 12 W 2100 2120 4200 1 0 1 0 0", "IO 12 S 5200 5400 7300 0 0 0 800 700"]
        join = REPORT["attach_timings"]
        for invalid in (lines[:-1], lines + lines[:1], lines[::-1], [l.replace("12 S", "11 S") for l in lines]):
            with self.assertRaises(ValueError):
                join(phases, invalid)
        join(phases, lines)
        self.assertEqual(client["timings"][-2], [50, 20, 2080, 1, 0, 1, 0, 0])
        REPORT["validate_timings"](trace, phases)
        client["timings"][-2][3] = 3
        with self.assertRaisesRegex(ValueError, "invalid service"):
            REPORT["validate_timings"](trace, phases)

    def test_traced_reports(self):
        for policy in ("paced", "mixed"):
            base = HERE / "results" / ("s4-hc620-concurrent-" + policy)
            trace, phases = REPORT["common"]["read_trace"](base.with_suffix(".jsonl.gz"))
            self.assertEqual(trace["policy"], policy)
            self.assertEqual(REPORT["summary"](trace, phases), base.with_suffix(".csv").read_text())
            for suffix in ("stalls", "timings", "outliers"):
                published = base.parent / (base.name + "-" + suffix + ".csv")
                result = REPORT["stalls"](trace, phases) if suffix == "stalls" else REPORT[suffix](phases)
                self.assertEqual(result, published.read_text())
            rows = list(csv.DictReader(REPORT["outliers"](phases).splitlines()))
            self.assertEqual(len(rows), sum(t >= 10**9 for p in phases for c in p["clients"]
                                            for k in ("calls", "syncs") for t in c[k]))
            for row in rows:
                self.assertEqual(int(row["call_ns"]), sum(int(row[key]) for key in
                                 ("pre_callback_ns", "lock_ns", "service_ns", "reply_ns")))
            broken = dict(trace, counters={**trace["counters"], "gc_reads": 2**50})
            with self.assertRaisesRegex(ValueError, "gc reads"):
                REPORT["validate"](broken, phases)
            del phases

    def test_published(self):
        # The prefix and full report authenticate the same complete
        # replay. A changed readback must still fail after both calls.
        reference = REPORT["digest"]
        reference.cache_clear()
        self.addCleanup(reference.cache_clear)
        base = HERE / "results" / "s4-hc620-concurrent"
        trace, phases = REPORT["common"]["read_trace"](base.with_suffix(".jsonl.gz"))
        for groups in (0, -2, 3, trace["groups"] + 2):
            with self.assertRaisesRegex(ValueError, "complete writer pairs"):
                REPORT["prefix"](phases, groups)
        window = REPORT["summary"](trace, phases, 32)
        self.assertEqual(sum(int(r["MiB"]) for r in csv.DictReader(window.splitlines())), 336 * 32)
        text = REPORT["summary"](trace, phases)
        self.assertEqual(text, base.with_suffix(".csv").read_text())
        detail = REPORT["stalls"](trace, phases)
        self.assertEqual(detail, (base.parent / (base.name + "-stalls.csv")).read_text())
        affected = list(csv.DictReader(detail.splitlines()))
        rows = list(csv.DictReader(text.splitlines()))
        for key in ("writes_1s", "syncs_1s"):
            self.assertEqual(sum(int(r[key]) for r in rows), sum(int(r[key]) for r in affected))
        self.assertEqual(len(rows), 6)
        self.assertEqual(sum(int(r["MiB"]) for r in rows), 336 * trace["groups"])
        validate = REPORT["validate"]
        first, clients = phases[0], phases[0]["clients"]
        for change in (dict(clients=clients[1:]), dict(elapsed=0), dict(space=dict(first["space"], live=0)),
                       dict(clients=[dict(clients[0], syncs=[]), *clients[1:]]),
                       dict(clients=[dict(clients[0], start=clients[0]["end"]), *clients[1:]])):
            with self.assertRaises(ValueError):
                validate(trace, [dict(first, **change), *phases[1:]])
        for key in ("slot_writes", "fast_replacements", "dirty"):
            with self.subTest(key=key), self.assertRaises(ValueError):
                validate(dict(trace, counters=dict(trace["counters"], **{key: 2**50})), phases)
        with self.assertRaises(ValueError):
            validate(trace, phases[:-1])
        with self.assertRaisesRegex(ValueError, "concurrent HDD readback"):
            validate(dict(trace, readback="0" * 64), phases)
        self.assertEqual(reference.cache_info().misses, 1)
        self.assertEqual(reference.cache_info().hits, 2)


if __name__ == "__main__":
    unittest.main()
