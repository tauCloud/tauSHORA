"""Offline checks for the matched workloads, cache telemetry and GC accounting."""
import unittest

import steady
import steadyreport as report


class Workload(unittest.TestCase):
    def test_matrix_and_occupancy(self):
        runs = list(steady.cases())
        self.assertEqual(len(runs), 10)
        for start in range(3):
            self.assertEqual({x[1] for x in runs[start:9:3]}, set(steady.MODES))
        for name, mode, slots, size, jobs in runs:
            self.assertEqual(len(jobs), len({j.phase for j in jobs}))
            live = set()
            appended = 0
            for work in jobs:
                address = set(range(work.offset, work.offset + work.length))
                self.assertLessEqual(max(address), size - 1)
                if "read" in work.rw or work.rw == "randrw":
                    self.assertTrue(address <= live)
                if work.phase == "half-write":
                    self.assertEqual(len(live), size // 2)
                if work.phase == "gc-live":
                    self.assertEqual(appended, 1024)
                if work.phase == "gc-stale":
                    self.assertEqual(appended, 1520)
                if work.pattern:
                    live |= address
                    appended += work.length
            self.assertEqual(len(live) * 16, size * 15)
            if slots:
                self.assertGreaterEqual(appended * 256, 4 * slots)
            self.assertEqual(slots == 0, mode == "off")

    def test_identical_hot_reads_and_bulk_bypass(self):
        work = {w.phase: w for w in steady.small()}
        for label in ("half", "high", "hot"):
            for depth in (1, 32):
                a = work[f"{label}-first-{depth}"]
                b = work[f"{label}-repeat-{depth}"]
                self.assertEqual(a.options(), b.options())
                self.assertEqual(a.options()["direct"], "1")
                self.assertEqual(a.options()["random_generator"], "lfsr")
        for phase in ("half-fill", "high-fill", "bulk-read"):
            self.assertGreaterEqual(work[phase].kib, 128)

    def test_short_or_changed_workload(self):
        work = steady.Job("hot", "randwrite", 0, 8, 1, pattern=17)
        pct = {f"{n:.6f}": i + 1 for i, n in enumerate((50, 95, 99, 99.9))}
        job = {"jobname": "hot", "job options": work.options(), "error": 0,
               "write": dict(io_bytes=8 << 20, total_ios=2048, runtime=512, iops=4000,
                             lat_ns=dict(percentile=pct))}
        steady.validate({"jobs": [job]}, "hot", work)
        for bad in ({"error": 5}, {"job options": work.options() | {"direct": "0"}},
                    {"job options": work.options() | {"thinktime": "1000"}},
                    {"write": job["write"] | {"total_ios": 2047}}):
            with self.assertRaises(ValueError):
                steady.validate({"jobs": [job | bad]}, "hot", work)

    def test_latency_pauses_and_integrity(self):
        work = steady.Job("pause", "randrw", 0, 4)
        samples = list(report.timeline(["2100, 2100000000, 1, 4096, 0",
                                        "2320, 200000, 0, 4096, 0",
                                        "5500, 3400000000, 1, 4096, 0"], work))
        io = dict(total_ios=2, lat_ns={"max": 3400000000})
        self.assertEqual(len(samples), 12)
        self.assertEqual([s[2] for s in samples if s[1] == "write"], [0, 0, 1, 0, 0, 1])
        self.assertEqual(report.completion_stats(samples, "write", io), (2100, 3400))
        for damaged in (samples[:-1], samples[:-2] + samples[-1:]):
            with self.assertRaises(ValueError):
                report.completion_stats(damaged, "write", io)
        with self.assertRaises(ValueError):
            report.completion_stats(samples, "write", io | {"lat_ns": {"max": 200000}})
        with self.assertRaises(ValueError):
            list(report.timeline(["1, 100, 0, 8192, 0"], work))

    def test_reopen_fingerprint_tracks_last_overwrite(self):
        jobs = list(steady.small())
        self.assertEqual(report.fingerprint(512, jobs), (
            184, "69fdb86d896148e9b708e2d2b26d2f24c7add15e7e3f31260526bdca438a6077"))
        self.assertNotEqual(report.fingerprint(512, jobs), report.fingerprint(512, jobs[::-1]))

    def test_accounting(self):
        counts = dict.fromkeys(report.COUNTERS, 0)
        counts.update(slots=8, touched=0, errors=0, corrupt=0, VmRSS=40, VmHWM=80)
        after = counts | dict(touched=6, writes=8, hits=3, staged=8, drains=1, timed=1)
        data = dict(before=counts, after=after, members=[[0]*17]*4, sync=[[0]*17]*4, nv=[0]*17)
        self.assertEqual(report.activity(data, 8, "early")["writes"], 8)
        probe = counts | dict(misses=28, writes=28, touched=7)
        self.assertEqual(report.between(counts, probe, 8), (0, 28))
        for bad in (dict(copies=1), dict(staged=1), dict(writes=29), dict(hits=-2)):
            with self.assertRaises(ValueError):
                report.between(counts, probe | bad, 8)
        with self.assertRaises(ValueError):
            report.activity(data, 8, "cache")
        for bad in (dict(touched=9), dict(errors=1), dict(writes=5), dict(drains=0), dict(hits=-1)):
            with self.assertRaises(ValueError):
                report.activity(data | {"after": after | bad}, 8, "early")
