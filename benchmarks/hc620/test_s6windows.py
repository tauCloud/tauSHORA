"""Synthetic online sampling and offline reconciliation. No FUSE or devices."""

from copy import deepcopy
import json
import subprocess
import unittest
from unittest.mock import patch

from s6candidate_report import PROFILE
from s6dispatch_report import FIELDS
from s6windows import Windows, audit

NAMES = ("seed", "read-qd32", "check", "idle")


def example(mode=None, parallel=True, depth=4, profile=False):
    # Window, operation, queue-inclusive wait, hold, hint, ring.
    # A later hinted read ties the original 30 ns maximum, but has a
    # different transport and phase breakdown. The earlier maximum wins.
    samples = [(1, "write", 5, 22, 0, 1), (1, "sync", 2, 30, 0, 0), (1, "read", 20, 10, 0, 1),
               (2, "read", 4, 18, 8, 0), (2, "read", 3, 20, 0, 1), (3, "sync", 1, 50, 0, 1)]

    def counters(events):
        stats = {"fuse_uring_depth": depth} if depth else {}
        for op in ("read", "write", "sync"):
            t = dict.fromkeys(FIELDS, 0)
            if depth:
                t.update(uring=0, worst_uring=0)
            if profile:
                t.update({p + k: 0 for p in ("", "worst_") for k in PROFILE})
            for window, kind, wait, hold, hinted, ring in events:
                if kind != op:
                    continue
                q = int(bool(mode))
                hint = hinted if parallel else 0
                elapsed = wait + hold + hint
                if hint:
                    t.update(hints=1, hint_ns=hint, hint_max_ns=hint, hint_1s=0, worst_hint_ns=0)
                if elapsed > t["total_max_ns"]:
                    t.update(total_max_ns=elapsed, worst_wait_ns=wait, worst_queue_ns=q, worst_lock_ns=wait-q,
                             worst_hold_ns=hold, worst_entered_ns=window*1000 + 10)
                    if depth:
                        t["worst_uring"] = ring
                    if profile:
                        t.update(worst_intervening=window, worst_path_submit_ns=hold - 1)
                    if "hints" in t:
                        t["worst_hint_ns"] = hint
                if depth:
                    t["uring"] += ring
                if profile:
                    t["intervening"] += window
                    t["path_submit_ns"] += hold - 1
                t["count"] += 1
                t["wait_ns"] += wait
                t["queue_ns"] += q
                t["lock_ns"] += wait-q
                t["hold_ns"] += hold
                t["wait_max_ns"] = max(t["wait_max_ns"], wait)
                t["hold_max_ns"] = max(t["hold_max_ns"], hold)
            stats.update({f"request_{op}_{k}": v for k, v in t.items()})
        return stats

    stats = dict(workers=4, **counters(samples))
    if mode:
        stats.update(request_queue_peak=4)
        stats[mode + "_requests"] = 1
    if mode == "adaptive":
        stats.update(request_grace_ms=20, request_grace_passes=2)
    if parallel:
        stats.update(parallel_reads=1)
    rows = []
    for i, name in enumerate(NAMES, 1):
        head = dict(window=i, started_ns=i*1000, crossed=0, in_flight=0)
        begin = dict(head, sampled_ns=i*1000, **counters([]))
        end = dict(head, sampled_ns=i*1000+500, **counters([s for s in samples if s[0] == i]))
        rows.append(dict(name=name, begin=begin, end=end))
    return rows, stats


class Audit(unittest.TestCase):
    def test_path_components(self):
        rows, stats = example(profile=True)
        parts = audit(rows, stats, NAMES)
        reads = parts["read-qd32"]["read"]
        self.assertEqual(reads["intervening"], 4)
        self.assertEqual(reads["worst_intervening"], 2)
        self.assertEqual(reads["path_submit_ns"], 36)
        self.assertEqual(reads["worst_path_submit_ns"], 17)
        for k, value in (("path_close_ns", 2), ("worst_path_submit_ns", 19),
                         ("worst_intervening", 5), ("path_read_ns", -1)):
            broken = deepcopy(rows)
            broken[1]["end"]["request_read_" + k] = value
            with self.assertRaises(RuntimeError):
                audit(broken, stats, NAMES)
        prior, baseline = example()
        for part in ("begin", "end"):
            broken = deepcopy(rows)
            broken[-1][part] = prior[-1][part]
            with self.assertRaises(RuntimeError):
                audit(broken, stats, NAMES)
        with self.assertRaises(RuntimeError):
            audit(rows, baseline, NAMES)
        without_sync = {k: v for k, v in stats.items() if not k.startswith("request_sync_")}
        without_sync.update({k: v for k, v in baseline.items() if k.startswith("request_sync_")})
        with self.assertRaises(RuntimeError):
            audit(rows, without_sync, NAMES)

    def test_modes_and_idle(self):
        for mode in (None, "fair", "adaptive"):
            for depth in (0, 4):
                for parallel in (False, True):
                    rows, stats = example(mode, parallel, depth)
                    parts = audit(rows, stats, NAMES)
                    self.assertEqual(list(parts), list(NAMES))
                    self.assertEqual(parts["seed"]["read"]["hints"], 0)
                    self.assertEqual(parts["read-qd32"]["read"]["hints"], int(parallel))
                    self.assertEqual("uring" in parts["seed"]["write"], bool(depth))
                    self.assertFalse(any(any(t.values()) for t in parts["idle"].values()))
                    if depth:
                        self.assertEqual(parts["read-qd32"]["read"]["uring"], 1)
                        self.assertEqual(parts["seed"]["sync"]["uring"], 0)

    def test_boundaries(self):
        rows, stats = example()
        for bad in ([], rows[1:], rows[::-1], [*rows, rows[-1]], [rows[0], rows[0], *rows[2:]]):
            with self.assertRaises(RuntimeError):
                audit(bad, stats, NAMES)
        for part, key, value in (("begin", "sampled_ns", 1001), ("begin", "in_flight", 1),
                                 ("begin", "window", True), ("begin", "started_ns", -1),
                                 ("begin", "crossed", 1), ("begin", "request_read_count", 1),
                                 ("end", "started_ns", 1001), ("end", "window", 3),
                                 ("end", "in_flight", 1), ("end", "crossed", 1),
                                 ("end", "sampled_ns", 2001), ("end", "fuse_uring_depth", 8),
                                 ("end", "request_sync_worst_entered_ns", 999),
                                 ("end", "request_sync_worst_entered_ns", 1499),
                                 ("end", "request_read_errors", 1), ("end", "socket", 123)):
            bad = deepcopy(rows)
            bad[0][part][key] = value
            with self.subTest(part=part, key=key), self.assertRaises(RuntimeError):
                audit(bad, stats, NAMES)
        rows[0]["begin"] = dict(rows[0]["end"], sampled_ns=1000)
        with self.assertRaises(RuntimeError):
            audit(rows, stats, NAMES)

    def test_timeline_selection_and_idle_mount(self):
        rows, stats = example(depth=0, parallel=False)
        idle = dict(rows[0], end=rows[0]["begin"])
        empty = {k: v for k, v in idle["end"].items() if k.startswith("request_")}
        audit([idle], dict(empty, workers=1), [idle["name"]])
        for names in (NAMES[:-1], NAMES[::-1], ["seed"] * 4):
            with self.assertRaises(RuntimeError):
                audit(rows, stats, names)
        for bad in (dict(rows[0], socket="/private"), dict(rows[0], name="/private")):
            with self.assertRaises(RuntimeError):
                audit([bad, *rows[1:]], stats, [bad["name"], *NAMES[1:]])
        # End before a valid next start but with a callback still pending.
        rows[0]["end"]["sampled_ns"] = 1039
        with self.assertRaisesRegex(RuntimeError, "outside window"):
            audit(rows, stats, NAMES)

    def test_lifetime(self):
        rows, stats = example("fair")
        for key, value in (("request_read_count", 4), ("request_read_hint_ns", 9), ("request_read_uring", 1),
                           ("request_read_worst_entered_ns", 2010), ("request_read_worst_uring", 0),
                           ("request_read_hold_max_ns", 19), ("request_read_hint_1s", 1),
                           ("request_sync_hold_ns", 81), ("request_sync_reply_errors", 1),
                           ("request_write_count", True), ("request_write_worst_errno", -1),
                           ("request_read_queue_ns", 2**64), ("request_delete_count", 0),
                           ("adaptive_requests", 1), ("fair_requests", 0), ("parallel_reads", 0),
                           ("request_queue_peak", 517), ("request_queue_peak", 0), ("fuse_uring_depth", 0)):
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                audit(rows, dict(stats, **{key: value}), NAMES)
        # All fields describe a real, tied callback, just not the first.
        stats.update(request_read_worst_entered_ns=2010, request_read_worst_hint_ns=8,
                     request_read_worst_hold_ns=18, request_read_worst_uring=0,
                     request_read_worst_wait_ns=4, request_read_worst_lock_ns=3)
        with self.assertRaisesRegex(RuntimeError, "lifetime mismatch"):
            audit(rows, stats, NAMES)

    def test_hint_transport_and_empty_tampering(self):
        rows, stats = example("adaptive")
        for key in ("request_grace_ms", "request_grace_passes", "parallel_reads", "request_read_hints",
                    "request_read_worst_hint_ns", "request_write_uring"):
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                audit(rows, {k: v for k, v in stats.items() if k != key}, NAMES)
        for i, key, value in ((0, "request_read_uring", 2), (0, "request_read_worst_uring", 0),
                              (0, "request_sync_worst_uring", 1), (1, "request_read_worst_hint_ns", 7),
                              (3, "request_read_hold_ns", 1), (3, "request_write_worst_uring", 1)):
            bad = deepcopy(rows)
            bad[i]["end"][key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                audit(bad, stats, NAMES)


class Collector(unittest.TestCase):
    def test_capture(self):
        rows, stats = example()
        w = Windows("shora", "/private/socket")
        replies = [report for row in rows for report in (row["begin"], row["end"])]
        replies.insert(1, dict(rows[0]["end"], in_flight=1))
        with patch("subprocess.check_output", side_effect=map(json.dumps, replies)) as run, patch("time.sleep"):
            for name in NAMES:
                with w.phase(name):
                    pass
        self.assertEqual(run.call_args_list[0].args[0], ["shora", "fs", "admin", "/private/socket", "requests", "begin"])
        self.assertEqual(run.call_args_list[1].args[0][-1], "requests")
        self.assertEqual(w.rows, rows)
        self.assertNotIn("private", json.dumps(w.rows))
        audit(w.rows, stats, NAMES)

    def test_phase_order(self):
        w = Windows("shora", "socket")
        first, second = example()[0][:2]
        replies = (first["begin"], first["end"], second["begin"], dict(second["end"], crossed=1))
        with patch("subprocess.check_output", side_effect=map(json.dumps, replies)):
            with w.phase(first["name"]):
                with self.assertRaises(RuntimeError), w.phase("nested"):
                    pass
            for invalid in (first["name"], "two/three", ""):
                with self.assertRaises(RuntimeError), w.phase(invalid):
                    pass
            with self.assertRaises(RuntimeError), w.phase(second["name"]):
                pass
        self.assertEqual(w.rows, [first])

    def test_failure_cannot_publish(self):
        row = example()[0][0]
        w = Windows("shora", "/private/socket")
        with patch("subprocess.check_output", return_value=json.dumps(row["begin"])) as run:
            with self.assertRaisesRegex(ValueError, "body"):
                with w.phase("seed"):
                    raise ValueError("body")
            with self.assertRaises(RuntimeError), w.phase("retry"):
                pass
            self.assertEqual(run.call_count, 1)
        self.assertFalse(w.rows)
        for invalid in (dict(row["end"], crossed=1), dict(row["end"], request_sync_errors=1)):
            w = Windows("shora", "socket")
            with patch("subprocess.check_output", side_effect=map(json.dumps, (row["begin"], invalid))):
                with self.assertRaises(RuntimeError), w.phase("bad"):
                    pass
            self.assertFalse(w.rows)

    def test_idle_timeout_and_redaction(self):
        row = example()[0][0]
        w = Windows("shora", "socket", timeout=1)
        replies = [row["begin"], dict(row["end"], in_flight=1)]
        with (patch("subprocess.check_output", side_effect=map(json.dumps, replies)), patch("time.sleep"),
             patch("time.monotonic", side_effect=(0, .1, 1.1))):
            with self.assertRaisesRegex(RuntimeError, "unfinished"), w.phase("test"):
                pass
        self.assertFalse(w.rows)
        for response in (subprocess.TimeoutExpired("/private", 3), subprocess.CalledProcessError(1, "/private"),
                         '{"window":1,"window":2}', "/private/not-json"):
            w = Windows("shora", "/private")
            with patch("subprocess.check_output", side_effect=[response]):
                with self.assertRaisesRegex(RuntimeError, "^request snapshot failed$"), w.phase("test"):
                    pass
            self.assertFalse(w.rows)


if __name__ == "__main__":
    unittest.main()
