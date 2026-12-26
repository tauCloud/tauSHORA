"""Exercise scheduling and attribution checks on top of trace verification."""

import unittest
from pathlib import Path
from unittest.mock import patch

import shorafs_pairs as pairs


class Schedules(unittest.TestCase):
    def test_tails_by_region(self):
        row = dict(calls=4096, batch=1, request_p99_us=200, request_max_us=1_200_000,
                   request_ge_s=2, wait_ge_s=1, hold_ge_s=0,
                   worst_request_gate_us=1_100_000, worst_request_guard_us=90_000,
                   worst_request_hold_us=10_000, sync_wait_us=400_000, sync_hold_us=600_000,
                   sync_us=500_000, sync_gc=0, sync_drain_ns=400_000_000,
                   sync_barrier_ns=10, sync_checkpoint_ns=10_000, sync_cpu_ns=400)
        for actor in pairs.trace.ACTORS:
            for field in ("resets", "blocking", "slices"):
                row[actor + "_" + field] = 0
        slow = dict(row, request_max_us=500, request_ge_s=0, wait_ge_s=0, batch=2,
                    worst_request_gate_us=0, worst_request_guard_us=100, worst_request_hold_us=400,
                    sync_wait_us=1, sync_hold_us=1_800_000, sync_us=1_700_000,
                    sync_drain_ns=1_600_000_000, sync_gc=1, sync_slices=3, sync_blocking=2)
        other = dict(row, worker_slices=2, batch=3)
        fast = dict(row, sync_hold_us=599_999, batch=4)
        pooled = pairs.tails(("uniform", "new"), [("b", [slow, other]), ("a", [row, fast])])
        self.assertEqual((pooled["runs"], pooled["writes"], pooled["syncs"]), (2, 16384, 4))
        self.assertEqual((pooled["request_trace"], pooled["request_batch"], pooled["request_ge_s"],
                          pooled["worst_request_gate_ms"]), ("a", 1, 6, 1100))
        self.assertEqual((pooled["sync_trace"], pooled["sync_batch"], pooled["sync_max_ms"],
                          pooled["worst_sync_drain_ms"]), ("b", 2, 1800.001, 1600))
        self.assertEqual((pooled["sync_ge_s"], pooled["slow_sync_service_ge_s"],
                          pooled["slow_sync_blocking"], pooled["slow_sync_gc"],
                          pooled["slow_sync_no_batch_gc"]), (3, 1, 1, 1, 1))
        with patch.object(pairs.trace, "traces", return_value=[]):
            with self.assertRaisesRegex(ValueError, "missing traces"):
                pairs.compare("lead", Path("missing"), by_region=True)

    def test_design(self):
        for exp, size in zip(pairs.EXPERIMENTS, (32, 64, 64, 8, 64, 64, 64, 64, 64), strict=True):
            with self.subTest(exp=exp):
                schedule = pairs.schedule(exp)
                self.assertEqual(len(schedule), size)
                for key, (profile, cache, arm, i) in schedule.copy().items():
                    row = dict(hot=int(profile.startswith("h")), writers=int(profile[1]),
                               stage_tree_cache=int(cache == "on"), fair=int(profile[2] == "f"),
                               adaptive=int(profile[2] == "a"), smoke=int(exp == "small-gc"),
                               worst_request_index=1)
                    if exp in ("pace", "small-gc", "lead", "scan", "fragments", "forecast", "fragments256"):
                        row["sync_dirty_before"] = 0
                    if exp in ("scan", "fragments", "forecast", "fragments256"):
                        row.update(dict.fromkeys(pairs.trace.OVERLAP, 0))
                    if exp in ("fragments", "forecast", "fragments256"):
                        row.update(dict.fromkeys(pairs.trace.PLANS, 0))
                    if exp in ("forecast", "fragments256"):
                        row.update(dict.fromkeys(pairs.trace.PREDICTIONS, 0))
                    group = pairs.validate(exp, key, [row], schedule)
                    self.assertEqual(group, (profile, "paired" if exp == "cache" else cache, arm, i))
                self.assertFalse(schedule)

    def test_mixed_policy(self):
        row = dict(hot=0, writers=4, fair=1, adaptive=0, stage_tree_cache=0, smoke=0,
                   worst_request_index=1)
        for field in ("hot", "writers", "fair", "adaptive", "stage_tree_cache", "smoke"):
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, "wrong workload"):
                pairs.validate("cache", "u4f-0-off", [dict(row, **{field: 1 - row[field]})],
                               pairs.schedule("cache"))
        for name in ("u4f-1-off", "u4f-0-on", "wrong"):
            with self.assertRaisesRegex(ValueError, "unexpected trace"):
                pairs.validate("cache", name, [row], pairs.schedule("cache"))
        for exp in ("pace", "lead"):
            with self.subTest(exp=exp), self.assertRaisesRegex(ValueError, "instrumentation"):
                pairs.validate(exp, "u4f-off-0-old", [row], pairs.schedule(exp))
        stage = dict(row, sync_dirty_before=0)
        overlap = dict(stage, **dict.fromkeys(pairs.trace.OVERLAP, 0))
        plans = dict(overlap, **dict.fromkeys(pairs.trace.PLANS, 0))
        predicted = dict(plans, **dict.fromkeys(pairs.trace.PREDICTIONS, 0))
        with self.assertRaisesRegex(ValueError, "drain instrumentation"):
            pairs.validate("forecast", "u4f-off-0-old", [dict(predicted, gc_pressure_yields=0)],
                           pairs.schedule("forecast"))
        for exp, key in (("forecast", "f256-u4f-off-0-old"), ("fragments256", "u4f-off-0-old")):
            with self.assertRaisesRegex(ValueError, "unexpected trace"):
                pairs.validate(exp, key, [predicted], pairs.schedule(exp))
        with self.assertRaisesRegex(ValueError, "instrumentation"):
            pairs.validate("fragments256", "f256-u4f-off-0-old", [plans], pairs.schedule("fragments256"))
        group = pairs.validate("fragments256", "f256-u4f-off-0-old", [dict(predicted, gc_predictions=3)],
                               pairs.schedule("fragments256"))
        self.assertEqual(group, ("u4f", "off", "old", 0))
        for exp, bad in (("scan", plans), ("fragments", overlap), ("fragments", predicted), ("forecast", plans)):
            with self.subTest(exp=exp), self.assertRaisesRegex(ValueError, "instrumentation"):
                pairs.validate(exp, "u4f-off-0-old", [bad], pairs.schedule(exp))
        for exp, valid, key in (("fragments", plans, "gc_fragment_plans"),
                                ("forecast", predicted, "gc_predictions")):
            with self.subTest(exp=exp), self.assertRaisesRegex(ValueError, "optimization in control"):
                pairs.validate(exp, "u4f-off-0-old", [valid, dict(valid, **{key: 1})], pairs.schedule(exp))
        for exp, bad in (("lead", overlap), ("scan", stage)):
            with self.subTest(exp=exp), self.assertRaisesRegex(ValueError, "admission instrumentation"):
                pairs.validate(exp, "u4f-off-0-old", [bad], pairs.schedule(exp))
        with self.assertRaisesRegex(ValueError, "request details"):
            pairs.validate("cache", "u4f-0-off", [{k: v for k, v in row.items() if k != "worst_request_index"}],
                           pairs.schedule("cache"))

    def test_missing_and_duplicate(self):
        with patch.object(pairs.trace, "traces", return_value=[]):
            with self.assertRaisesRegex(ValueError, "missing traces"):
                pairs.compare("editor", Path("missing.zip"))
        row = dict(hot=1, writers=1, fair=0, adaptive=0, stage_tree_cache=1, smoke=0, worst_request_index=1)
        schedule = pairs.schedule("cache")
        pairs.validate("cache", "h1d-0-on", [row], schedule)
        with self.assertRaisesRegex(ValueError, "unexpected trace"):
            pairs.validate("cache", "h1d-0-on", [row], schedule)

    def test_extremes_keep_their_own_labels(self):
        run = dict(worst_batch_p99_ms=3, request_max_ms=1000, request_ge_s=1, sync_max_ms=9,
                   sync_ge_s=0, updates=8, batches=4, sync_blocking=1, worker_resets=2, MiB_s=10,
                   worst_request_batch=2, worst_sync_batch=3)
        other = dict(run, request_max_ms=12, request_ge_s=0, sync_max_ms=2010, sync_ge_s=2,
                     worst_batch_p99_ms=4, MiB_s=24)
        group = ("u4a", "on", "new")
        rec = pairs.summary(group, [(2, "later", other), (1, "earlier", run)])
        self.assertEqual((rec["request_trace"], rec["request_batch"], rec["request_ge_s"]), ("earlier", 2, 1))
        self.assertEqual((rec["sync_trace"], rec["sync_batch"], rec["sync_ge_s"]), ("later", 3, 2))
        self.assertEqual((rec["first_MiB_s"], rec["median_MiB_s"], rec["worst_batch_p99_ms"]), (10, 17, 4))
        for record, delay in ((run, 1), (other, 2)):
            for field in pairs.trace.OVERLAP:
                record[field[:-2] + "ms" if field.endswith("_ns") else field] = 0
            record.update(worst_request_gate_peer_ms=delay, worst_request_peer_count=1,
                          worst_request_peer_max_ms=delay, worst_request_peers=1,
                          worst_request_gate_ms=delay, worst_request_guard_ms=0, worst_request_hold_ms=1)
        attributed = pairs.summary(group, [(2, "later", other), (1, "earlier", run)])
        self.assertEqual((attributed["worst_request_gate_peer_ms"], attributed["worst_request_gate_ms"]), (1, 1))
        with self.assertRaisesRegex(ValueError, "invalid pair"):
            pairs.summary(group, [(0, "first", run), (1, "second", other)])


if __name__ == "__main__":
    unittest.main()
