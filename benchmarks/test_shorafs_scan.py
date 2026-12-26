"""Synthetic scan archive tests. No hardware or benchmark processes."""

import csv
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import zipfile

import shorafs_maintenance as trace
import shorafs_pairs as pairs
import shorafs_scan as scan

FIELDS = trace.FIELDS + trace.QUEUE + trace.SYNC + trace.REQUEST + trace.STAGE + trace.OVERLAP
PROOF = ("GC resets=4 moved=536870912 blocked=4 worker drains=0\n"
         "PASS 393216 updates, all 20401094656 bytes after cache loss\n")


def fixture(config, fields=FIELDS, change=None):
    profile, cache, _, order = config
    mib = trace.MIB
    fair, adaptive = int(profile.endswith("f")), int(profile.endswith("a"))
    writers = int(profile[1])
    r = dict.fromkeys(FIELDS + trace.PLANS + trace.PREDICTIONS, 0)
    r.update(hot=int(profile.startswith("h")), writers=writers, calls=4096, total_ms=2000, MiB_s=8,
             wait_p99_us=1, hold_p99_us=7, hold_max_us=10, write_p99_us=6, write_max_us=8, request_p99_us=8,
             writer_streak=4096 // writers, write_other_max_us=8, guard_p99_us=1,
             sync_hold_us=120, sync_us=100, writer_drained=8*mib, sync_drained=8*mib, staged=16*mib,
             stage_peak=8*mib, live=19*1024*mib, capacity=20*1024*mib, peak_kib=100_000+order,
             fair=fair, adaptive=adaptive, grace_ms=20*adaptive, pending_peak=fair+adaptive,
             stage_tree_cache=int(cache == "on"), drain_ns=60_000, barrier_ns=40_000,
             sync_drain_ns=60_000, sync_barrier_ns=40_000, sync_cpu_ns=95_000,
             sync_dirty_before=8*mib, sync_threshold_before=8*mib, sync_threshold_after=8*mib,
             sync_runs=32, sync_packed_runs=32, sync_packed_ranges=2048,
             worst_request_index=5, worst_request_hold_us=10, worst_request_write_us=8,
             worst_request_other_gap_count=1)
    out = io.StringIO()
    writer = csv.DictWriter(out, fields, extrasaction="ignore", lineterminator="\n")
    writer.writeheader()
    for i in range(1, 97):
        peak = (250_000_000, 250_000_001, 999_999_999, 1_000_000_000)[(i-1) % 4]
        wait = peak - 10_000
        reset = int(i % 24 == 0)
        r.update(batch=i, wait_max_us=wait/1000, wait_other_max_us=wait/1000, request_max_us=peak/1000,
                 request_ge_s=int(peak >= 10**9), guard_max_us=wait/1000, worst_request_wait_us=wait/1000,
                 worst_request_guard_us=wait/1000, worst_request_guard_other_gap_ns=wait,
                 worst_request_other_gap_max_ns=wait, sync_gc=reset, sync_blocking=reset, sync_resets=reset,
                 sync_moved=128*mib*reset, written=r["live"] + 16*mib*(i % 24))
        writer.writerow(dict(r, **change) if i == 96 and change else r)
    return out.getvalue()


class Scan(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.path = Path(directory.name) / "scan.zip"
        self.plan = pairs.schedule("scan")

    def pack(self, entries):
        with zipfile.ZipFile(self.path, "w", zipfile.ZIP_DEFLATED) as archive:
            for name, data, log in entries:
                archive.writestr(name + ".csv", data)
                archive.writestr(name + ".log", log)

    def test_full_scan(self):
        self.pack((k, fixture(v), PROOF) for k, v in self.plan.items())
        samples = scan.collect(self.path)
        self.assertEqual(len(samples), 6144)
        groups = list(scan.summarize(samples))
        self.assertEqual(len(groups), 96)
        self.assertEqual([s["batch_peaks"] for s in groups[:3]], [48, 96, 48])
        self.assertEqual([s["peak_count_pct"] for s in groups[:3]], [25, 50, 25])
        pooled = list(scan.summarize(samples, pooled=True))
        self.assertEqual(len(pooled), 6)
        self.assertEqual([r["batch_peaks"] for r in pooled[:3]], [768, 1536, 768])
        for result in groups + pooled:
            self.assertAlmostEqual(sum(result[key + "_pct"] for key in scan.PARTS), 100, places=5)
        rows = list(scan.details(samples))
        first = rows[0]
        self.assertEqual(first["latency_band"], "ge1s")
        self.assertEqual((first["batch"], first["request_index"], first["writer"]), (4, 5, 0))
        self.assertIn(first["trace"][:-4], self.plan)
        self.assertEqual((first["request_ms"], first["guard_other_gap_ms"]), (1000, 999.99))
        self.assertEqual((first["own_write_ms"], first["own_other_hold_ms"]), (.008, .002))
        self.assertEqual(rows[-1]["latency_band"], "le250ms")

    def test_time_weighting_and_empty_bands(self):
        a = dict.fromkeys(scan.PARTS, 0)
        a.update(profile="u4a", edit_cache="off", variant="old", latency_band=scan.BANDS[1],
                 total=300_000_000, gate_peer=140_000_000, gate_gc_gap=150_000_000, own_write=10_000_000)
        b = dict(a, total=700_000_000, gate_peer=0, gate_gc_gap=0, guard_drain_gap=550_000_000,
                 own_write=50_000_000, own_other_hold=100_000_000)
        small, mid, high = scan.summarize([a, b])
        self.assertEqual((small["batch_peaks"], high["peak_sum_ms"]), (0, 0))
        self.assertEqual(small["gate_peer_pct"], "")
        self.assertEqual(mid["guard_drain_gap_pct"], 55)
        self.assertEqual(mid["gate_gc_gap_pct"], 15)
        self.assertEqual(mid["own_write_pct"], 6)
        self.assertEqual(mid["own_other_hold_pct"], 10)
        self.assertEqual(mid["gate_other_gap_pct"], 0)

    def test_planning_counts(self):
        for name, extra in (("fragments", []), ("forecast", trace.PREDICTIONS),
                            ("fragments256", trace.PREDICTIONS)):
            fields = FIELDS + trace.PLANS + extra
            self.pack((k, fixture(v, fields, {"gc_full_plans": 1, "gc_plan_us": 25,
                                              "sync_gc_plan_us": 25, "sync_gc_us": 50}), PROOF)
                      for k, v in pairs.schedule(name).items())
            with self.assertRaisesRegex(ValueError, "unexpected trace" if name == "fragments256" else "instrumentation"):
                scan.collect(self.path)
            self.assertEqual(len(scan.collect(self.path, name)), 6144)
            for pooled in (False, True):
                records = pairs.compare(name, self.path, by_region=pooled)
                for item in records:
                    count = 16 if pooled else 2
                    self.assertEqual((item["gc_full_plans"], item["gc_plan_ms"]), (count, 0.025 * count))
                    self.assertEqual("gc_predictions" in item, bool(extra))

    def test_invalid_or_incomplete(self):
        name, config = next(iter(self.plan.items()))
        valid = fixture(config)
        other = next(k for k, v in self.plan.items() if v[:3] == config[:3] and k != name)
        for error, entries in (
            ("missing", [(name, valid, PROOF)]),
            ("duplicates", [(name, valid, PROOF), (other, valid, PROOF)]),
            ("wrong batch", [(name, valid.rsplit("\n", 2)[0] + "\n", PROOF)]),
            ("recovery", [(name, valid, PROOF.replace("PASS", "FAIL"))]),
            ("unexpected trace", [("extra", valid, PROOF)]),
            ("instrumentation", [(name, fixture(config, fields=FIELDS[:-len(trace.OVERLAP)]), PROOF)]),
            ("workload", [(name, fixture(("h4f", *config[1:])), PROOF)]),
            ("coverage", [(name, fixture(config, change={"worst_request_guard_other_gap_ns": 1}), PROOF)]),
            ("wrong slowest", [(name, fixture(config, change={"worst_request_hold_us": 9.999}), PROOF)]),
        ):
            with self.subTest(error=error), self.assertRaisesRegex(ValueError, error):
                self.pack(entries)
                scan.collect(self.path)
        self.pack([(name, valid, PROOF)])
        result = subprocess.run([sys.executable, "-B", scan.__file__, str(self.path), "--samples"],
                                text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(result.stdout)


if __name__ == "__main__":
    unittest.main()
