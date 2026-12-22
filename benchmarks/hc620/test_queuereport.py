"""Reject impossible timings and double-counted submission windows."""
import unittest

import queuereport as report


class QueueTiming(unittest.TestCase):
    def test_final_group_after_empty_second(self):
        seconds = [(0, "write", 1, 910, 910, 910), (1, "write", 0, 0, 0, 0),
                   (2, "write", 31, 2040, 2040, 1130)]
        self.assertEqual(report.split_tail(seconds, [(2040, 31)], 32), (910, 1130))
        self.assertEqual(report.split_tail(seconds, [(2040, 31)], 16), (1130, None))
        seconds[-1] = (2, "write", 32, 2040, 2100, 1130)
        self.assertEqual(report.split_tail(seconds, [(2040, 1), (2100, 31)], 32), (1130, 60))
        for bad in ([], [(2100, 32)], [(2040, 1), (2100, 30)],
                    [(2040, 1), (2040, 1), (2100, 30)]):
            with self.assertRaises(ValueError):
                report.split_tail(seconds, bad, 32)

    def test_dispatch(self):
        line = "block_queue end_unix_ns=150 elapsed_ns=100 held_ns=96 ready=31 completed=31 batch=0"
        event, = report.events(["block_sample unrelated", line])
        self.assertEqual((event["held_ns"], event["completed"]), (96, 31))
        for bad in ("held_ns=101", "ready=30", "batch=1", "completed=0", "end_unix_ns=149"):
            fields = [bad if key.startswith(bad.split("=")[0]+"=") else key for key in line.split()]
            with self.assertRaises(ValueError):
                list(report.events([line, " ".join(fields)]))

    def test_nested_times(self):
        stage = {"max_window_ns": 90}
        for phase in ("write", "flush", "verify"):
            stage.update({phase+"_ns": 100, phase+"_submit_ns": 5, phase+"_wait_ns": 90})
        self.assertEqual(report.waits(stage)["verify_wait_ms"], 90/1e6)
        for bad in ({"verify_submit_ns": 11}, {"flush_wait_ns": -1}, {"max_window_ns": 101}):
            with self.assertRaises(ValueError):
                report.waits(stage | bad)
        self.assertEqual(report.overlap(200, 900, 300, 1000), 600)
        self.assertEqual(report.overlap(200, 900, 900, 1000), 0)
