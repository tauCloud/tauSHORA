"""No block devices needed. Run with python3 -m unittest discover -s benchmarks/hc620."""
import csv
import io
import json
from pathlib import Path
import tempfile
import unittest

import acceptance as a
import inventory as inv


def sample(layout, stack, op, runtime=60000, rep=1):
    opts, targets = a.job(layout, stack, op)
    rows = [{"jobname": f"{layout}-{stack}-{rep}-{op}-{target}", "error": 0, "job_start": 123456,
             "job options": {"filename": "redacted"},
             op: {"runtime": runtime, "io_bytes": a.SIZE, "total_ios": 32768,
                  "lat_ns": {"percentile": {"99.000000": 1234000}}}} for target in targets]
    return {"global options": opts, "fio version": "fio-3.39", "jobs": rows}


class Matrix(unittest.TestCase):
    def test_plan(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "plan"
            a.plan(root)
            with self.assertRaises(FileExistsError):
                a.plan(root)
            jobs = list((root / "jobs").glob("*.fio.in"))
            self.assertEqual(len(jobs), 132)
            for path in jobs:
                text = path.read_text()
                self.assertNotIn("/dev/", text)
                self.assertIn("allow_file_create=0", text)
                self.assertIn("io_size=32G", text)
                self.assertEqual("end_fsync=1" in text, "-write." in path.name)
            self.assertEqual(len((root / "measurements.csv").read_text().splitlines()), 133)

    def test_ranges(self):
        opts, targets = a.job("media", "parallel", "write")
        self.assertEqual(len(targets), 4)
        self.assertEqual(opts["offset"], "134144M")
        for level, span in (("raid0", 32768), ("raid10", 32768), ("raid5", 44032), ("raid6", 32768)):
            opts, _ = a.job(level, "raw", "write")
            self.assertEqual(opts["size"], f"{span}M")
            self.assertEqual(opts["zonemode"], "zbd")
            self.assertNotIn("zonemode", a.job(level, "xfs", "write")[0])

    def test_parallel_window_and_rejection(self):
        args = ("media-parallel-1-write", "media", "parallel", "write")
        raw = sample("media", "parallel", "write")
        raw["jobs"][1]["job_start"] += 1000
        self.assertAlmostEqual(a.sample(raw, *args)[0], 4 * 32768 / 61)
        raw["jobs"][2]["job_start"] += 60000
        with self.assertRaises(ValueError):
            a.sample(raw, *args)
        for field, value in (("error", 5), ("jobname", "wrong"), ("job options", {"iodepth": "1"})):
            raw = sample("media", "parallel", "write")
            raw["jobs"][0][field] = value
            with self.assertRaises(ValueError):
                a.sample(raw, *args)
        for field, value in (("io_bytes", a.SIZE - 1), ("runtime", 0), ("total_ios", 1)):
            raw = sample("media", "parallel", "write")
            raw["jobs"][0]["write"][field] = value
            with self.assertRaises(ValueError):
                a.sample(raw, *args)

    def test_medians_and_strict_baselines(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp) / "plan"
            a.plan(directory)
            with self.assertRaises(ValueError):
                a.report(directory, io.StringIO())
            for name, layout, stack, rep, op in a.matrix():
                runtime = {"raw": 40960, "dm-ext4": 60000, "dm-xfs": 50000}.get(stack, 45000)
                raw = sample(layout, stack, op, runtime if rep != 3 else 90000, rep)
                (directory / "results" / f"{name}.json").write_text(json.dumps(raw))
            stream = io.StringIO()
            self.assertTrue(a.report(directory, stream))
            rows = list(csv.DictReader(io.StringIO(stream.getvalue())))
            self.assertEqual(len(rows), 44)
            self.assertEqual(sum(r["short_rate"] == "PASS" for r in rows), 20)
            # Equal to the faster baseline is insufficient, even if the other is slower.
            raw = sample("raid5", "xfs", "read", 50000)
            path = directory / "results/raid5-xfs-1-read.json"
            path.write_text(json.dumps(raw))
            self.assertFalse(a.report(directory, io.StringIO()))
            del raw["global options"]["direct"]
            path.write_text(json.dumps(raw))
            with self.assertRaisesRegex(ValueError, "unexpected fio options"):
                a.report(directory, io.StringIO())

    def test_media_manifest(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "results").mkdir()
            offsets = {}
            for name, layout, stack, rep, op in a.matrix():
                if layout != "media":
                    continue
                key = f"{stack}-{rep}"
                first = offsets.setdefault(key, 700 + len(offsets) * 128)
                raw = sample(layout, stack, op, rep=rep)
                raw["global options"]["offset"] = f"{first * 256}M"
                (root / "results" / f"{name}.json").write_text(json.dumps(raw))
            windows = root / "windows.json"
            windows.write_text(json.dumps(offsets))
            with self.assertRaises(FileNotFoundError):
                a.report(root, io.StringIO(), media_only=True)
            (root / "completed.json").write_text('{"outside_unchanged":true,"jobs":12}')
            stream = io.StringIO()
            self.assertTrue(a.report(root, stream, media_only=True))
            self.assertEqual(len(stream.getvalue().splitlines()), 5)
            for first in [523, 701, 52156, 690.5, 550]:
                offsets["single-1"] = first
                windows.write_text(json.dumps(offsets))
                with self.assertRaises(ValueError):
                    a.report(root, io.StringIO(), media_only=True)


class Host(inv.cmr.FakeSystem):
    def read_text(self, path):
        if path == "/proc/self/mountinfo":
            return "1 0 8:1 / / rw - ext4 /dev/sda1 rw\n"
        for suffix, value in (("/device/rev", "A10B"), ("/ro", "0"), ("/physical_block_size", "4096"),
                              ("/max_active_zones", "0")):
            if path.endswith(suffix):
                return value
        return super().read_text(path)


class Inspection(unittest.TestCase):
    def setUp(self):
        self.paths = [f"/dev/disk/by-id/private-wwn-{n}" for n in range(4)]
        self.fx = inv.cmr.hc620_fixture(self.paths)
        for device in self.fx["devices"].values():
            device["model"] = inv.MODEL

    def test_read_only(self):
        system = Host(self.fx)
        members, errors = inv.inspect(system, self.paths)
        self.assertEqual(errors, [])
        self.assertEqual(len(members), 4)
        self.assertFalse(system.executed)
        self.assertEqual({q[0] for q in system.queried}, {"lsblk", "wipefs", "sdparm", "blkzone"})
        for device in self.fx["devices"].values():
            for key in ("serial", "wwn"):
                self.assertNotIn(device[key], json.dumps(members))
        self.assertNotIn("private-wwn", json.dumps(members))

    def test_data_busy_identity_and_geometry(self):
        with self.assertRaises(ValueError):
            inv.inspect(Host(self.fx), self.paths[:3])
        a0, a1, a2, a3 = self.fx["devices"].values()
        a0.update(signatures=["btrfs"], holders=["dm-0"])
        a1.update(wwn=a0["wwn"], wce=0)
        a2.update(_zone_state={524: "4(cl)"})
        a3.update(conventional_zones=523)
        system = Host(self.fx)
        _, errors = inv.inspect(system, self.paths)
        for issue in ("signatures", "holders", "distinct WWNs", "inconsistent drive",
                      "not all empty", "expected 524"):
            self.assertIn(issue, " ".join(errors))
        self.assertFalse(system.executed)
