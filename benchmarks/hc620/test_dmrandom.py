"""Offline regression tests for the four cached random jobs per pair."""
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import dmrandom
import fsbench
from test_acceptance import sample


def random_result(name, depth, rw):
    lat = {"mean": 1_250_000, "max": 35_000_000,
           "percentile": {f"{p:.6f}": i * 1_000_000 for i, p in enumerate((50, 95, 99, 99.9), 1)}}
    job = {"jobname": name + "-FILE", "job options": {}, "error": 0,
           "read": {"io_bytes": 0}, "write": {"io_bytes": 0}}
    job[rw[4:]] = dict(runtime=60000, total_ios=12000, io_bytes=12000 * 4096, iops=200, lat_ns=lat)
    return {"jobs": [job], "global options": dmrandom.options(depth, rw)}


class Random(unittest.TestCase):
    def test_rates_and_latency(self):
        for case in dmrandom.cases("test"):
            data = random_result(*case)
            rates = dmrandom.sample(data, *case)
            self.assertEqual((rates["iops"], rates["mean_ms"], rates["p999_ms"]), (200, 1.25, 4))
            self.assertEqual(rates["MiB_s"], 0.78125)
            data["global options"]["ramp_time"] = "0"
            with self.assertRaises(ValueError):
                dmrandom.sample(data, *case)

    def test_ramp_boundary(self):
        case = ("probe", 32, "randread")
        data = random_result(*case)
        data["jobs"][0]["read"]["io_bytes"] += 32 * 4096
        dmrandom.sample(data, *case)
        data["jobs"][0]["read"]["io_bytes"] += 4096
        with self.assertRaises(ValueError):
            dmrandom.sample(data, *case)

    def test_inconsistent_stats(self):
        case = ("probe", 32, "randwrite")
        for field, value in (("runtime", 59000), ("iops", 204), ("io_bytes", 1), ("total_ios", 0)):
            data = random_result(*case)
            data["jobs"][0]["write"][field] = value
            with self.assertRaises(ValueError):
                dmrandom.sample(data, *case)
        data = random_result(*case)
        data["jobs"][0]["read"]["io_bytes"] = 4096
        with self.assertRaises(ValueError):
            dmrandom.sample(data, *case)

    def test_sequential_then_random(self):
        with (tempfile.TemporaryDirectory() as tmp, patch.object(Path, "is_mount", return_value=True),
              patch.object(fsbench, "errors", return_value=[0] * 4),
              patch.object(fsbench, "counters", return_value=[[0] * 17] * 4),
              patch.object(fsbench, "fingerprint", return_value="verified"),
              patch.object(fsbench.subprocess, "run") as run):
            root = Path(tmp)
            (root / "results").mkdir()
            order = []

            def fio(args, *, input, **kwargs):
                opts = dict(line.split("=", 1) for line in input.splitlines() if "=" in line)
                op, depth = opts["rw"], int(opts["iodepth"])
                order.append((op, depth))
                self.assertEqual("--readonly" in args, op.endswith("read"))
                self.assertEqual("end_fsync" in opts, op == "write")
                self.assertEqual(opts["filename"], str(root / "payload"))
                output, = [Path(k[9:]) for k in args if k.startswith("--output=")]
                result = (random_result(output.stem, depth, op) if op.startswith("rand")
                          else sample("raid5", "dm-xfs", op))
                output.write_text(json.dumps(result))
                return subprocess.CompletedProcess(args, 0)

            run.side_effect = fio
            for stack in ("xfs", "btrfs"):
                with self.assertRaisesRegex(ValueError, "random overwrite"):
                    fsbench.measure_pair(root, range(4), "raid5", stack, 1, root, None, None, cached_random=True)
            fsbench.measure_pair(root, range(4), "raid5", "dm-xfs", 1, root, lambda *a: None,
                                 lambda *a: None, cached_random=True)
            self.assertEqual(order, [("write", 16), ("read", 16), ("randread", 1), ("randwrite", 1),
                                     ("randread", 32), ("randwrite", 32)])

    def test_summary_keeps_cache_modes_and_depths_separate(self):
        from dmreport import jobs, summary

        self.assertEqual(len(list(jobs("test", False))), 2)
        self.assertEqual(len(list(jobs("test", True))), 6)
        records = []
        for mode, depth in (("off", 16), ("on", 16), ("on", 1), ("on", 32)):
            for rep, rate in enumerate((210, 200, 350), 1):
                records.append(dict(layout="raid10", fs="xfs", dm_cache=mode,
                                    op="read" if depth == 16 else "randread", qd=depth,
                                    rep=rep, iops=rate, MiB_s=rate, mean_ms=2, p50_ms=1, p95_ms=3,
                                    p99_ms=4 * rep, p999_ms=15, max_ms=20, hit_pct="" if mode == "off" else 20))
        values = list(summary(records))
        self.assertEqual(len(values), 4)
        self.assertTrue(all(r["median_iops"] == 210 and r["worst_p99_ms"] == 12 for r in values))
        with self.assertRaises(ValueError):
            list(summary(records[:-1]))
