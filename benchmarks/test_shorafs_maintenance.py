"""Reject incomplete or misattributed fs_maintenance measurements."""

import csv
import io
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

import shorafs_maintenance as trace


class Maintenance(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.csv = Path(self.tmp.name) / "smoke.csv"
        self.log = self.csv.with_suffix(".log")
        mib = trace.MIB
        self.fields = trace.FIELDS + trace.QUEUE
        self.rows = []
        for i in range(1, 7):
            row = dict.fromkeys(trace.FIELDS + trace.QUEUE, 0)
            row.update(smoke=1, writers=4, calls=4096, batch=i, total_ms=1000, MiB_s=16,
                       wait_p99_us=90, wait_max_us=100, wait_drain_max_us=100, gap_drain=1,
                       hold_p99_us=70, hold_max_us=80, write_p99_us=60, write_max_us=75,
                       write_other_max_us=75, request_p99_us=130, request_max_us=160,
                       writer_streak=100, max_peers=6, peers_p99=3, peers_ge_writers=1,
                       sync_wait_us=3, sync_hold_us=50_010, sync_us=50_000,
                       adaptive=1, grace_ms=20, pending_peak=4, passes=9,
                       gate_p99_us=50, gate_max_us=60, guard_p99_us=50, guard_max_us=70,
                       worker_drained=mib, worker_proactive=1, writer_drained=3*mib, stage_paced=12,
                       sync_drained=12*mib, staged=16*mib, capacity=2560*mib, live=2432*mib,
                       written=(2432 + 16*i - (32 if i >= 5 else 0))*mib)
            if i == 5:
                row.update(sync_blocking=1, sync_gc=1, sync_resets=1, sync_moved=32*mib,
                           gc_audit_us=1000, gc_plan_us=500, sync_gc_us=5000)
            self.rows.append(row)
        self.proof = ("GC resets=1 moved=33554432 blocked=1 worker drains=6\n"
                      "PASS 24576 updates, all 2550136832 bytes after cache loss\n")
        self.log.write_text(self.proof)
        self.write()

    def write(self, fields=None):
        with self.csv.open("w", newline="") as fp:
            out = csv.DictWriter(fp, fields or self.fields, extrasaction="ignore")
            out.writeheader()
            out.writerows(self.rows)

    def invalid(self, **changes):
        old = self.rows[-1]
        self.rows[-1] = dict(old, **changes)
        self.write()
        with self.subTest(changes=changes), self.assertRaises(ValueError):
            trace.verify(self.csv)
        self.rows[-1] = old

    def test_legacy_and_gates(self):
        self.assertEqual(len(trace.verify(self.csv, 6)), 6)
        for row in self.rows:
            row.update(adaptive=0, fair=1, grace_ms=0, passes=0)
        self.write()
        self.assertEqual(trace.verify(self.csv)[0]["fair"], 1)
        self.write(trace.FIELDS)
        self.assertNotIn("fair", trace.verify(self.csv)[0])

    def test_summary_preserves_batch_boundaries(self):
        self.rows[0].update(sync_wait_us=960_000, total_ms=2000, MiB_s=8)
        self.rows[1].update(sync_hold_us=990_000, sync_us=980_000)
        self.rows[3].update(request_p99_us=150)
        self.write()
        summary = trace.metrics(trace.verify(self.csv, 6))
        self.assertEqual((summary["mode"], summary["updates"], summary["gc_batches"]), ("adaptive", 24576, 1))
        self.assertEqual(summary["MiB_s"], round(96 / 7, 4))
        self.assertEqual(summary["worst_batch_p99_ms"], 0.15)
        self.assertEqual(summary["gc_median_batch_p99_ms"], 0.13)
        self.assertEqual((summary["sync_max_ms"], summary["sync_ge_s"]), (1010.01, 1))
        self.assertEqual((summary["sync_service_max_ms"], summary["sync_service_ge_s"]), (980, 0))
        self.assertEqual((summary["worker_resets"], summary["sync_blocking"]), (0, 1))

    def test_schema_and_configuration(self):
        for fields in (trace.FIELDS[:-1], trace.FIELDS + ["extra"], trace.FIELDS + ["batch"],
                       trace.FIELDS[::-1], trace.FIELDS + trace.QUEUE[:-1]):
            self.write(fields)
            with self.subTest(fields=fields[-2:]), self.assertRaises(ValueError):
                trace.verify(self.csv)
        for key, value in (("writers", 2), ("hot", 1), ("smoke", 0), ("calls", 4095), ("batch", 3),
                           ("staged", 1), ("written", 0), ("live", 1), ("replaced", 123), ("MiB_s", 0)):
            self.invalid(**{key: value})
        self.invalid(adaptive=0, fair=1, grace_ms=0, passes=0)

    def test_time_and_attribution(self):
        for key, value in (("total_ms", "NaN"), ("sync_us", "Inf"), ("wait_p99_us", -1),
                           ("wait_p99_us", 101), ("hold_max_us", 170), ("request_ge_s", 1),
                           ("write_gc", 1), ("gap_gc", 1), ("sync_gap_gc", 1),
                           ("worker_proactive", 0), ("writer_proactive", 1), ("worker_moved", 4096),
                           ("sync_gc", 1), ("writer_slices", 1), ("gc_audit_us", 100)):
            self.invalid(**{key: value})
        self.invalid(worker_drained=0, writer_drained=4*trace.MIB)
        self.invalid(sync_drained=15*trace.MIB, writer_drained=0)

    def phases(self):
        self.fields += trace.SYNC
        for r in self.rows:
            r.update(stage_tree_cache=1, edit_hits=8, edit_misses=2,
                     drain_ns=45_000_000, barrier_ns=4_000_000, checkpoint_ns=25_000_000,
                     sync_drain_ns=44_000_000, sync_barrier_ns=4_000_000, sync_checkpoint_ns=20_000_000,
                     sync_gc_plan_us=r["gc_plan_us"], sync_gc_audit_us=r["gc_audit_us"],
                     sync_cpu_ns=65_000_000)
        self.write()

    def test_sync_phases(self):
        # Worker CPU can exceed wall time. Checkpoints and GC can overlap a drain.
        self.phases()
        self.assertEqual(trace.verify(self.csv)[0]["sync_cpu_ns"], 65_000_000)
        for key, value in (("stage_tree_cache", 2), ("stage_tree_cache", 0), ("edit_hits", -1),
                           ("edit_misses", "NaN"), ("sync_cpu_ns", 0), ("sync_gc_plan_us", 1),
                           ("sync_gc_audit_us", 1), ("sync_checkpoint_ns", 25_000_001),
                           ("sync_barrier_ns", 4_000_001), ("sync_drain_ns", 45_000_001)):
            self.invalid(**{key: value})
        self.invalid(sync_drain_ns=47_000_000, drain_ns=47_000_000)
        self.invalid(sync_drain_ns=0, sync_barrier_ns=0)
        self.invalid(stage_tree_cache=0, edit_hits=0, edit_misses=0)
        self.write(self.fields[:-1])
        with self.assertRaises(ValueError):
            trace.verify(self.csv)
        for r in self.rows:
            r.update(stage_tree_cache=0, edit_hits=0)
        self.write()
        with self.assertRaises(ValueError):
            trace.verify(self.csv)
        for r in self.rows:
            r.update(edit_misses=0)
        self.write()
        self.assertEqual(trace.metrics(trace.verify(self.csv))["edit_hits"], 0)

    def test_slowest_sync_uses_one_row(self):
        legacy = trace.metrics(trace.verify(self.csv))
        self.assertEqual(legacy["worst_sync_drain_ms"], "")
        self.phases()
        self.rows[4].update(sync_wait_us=12_000, sync_cpu_ns=43_000_000, sync_checkpoint_ns=5_000_000)
        self.rows[2].update(sync_us=55_000, sync_hold_us=55_001)
        self.write()
        result = trace.metrics(trace.verify(self.csv))
        self.assertEqual(list(legacy), list(result))
        self.assertEqual((result["edit_hits"], result["edit_misses"]), (48, 12))
        self.assertEqual(result["sync_service_max_ms"], 55)
        self.assertEqual(result["worst_sync_batch"], 5)
        self.assertEqual(result["worst_sync_service_ms"], 50)
        self.assertEqual(result["worst_sync_checkpoint_ms"], 5)
        self.assertEqual(result["worst_sync_cpu_ms"], 43)
        self.assertEqual(result["worst_sync_gc_plan_ms"], 0.5)

    def requests(self):
        self.phases()
        self.fields += trace.REQUEST
        for r in self.rows:
            r.update(worst_request_index=11, worst_request_writer=2, worst_request_peers=1,
                     worst_request_gate_us=40, worst_request_guard_us=60, worst_request_wait_us=100,
                     worst_request_hold_us=60, worst_request_write_us=55,
                     worst_request_gap_gc=0, worst_request_gap_drain=1, worst_request_own_gc=0)

    def test_one_slowest_request(self):
        legacy = trace.metrics(trace.verify(self.csv))
        self.requests()
        self.rows[1].update(request_max_us=170, worst_request_hold_us=70, worst_request_index=33)
        self.rows[2].update(wait_max_us=120, wait_drain_max_us=120, gate_max_us=90)
        self.write()
        result = trace.metrics(trace.verify(self.csv))
        self.assertEqual(list(legacy), list(result))
        self.assertEqual(legacy["worst_request_gate_ms"], "")
        self.assertEqual((result["worst_request_batch"], result["worst_request_index"]), (2, 33))
        self.assertEqual((result["wait_max_ms"], result["worst_request_wait_ms"]), (0.12, 0.1))
        self.assertEqual((result["hold_max_ms"], result["worst_request_hold_ms"]), (0.08, 0.07))
        for k, v in (("index", 4096), ("writer", 4), ("peers", 7), ("gate_us", 21),
                     ("guard_us", 62), ("wait_us", 99), ("hold_us", 80), ("write_us", 61),
                     ("gap_gc", 1), ("gap_drain", 0), ("own_gc", 1)):
            self.invalid(**{"worst_request_" + k: v})

    def staging(self):
        self.requests()
        self.fields += trace.STAGE
        for r in self.rows:
            # Each packed publication has 64 disjoint 4 KiB ranges.
            r.update(stage_peak=8 * trace.MIB, writer_drained=7 * trace.MIB, sync_drained=8 * trace.MIB,
                     sync_dirty_before=8 * trace.MIB, sync_threshold_before=8 * trace.MIB,
                     sync_threshold_after=8 * trace.MIB, sync_cost_ns_per_mib_before=0,
                     sync_cost_ns_per_mib_after=0, sync_runs=32, sync_packed_runs=32, sync_packed_ranges=2048)
        self.write()

    def test_unlearned_and_bounded_cost(self):
        self.staging()
        # Tiny disjoint runs on the control build may never update cost.
        result = trace.metrics(trace.verify(self.csv))
        self.assertEqual(result["sync_nonzero_cost_after_batches"], 0)
        self.assertEqual(result["worst_sync_packed_ranges"], 2048)
        # Learned cost can change during foreground or worker drains,
        # before the sync. Use different worst wait and service batches.
        self.rows[-2].update(sync_wait_us=20_000, sync_threshold_before=6_164_480,
                             sync_cost_ns_per_mib_before=17_000_000, sync_cost_ns_per_mib_after=100_000_000,
                             sync_threshold_after=4 * trace.MIB)
        self.rows[-1].update(sync_cost_ns_per_mib_before=1_000_000, sync_cost_ns_per_mib_after=12_500_000,
                             sync_hold_us=55_001, sync_us=55_000)
        self.write()
        result = trace.metrics(trace.verify(self.csv))
        self.assertEqual(result["worst_sync_batch"], 5)
        self.assertEqual(result["worst_sync_cost_ns_per_mib_before"], 17_000_000)
        self.assertEqual(result["worst_sync_threshold_after"], 4 * trace.MIB)
        self.assertEqual(result["min_sync_threshold_before"], 6_164_480)
        self.assertEqual(result["sync_nonzero_cost_after_batches"], 2)
        self.invalid(sync_cost_ns_per_mib_before=0)
        self.invalid(sync_cost_ns_per_mib_after=0)
        self.invalid(sync_cost_ns_per_mib_after=100_000_001, sync_threshold_after=4 * trace.MIB)

    def test_backlog_and_publications(self):
        self.staging()
        for k, v in (("sync_cost_ns_per_mib_before", 999_999), ("sync_cost_ns_per_mib_after", "1.5"),
                     ("sync_threshold_before", 8 * trace.MIB - 4096), ("sync_threshold_after", 8 * trace.MIB + 1),
                     ("sync_dirty_before", 0), ("stage_peak", 8 * trace.MIB - 4096),
                     ("stage_peak", 10 * trace.MIB + 4096), ("stage_peak", 8 * trace.MIB + 1),
                     ("sync_runs", 0), ("sync_runs", 33), ("sync_packed_runs", 31),
                     ("sync_packed_ranges", 2049), ("sync_packed_ranges", 31)):
            self.invalid(**{k: v})
        self.invalid(sync_runs=0, sync_packed_runs=0, sync_packed_ranges=0)
        self.invalid(sync_runs=1, sync_packed_runs=1, sync_packed_ranges=64)
        self.invalid(sync_cost_ns_per_mib_after=17_000_000, sync_threshold_after=6_168_576)
        self.write(self.fields[:-1])
        with self.assertRaises(ValueError):
            trace.verify(self.csv)
        # One short zone prefix at the end can have one packed range.
        self.rows[-1].update(sync_runs=33, sync_packed_runs=33, sync_packed_ranges=2048)
        self.write()
        trace.verify(self.csv)

    def test_no_sync_work(self):
        self.staging()
        self.rows[-1].update(writer_drained=15 * trace.MIB, sync_drained=0, sync_dirty_before=0,
                             sync_runs=0, sync_packed_runs=0, sync_packed_ranges=0)
        self.write()
        trace.verify(self.csv)
        self.invalid(sync_runs=1)
        self.invalid(sync_cost_ns_per_mib_after=5_000_000)
        # A worker or writer would have had to publish data between
        # samples for the pre-sync cost to change.
        prior = self.rows[0]
        before = dict(prior, worker_drained=0, writer_drained=0, sync_cost_ns_per_mib_before=10_000_000,
                      sync_cost_ns_per_mib_after=10_000_000)
        with self.assertRaisesRegex(ValueError, "unexplained staging cost"):
            trace.sync_stage(before, prior)

    def test_stage_zip_and_legacy_headers(self):
        legacy = self.csv.read_bytes()
        command = [sys.executable, "-B", trace.__file__, "--csv"]
        path = self.csv.with_suffix(".zip")
        self.staging()
        modern = self.csv.read_bytes()
        for rows in ((legacy,), (modern, legacy), (legacy, modern)):
            with zipfile.ZipFile(path, "w") as bundle:
                for i, data in enumerate(rows):
                    bundle.writestr(f"trace-{i}.csv", data)
                    bundle.writestr(f"trace-{i}.log", self.proof)
            result = subprocess.run(command + [str(path)], check=True, capture_output=True, text=True)
            summary = list(csv.DictReader(io.StringIO(result.stdout)))
            self.assertEqual(len(summary), len(rows))
            for record, data in zip(summary, rows):
                if len(rows) == 1:
                    self.assertNotIn("worst_sync_runs", record)
                else:
                    self.assertEqual(record["worst_sync_runs"], "32" if data == modern else "")

    def coverage(self):
        self.staging()
        self.fields += trace.OVERLAP
        for r in self.rows:
            # Admission splits the peer hold, between two distinct gaps.
            r.update(dict.fromkeys(trace.OVERLAP, 0))
            r.update(worst_request_gate_peer_ns=20_000, worst_request_guard_peer_ns=25_000,
                     worst_request_peer_count=1, worst_request_peer_max_ns=45_000,
                     worst_request_gate_other_gap_ns=20_000, worst_request_other_gap_count=1,
                     worst_request_other_gap_max_ns=20_000, worst_request_guard_drain_gap_ns=35_000,
                     worst_request_drain_gap_count=1, worst_request_drain_gap_max_ns=35_000)
        self.write()

    def test_wait_coverage(self):
        self.coverage()
        result = trace.metrics(trace.verify(self.csv))
        self.assertEqual(result["worst_request_peer_max_ms"], .045)
        self.assertEqual(result["worst_request_guard_drain_gap_ms"], .035)
        # The worst request in the run waited in a single drain gap.
        r = self.rows[1]
        r.update(dict.fromkeys(trace.OVERLAP, 0))
        r.update(request_max_us=170, worst_request_hold_us=70, worst_request_peers=0,
                 worst_request_gate_drain_gap_ns=40_000, worst_request_guard_drain_gap_ns=60_000,
                 worst_request_drain_gap_count=1, worst_request_drain_gap_max_ns=100_000)
        self.write()
        result = trace.metrics(trace.verify(self.csv))
        self.assertEqual(result["worst_request_batch"], 2)
        self.assertEqual(result["worst_request_peer_count"], 0)
        self.assertEqual(result["worst_request_drain_gap_count"], 1)
        self.assertEqual(result["worst_request_drain_gap_max_ms"], .1)

    def test_coverage_boundaries(self):
        self.coverage()
        r = dict(self.rows[0])
        r.update(dict.fromkeys(trace.OVERLAP, 0))
        r.update(worst_request_peers=0, worst_request_gate_us=0, worst_request_guard_us=0,
                 worst_request_wait_us=0)
        trace.overlap(r)
        # GC takes precedence over a simultaneous drain. Long durations
        # are checked against the ten significant digits in the trace.
        r.update(gap_gc=1, worst_request_gap_gc=1, worst_request_guard_gc_gap_ns=12_345_678_901,
                 worst_request_gc_gap_max_ns=12_345_678_901, worst_request_gc_gap_count=1,
                 worst_request_guard_us=12_345_678.90, worst_request_wait_us=12_345_678.90)
        trace.overlap(r)
        with self.assertRaisesRegex(ValueError, "missing final gap"):
            trace.overlap(dict(r, worst_request_gap_gc=0))
        with self.assertRaisesRegex(ValueError, "coverage guard"):
            trace.overlap(dict(r, worst_request_guard_us=12_345_678.91))

    def test_bad_coverage(self):
        self.coverage()
        for k, v in (("gate_peer_ns", 20_001), ("guard_peer_ns", -1), ("gate_other_gap_ns", "1.0"),
                     ("peer_count", 0), ("peer_count", 2), ("peer_max_ns", 44_999),
                     ("guard_gc_gap_ns", 1), ("drain_gap_count", 2), ("gc_gap_max_ns", 10)):
            self.invalid(**{"worst_request_" + k: v})
        # Correct totals cannot justify multiple pieces crossing admission.
        self.invalid(worst_request_gate_drain_gap_ns=5_000, worst_request_guard_drain_gap_ns=30_000,
                     worst_request_gate_other_gap_ns=15_000, worst_request_guard_other_gap_ns=5_000)
        self.invalid(worst_request_other_gap_count=2, worst_request_other_gap_max_ns=10_000)
        self.invalid(worst_request_gate_peer_ns=40_000, worst_request_guard_peer_ns=60_000,
                     worst_request_peer_max_ns=100_000, worst_request_gate_other_gap_ns=0,
                     worst_request_other_gap_count=0, worst_request_other_gap_max_ns=0,
                     worst_request_guard_drain_gap_ns=0, worst_request_drain_gap_count=0,
                     worst_request_drain_gap_max_ns=0)
        self.write(self.fields[:-1])
        with self.assertRaises(ValueError):
            trace.verify(self.csv)

    def test_fragment_discovery_counters(self):
        self.coverage()
        self.assertNotIn("gc_full_plans", trace.metrics(trace.verify(self.csv)))
        self.fields += trace.PLANS
        for row in self.rows:
            row.update(gc_full_plans=2, gc_fragment_plans=3, gc_fragment_fallbacks=1)
        self.write()
        report = trace.metrics(trace.verify(self.csv))
        self.assertEqual([report[k] for k in trace.PLANS], [x * len(self.rows) for x in (2, 3, 1)])
        self.invalid(gc_full_plans=0)
        self.invalid(gc_fragment_fallbacks=3)
        self.invalid(gc_fragment_plans=-1)
        self.invalid(gc_full_plans=1.5)
        self.write(self.fields[:-1])
        with self.assertRaises(ValueError):
            trace.verify(self.csv)

    def test_pressure_yield_requires_foreground_progress(self):
        self.coverage()
        extra = trace.PLANS + trace.PREDICTIONS + ["gc_pressure_yields"]
        self.fields += extra
        for row in self.rows:
            row.update(dict.fromkeys(extra, 0))
        self.rows[-1].update(write_gc=1, writer_slices=2, gc_pressure_yields=1)
        self.write()
        self.assertEqual(trace.metrics(trace.verify(self.csv))["gc_pressure_yields"], 1)
        self.invalid(gc_pressure_yields=2)
        self.invalid(gc_pressure_yields=-1)
        self.invalid(stage_peak=10 * trace.MIB + 4096, gc_pressure_yields=0)
        self.invalid(stage_peak=10 * trace.MIB + 8192)
        self.invalid(stage_peak=11 * trace.MIB + 4096, write_gc=257, writer_slices=257, gc_pressure_yields=257)
        self.write(self.fields[:-1])
        self.assertNotIn("gc_pressure_yields", trace.metrics(trace.verify(self.csv)))
        self.rows[-1].update(stage_peak=10 * trace.MIB + 4096)
        self.write()
        trace.verify(self.csv)
        self.write(self.fields[:-1])
        with self.assertRaisesRegex(ValueError, "sync backlog"):
            trace.verify(self.csv)

    def test_published_reference_audit(self):
        path = Path(__file__).resolve().parent / "results" / "s6-audit.zip"
        records = []
        for name, rows in trace.traces(path, 96):
            label = Path(name).name
            m = trace.metrics(rows)
            self.assertEqual(m["hot"], int(label.startswith("h")))
            self.assertEqual(m["gc_audit_nodes"], 8192 if label.endswith("-on.csv") else 0)
            self.assertEqual(m["gc_audit_yields"], m["gc_audit_resumes"] + m["gc_audit_invalidations"])
            self.assertEqual(m["live_bytes"], 19 << 30)
            self.assertEqual(m["updates"], 96 * 4096)
            records.append(dict(trace="benchmarks/results/s6-audit.zip/" + label, **m))
        self.assertEqual(len(records), 8)
        out = io.StringIO()
        writer = csv.DictWriter(out, records[0].keys(), lineterminator="\n")
        writer.writeheader()
        writer.writerows(records)
        self.assertEqual(out.getvalue(), path.with_suffix(".csv").read_text())

    def test_suspended_reference_audit(self):
        self.coverage()
        extra = trace.PLANS + trace.PREDICTIONS + ["gc_pressure_yields"] + trace.AUDIT
        self.fields += extra
        for row in self.rows:
            row.update(dict.fromkeys(extra, 0))
            row["gc_audit_nodes"] = 8192
        self.rows[-2].update(write_gc=1, writer_slices=3, gc_audit_yields=3, gc_audit_resumes=2)
        self.rows[-1].update(gc_audit_invalidations=1)
        self.write()
        report = trace.metrics(trace.verify(self.csv))
        self.assertEqual([report[k] for k in trace.AUDIT], [8192, 3, 2, 1])
        self.invalid(gc_audit_resumes=1)
        self.invalid(gc_audit_nodes=256)
        self.invalid(gc_audit_yields=1)
        self.invalid(gc_audit_invalidations=2)
        for budget in (0, 255, 65537):
            for row in self.rows:
                row["gc_audit_nodes"] = budget
            self.write()
            with self.assertRaisesRegex(ValueError, "audit budget"):
                trace.verify(self.csv)

    def test_prediction_lifetime(self):
        self.coverage()
        self.fields += trace.PLANS + trace.PREDICTIONS
        for row in self.rows:
            row.update(dict.fromkeys(trace.PLANS + trace.PREDICTIONS, 0))
        self.rows[-2].update(gc_predictions=1)
        self.rows[-1].update(gc_prediction_matches=1)
        self.write()
        report = trace.metrics(trace.verify(self.csv))
        self.assertEqual([report[k] for k in trace.PREDICTIONS], [1, 1, 0])
        self.invalid(gc_prediction_misses=1)
        self.invalid(gc_predictions=1)
        self.invalid(gc_prediction_matches=-1)
        self.rows[0].update(gc_prediction_matches=1)
        self.rows[-1].update(gc_prediction_matches=0)
        self.write()
        with self.assertRaisesRegex(ValueError, "outstanding prediction"):
            trace.verify(self.csv)

    def test_coverage_legacy_zip(self):
        self.coverage()
        current = self.csv.read_bytes()
        self.write(self.fields[:-len(trace.OVERLAP)])
        self.assertNotIn("worst_request_peer_count", trace.metrics(trace.verify(self.csv)))
        path = self.csv.with_suffix(".zip")
        with zipfile.ZipFile(path, "w") as bundle:
            for name, data in (("a", self.csv.read_bytes()), ("b", current)):
                bundle.writestr(name + ".csv", data)
                bundle.writestr(name + ".log", self.proof)
        result = subprocess.run([sys.executable, "-B", trace.__file__, "--csv", str(path)],
                                check=True, capture_output=True, text=True)
        old, new = csv.DictReader(io.StringIO(result.stdout))
        self.assertEqual(old["worst_request_guard_peer_ms"], "")
        self.assertEqual(new["worst_request_guard_peer_ms"], "0.025")

    def test_queue(self):
        for key, value in (("fair", 1), ("grace_ms", 21), ("passes", 5000), ("pending_peak", 5),
                           ("pending_peak", 2), ("max_peers", 4096), ("peers_p99", 4),
                           ("gate_p99_us", 90), ("gate_max_us", 120), ("guard_max_us", 20),
                           ("sync_gate_us", 5), ("gate_max_us", "NaN")):
            self.invalid(**{key: value})

    def test_packed_traces(self):
        path = self.csv.with_suffix(".zip")
        with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as bundle:
            for stem in ("b-1", "a_2"):
                bundle.write(self.csv, stem + ".csv")
                bundle.write(self.log, stem + ".log")
        expected = trace.verify(self.csv)
        self.assertEqual(list(trace.traces(path, 6)),
                         [(f"{path.as_posix()}/{s}.csv", expected) for s in ("a_2", "b-1")])
        self.assertEqual(list(trace.traces(self.csv)), [(self.csv.as_posix(), expected)])
        with self.assertRaisesRegex(ValueError, "a_2: wrong batch count"):
            list(trace.traces(path, 7))

    def test_reject_partial_or_ambiguous_archive(self):
        path = self.csv.with_suffix(".zip")
        pair = [("a.csv", self.csv.read_bytes()), ("a.log", self.log.read_bytes())]
        for entries in ([], pair[:1], pair[1:], pair + [("extra.log", b"")],
                        pair + [("other", b"")], pair + [("dir/a.csv", b"")],
                        [pair[0], ("a.log", b"incomplete")]):
            with self.subTest(names=[n for n, _ in entries]):
                with zipfile.ZipFile(path, "w") as bundle:
                    for name, data in entries:
                        bundle.writestr(name, data)
                with self.assertRaises(ValueError):
                    list(trace.traces(path))
        with zipfile.ZipFile(path, "w") as bundle:
            for name, data in pair:
                bundle.writestr(name, data)
            with self.assertWarns(UserWarning):
                bundle.writestr(*pair[1])
        with self.assertRaisesRegex(ValueError, "duplicate"):
            list(trace.traces(path))

    def test_incomplete_or_mismatched_proof(self):
        raw = self.csv.read_bytes()
        for bad in (raw[:-1], raw[:-15] + b"\n", raw.rsplit(b"\n", 2)[0] + b"\n", raw + b"\n"):
            self.csv.write_bytes(bad)
            with self.assertRaises(ValueError):
                trace.verify(self.csv)
        self.csv.write_bytes(raw)
        for proof in (self.proof[:-1], self.proof.splitlines()[0] + "\n", self.proof.replace("24576", "24575"),
                      self.proof.replace("2550136832", "123"), self.proof.replace("blocked=1", "blocked=0"),
                      self.proof + "Exit status: 1\n", self.proof * 2):
            self.log.write_text(proof)
            with self.subTest(proof=proof), self.assertRaises(ValueError):
                trace.verify(self.csv)
        self.log.write_text(self.proof)
        with self.assertRaises(ValueError):
            trace.verify(self.csv, 7)


if __name__ == "__main__":
    unittest.main()
