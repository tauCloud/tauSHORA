"""Synthetic coverage of S6 offset modelling. No fio, devices or input logs."""

import io
import json
import unittest
from unittest.mock import patch

import s6readprofile as profile


def rows(*events):
    return io.StringIO("\n".join(["fio version 3 iolog", "0 virtual add", "1 virtual open",
                                  *events, "42 virtual close"]))


class ReadProfile(unittest.TestCase):
    def test_trace(self):
        line = "2 virtual read 4096 4096"
        self.assertEqual(profile.trace(rows(line, "3 virtual read 0 4096"), "read", 2), [1, 0])
        for stream, count in [
                (rows(line), 2), (rows(line, line), 2), (rows(line), 0),
                (rows("2 virtual write 4096 4096"), 1), (rows("2 other read 4096 4096"), 1),
                (rows("2 virtual read 4 4096"), 1), (rows("2 virtual read 4096 8192"), 1),
                (rows("2 virtual read 34359738368 4096"), 1), (io.StringIO("fio version 2 iolog"), 1)]:
            with self.subTest(count=count), self.assertRaises(ValueError):
                profile.trace(stream, "read", count)

    def test_generated_trace_is_null_and_bounded(self):
        with patch.object(profile.subprocess, "run") as runner:
            runner.return_value.stdout = json.dumps({"fio version": "fio-3.36", "jobs": [
                {"error": 0, "write": {"io_bytes": 8192}}]})
            with patch.object(profile.Path, "open", return_value=rows(
                    "2 virtual write 4096 4096", "3 virtual write 0 4096")):
                self.assertEqual(profile.generate("write", 1, 2, profile.SEED), ("fio-3.36", [1, 0]))
            argv, = runner.call_args.args
            self.assertIn("--ioengine=null", argv)
            self.assertIn("--filename=virtual", argv)
            self.assertIn("--io_size=8192", argv)
            for bad in (("read", 2, 2), ("trim", 1, 2), ("write", 32, 0)):
                with self.assertRaises(ValueError):
                    profile.generate(*bad, profile.SEED)
            self.assertEqual(runner.call_count, 1)

    def test_cold_and_packed(self):
        writes = [32 * i for i in range(18)]
        read = writes + [9, 77]
        self.assertEqual(profile.model([], read)["shard_reads"], 18)
        self.assertEqual(profile.model(writes, read),
                         dict(reads=20, overlap=18, shard_reads=4, shard_hits=16))
        self.assertEqual(profile.model(writes, read, shards=0)["shard_reads"], 20)
        self.assertEqual(profile.model([], [0, 32, 1], shards=1)["shard_reads"], 3)
        self.assertEqual(profile.model([], [0, 32, 1], shards=2)["shard_reads"], 2)
        with self.assertRaises(ValueError):
            profile.model([3, 3], [3])

    def test_recent_and_slot_alias(self):
        self.assertEqual(profile.first_pass_fills([0, 1, profile.SLOTS, 8]), 2)
        self.assertEqual(profile.first_pass_fills([3, 2, 4]), 1)
        self.assertEqual(profile.first_pass_fills([0, *range(8, 8 * 17, 8), 1]), 18)

    def test_controls_and_filtering(self):
        calls = [("fio-3.36", seq) for seq in ([16], [16, 48], [16, 48, 80], [32, 64, 96])]
        with patch.object(profile, "generate", side_effect=calls):
            result = profile.replay()
        self.assertEqual(result["file_stacks"], 4)
        self.assertTrue(result["equal_write_prefix"])
        self.assertEqual(result["qd32"]["overlap"], 2)
        self.assertEqual(result["qd32_other_seed"]["overlap"], 0)
        with patch.object(profile, "generate", side_effect=calls[:-1] + [("fio-3.39", [1])]):
            with self.assertRaises(ValueError):
                profile.replay()

        check = dict(session="private", layout="raid10", rep=1, status="verified",
                     tier_qd1_eligible=5, tier_qd1_hits=2)
        row = dict(session="private", stack="shorafs-t1", workload="randread-qd1", op="randread",
                   qd=1, fio_version="fio-3.39", ios=4, latency_ios=4, iops=4, p50_ms=2,
                   p99_ms=3, p999_ms=4, max_ms=5, io_bytes=16384, hdd_read_ios=3,
                   hdd_read_sectors=384, optane_read_ios=2)
        tables = ([row, dict(row, session="not-verified")], [check], [], [])
        with patch.object(profile.s6report, "load", return_value=tables):
            item, = profile.observed(None)
        self.assertEqual((item["measured_blocks"], item["eligible"], item["hits"]), (4, 5, 2))
        self.assertNotIn("private", json.dumps(item))
        self.assertNotIn("tier_writes", item)

        row["name"] = "read"
        tables[-1].append(dict(name="read", slat_n=4, clat_n=4, slat_max_ms=1, clat_max_ms=5,
                               latency_ge_2000_ms_pct=0, iops_min=3, iops_max=5, tier_writes=2,
                               live_bytes=32 << 30, written_bytes=32 << 30, unrelated="private"))
        with patch.object(profile.s6report, "load", return_value=tables):
            item, = profile.observed(None)
        self.assertEqual((item["slat_max_ms"], item["clat_max_ms"], item["tier_writes"]), (1, 5, 2))
        self.assertNotIn("private", json.dumps(item))


if __name__ == "__main__":
    unittest.main()
