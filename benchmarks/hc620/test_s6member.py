"""Pair Linux counters with callback windows without opening a device."""

from copy import deepcopy
import json
import subprocess
import unittest
from unittest.mock import patch

import s6member as timing
from test_s6windows import NAMES, example


def sample(t, n):
    members = [{op: dict.fromkeys(timing.COUNTERS, 0) for op in timing.OPS} for _ in range(4)]
    if n:
        members[1]["data_read"].update(calls=n, bytes=n * 4096, total_ns=23 + 9 * n, max_ns=32)
        members[3]["metadata_fua"].update(calls=n, failures=1, bytes=(n - 1) * 512, failed_bytes=512,
                                          total_ns=12 * n, max_ns=12)
    return dict(begin_ns=t, end_ns=t + 1, inputs=members)


def trial():
    rows, stats = example()
    members = [dict(name=name, begin=sample(i * 1000 - 5, 2 * i - 2), end=sample(i * 1000 + 510, 2 * i))
               for i, name in enumerate(NAMES, 1)]
    return dict(windows=rows, stats=dict(stats, member_io=sample(4800, 9)), members=members)


class Timing(unittest.TestCase):
    def test_bounds_and_failures(self):
        rows = timing.audit(trial(), NAMES)
        self.assertEqual(len(rows), len(NAMES) * 4 * 12)
        reads = [r for r in rows if r["input"] == 1 and r["operation"] == "data_read"]
        self.assertEqual([r["bytes"] for r in reads], [8192] * len(NAMES))
        self.assertEqual([(r["peak_min_ns"], r["peak_max_ns"]) for r in reads],
                         [(32, 32), (9, 18), (9, 18), (9, 18)])
        first = next(r for r in rows if r["failed_bytes"])
        self.assertEqual((first["operation"], first["failures"], first["failed_bytes"]),
                         ("metadata_fua", 1, 512))
        self.assertEqual(sum(r["failures"] for r in rows), 1)
        self.assertTrue(all(r["peak_max_ns"] == 0 for r in rows if not r["calls"]))

    def test_inconsistent_counters(self):
        for change in (dict(calls=True), dict(calls=2**64), dict(calls=-1), dict(calls=2, failures=3),
                       dict(failed_bytes=512), dict(bytes=7), dict(max_ns=50), dict(total_ns=1000),
                       dict(max_ns=2), dict(detail="extra")):
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                rec = trial()
                rec["members"][0]["end"]["inputs"][1]["data_read"].update(change)
                timing.audit(rec, NAMES)

    def test_lifetime_and_boundaries(self):
        for change in (lambda r: r["members"].pop(),
                       lambda r: r["members"][1].update(name="seed"),
                       lambda r: r["windows"][0]["end"].update(window=3),
                       lambda r: r["members"][0]["begin"].update(end_ns=1001),
                       lambda r: r["members"][0]["end"].update(begin_ns=1499),
                       lambda r: r["members"][1]["begin"].update(begin_ns=1510),
                       lambda r: r["members"][1]["begin"]["inputs"].pop(),
                       lambda r: r["members"][1]["begin"]["inputs"][3].pop("data_fua"),
                       lambda r: r["members"][1]["begin"]["inputs"][1]["data_read"].update(total_ns=42),
                       lambda r: r["members"][1]["end"]["inputs"][1]["data_read"].update(max_ns=33),
                       lambda r: r["members"][1]["end"]["inputs"][0]["flush"].update(calls=1, bytes=512),
                       lambda r: r["stats"].update(member_io=sample(5000, 7))):
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                rec = trial()
                change(rec)
                timing.audit(rec, NAMES)

    def test_collection_order(self):
        record = trial()
        data = [json.dumps(piece) for req, io in zip(record["windows"], record["members"], strict=True)
                for piece in (io["begin"], req["begin"], req["end"], io["end"])]
        stats = deepcopy(record["stats"])
        with patch("subprocess.check_output", side_effect=data) as command:
            capture = timing.MemberWindows("shora", "socket")
            for name in NAMES:
                with capture.phase(name):
                    pass
            self.assertEqual(capture.record(stats, NAMES), record)
            self.assertEqual(stats, record["stats"])
            self.assertEqual([c.args[0][4:] for c in command.call_args_list],
                             [["member-io"], ["requests", "begin"], ["requests"], ["member-io"]] * len(NAMES))

    def test_no_partial_retry(self):
        with patch("subprocess.check_output", side_effect=subprocess.TimeoutExpired("private-path", 1)):
            capture = timing.MemberWindows("shora", "socket")
            for reason in ("member snapshot failed", "unfinished member window"):
                with self.assertRaisesRegex(RuntimeError, reason):
                    with capture.phase("read"):
                        self.fail("callback started after failed sampling")


if __name__ == "__main__":
    unittest.main()
