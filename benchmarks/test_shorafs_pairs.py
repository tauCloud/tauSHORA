"""Exercise scheduling and attribution checks on top of trace verification."""

import unittest
from pathlib import Path
from unittest.mock import patch

import shorafs_pairs as pairs


class Schedules(unittest.TestCase):
    def test_design(self):
        for exp, size in zip(pairs.EXPERIMENTS, (32, 64, 64, 8, 64, 64), strict=True):
            with self.subTest(exp=exp):
                schedule = pairs.schedule(exp)
                self.assertEqual(len(schedule), size)
                for key, (profile, cache, arm, i) in schedule.copy().items():
                    row = dict(hot=int(profile.startswith("h")), writers=int(profile[1]),
                               stage_tree_cache=int(cache == "on"), fair=int(profile[2] == "f"),
                               adaptive=int(profile[2] == "a"), smoke=int(exp == "small-gc"),
                               worst_request_index=1)
                    if exp in ("pace", "small-gc", "lead", "scan"):
                        row["sync_dirty_before"] = 0
                    if exp == "scan":
                        row.update(dict.fromkeys(pairs.trace.OVERLAP, 0))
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
