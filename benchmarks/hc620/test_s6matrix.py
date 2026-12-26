"""Synthetic fio records and controls. No devices or fio executable required."""

import csv
import io
import json
import tarfile
import tempfile
import unittest
from copy import deepcopy
from pathlib import Path

import s6matrix as s


def fixture(job, *, duration=None):
    random = job["op"].startswith("rand")
    ios = 32768 if not job["smoke"] else 32
    count = ios + job["qd"] - 1 if random else ios
    size = count * (4096 if random else s.MIB)
    runtime = duration or (2000 if job["smoke"] else 60000)
    opts = {"name": job["name"], "filename": "private-path", **job["options"]}
    unused = dict(io_bytes=0, total_ios=0, short_ios=0, drop_ios=0)
    rec = dict(error=0, jobname=job["name"], read=unused.copy(), write=unused.copy(),
               trim=unused.copy(), sync={"total_ios": 0},
               iodepth_level={k: 100 if int_depth == job["qd"] else 0
                              for k, int_depth in s.DEPTHS.items()})
    rec["job options"] = opts
    rec[job["op"].removeprefix("rand")].update(
        io_bytes=size, total_ios=ios, runtime=runtime, iops=ios * 1000 / runtime,
        bw_bytes=size * 1000 // runtime, clat_ns={"N": count, "max": 70000},
        lat_ns={"N": count, "mean": 1e6, "max": 3999000, "percentile": {
            "50.000000": 1000000, "95.000000": 2000000, "99.000000": 3000000,
            "99.900000": 4000000}})
    return {"fio version": "fio-3.39", "jobs": [rec]}


def controls_fixture(directory, s15):
    archive, table = directory / "data.tar.gz", directory / "table.csv"
    rows = []
    with tarfile.open(archive, "w:gz") as tar:
        for file, (layout, fs, workload, rep), job in s._historical_jobs(s15):
            raw = fixture(job, duration=(60000 if fs == "ext4" else 70000) + rep * 1000)
            stat = raw["jobs"][0][job["op"].removeprefix("rand")]
            p99 = 3 if fs == "ext4" else 2
            stat["lat_ns"]["percentile"]["99.000000"] = p99 * 1000000
            payload = json.dumps(raw).encode()
            member = tarfile.TarInfo(file)
            member.size = len(payload)
            tar.addfile(member, io.BytesIO(payload))
            row = dict(fs=fs, qd=job["qd"], p50_ms=1, p95_ms=2, p99_ms=p99, p999_ms=4,
                       iops=stat["iops"])
            rate = stat["io_bytes"] * 1000 / stat["runtime"] / s.MIB
            if s15:
                row.update(layout=layout, rep=rep, dm_cache="on", op=job["op"], MiB_s=rate,
                           mean_ms=1, max_ms=3.999, runtime_ms=stat["runtime"], ios=stat["total_ios"])
            else:
                row.update(raid=layout[4:], workload=workload, mib_s=round(rate, 3), avg_ms=1)
                row["iops"] = round(row["iops"], 2)
            rows.append(row)
    with table.open("w", newline="") as f:
        out = csv.DictWriter(f, fieldnames=list(rows[0]))
        out.writeheader()
        out.writerows(rows)
    return table, archive


class Matrix(unittest.TestCase):
    def test_full_and_smoke(self):
        all_jobs = s.matrix()
        self.assertEqual(len(all_jobs), 336)
        self.assertEqual(len({j["name"] for j in all_jobs}), 336)
        self.assertEqual([j["workload"] for j in all_jobs[:6]], [
            "seq-write", "seq-read", "randread-qd1", "randwrite-qd1", "randread-qd32", "randwrite-qd32"])
        self.assertEqual(all_jobs[0]["options"], dict(
            rw="write", bs="1M", ioengine="libaio", direct="1", iodepth="16", numjobs="1",
            size="32G", randrepeat="1", randseed="47011", lat_percentiles="1",
            percentile_list="50:95:99:99.9", end_fsync="1", fallocate="none"))
        for job in all_jobs:
            argv = s.fio_args(job, "testfile", "output")
            self.assertIn("--output-format=json", argv)
            self.assertEqual("--readonly" in argv, job["op"].endswith("read"))
            opts = job["options"]
            self.assertEqual("end_fsync" in opts, job["op"] == "write")
            if job["op"].startswith("rand"):
                self.assertEqual((opts["bs"], opts["time_based"], opts["runtime"],
                                  opts["ramp_time"], opts["allow_file_create"]), ("4k", "1", "60", "10", "0"))
        smoke = s.jobs("raid5", "shorafs-t1", 1, smoke=True)
        self.assertEqual(smoke[0]["options"]["size"], "32M")
        self.assertEqual(smoke[-1]["options"]["runtime"], "2")
        self.assertEqual(smoke[-1]["options"]["ramp_time"], "1")
        self.assertNotEqual(smoke[0]["name"], all_jobs[0]["name"])

    def test_raw_geometry_and_guards(self):
        raw = s.jobs("raid5", "raw", 2)
        self.assertEqual([j["op"] for j in raw], ["write", "read", "randread", "randread"])
        for job in raw:
            options = job["options"]
            self.assertEqual((options["zonemode"], options["size"], options["read_beyond_wp"]),
                             ("zbd", "44032M", "0"))
            self.assertEqual(options.get("io_size"), None if job["op"] == "randread" else "32G")
        small = s.jobs("raid5", "raw", 1, smoke=True, raw_zone_bytes=32 << 20)
        self.assertEqual(small[0]["options"]["size"], "128M")
        self.assertEqual(small[0]["options"]["io_size"], "32M")
        for field, val in (("rw", "randwrite"), ("offset", "1M"), ("filename", "other")):
            bad = deepcopy(raw[0])
            bad["options"][field] = val
            with self.assertRaises(ValueError):
                s.fio_args(bad, "file", "out")
        for filename in ("", "file:other", "out"):
            with self.assertRaises(ValueError):
                s.fio_args(raw[0], filename, "out")
        for opts in ({"stacks": []}, {"layouts": ["raid0", "raid0"]}, {"raw_zone_bytes": 0},
                     {"smoke": True, "raw_zone_bytes": 3 << 20}, {"raw_zone_bytes": 32 << 20}):
            with self.assertRaises(ValueError):
                s.matrix(**opts)

    def test_latency_and_ramp(self):
        job = s.jobs("raid0", "shorafs-t1", 1)[-1]
        raw = fixture(job)
        stat = raw["jobs"][0]["write"]
        stat["lat_ns"]["N"] -= 1
        stat["clat_ns"]["N"] -= 1
        row = s.parse(job, raw, wall_ms=71000, post_sync_ms=12.5)
        self.assertEqual((row["latency_ios"], row["ios"], row["io_bytes"]),
                         (32798, 32768, 32799 * 4096))
        self.assertEqual((row["p50_ms"], row["p99_ms"], row["p999_ms"], row["max_ms"]),
                         (1, 3, 4, 3.999))
        self.assertEqual(row["effective_qd"], 32)
        self.assertEqual(row["post_sync_ms"], 12.5)
        self.assertFalse(row["end_fsync"])
        self.assertNotIn("private-path", json.dumps(row))
        seq = s.jobs("raid0", "xfs", 1)[0]
        raw = fixture(seq)
        rec = raw["jobs"][0]
        raw["global options"] = rec.pop("job options")
        rec["job options"] = {}
        rec["iodepth_level"].update({"1": .1, "2": .1, "4": .1, "8": .1, "16": 99.954224})
        parsed = s.parse(seq, raw)
        self.assertTrue(parsed["end_fsync"])
        self.assertEqual(parsed["sync_ios"], 0)
        self.assertIsNone(parsed["post_sync_ms"])
        self.assertAlmostEqual(parsed["qd_pct"], 99.954224)

    def test_reject_malformed_fio(self):
        job = s.jobs("raid0", "xfs", 1)[2]
        for key, val in [
                ("error", 1), ("jobname", "other"), ("job options.direct", "0"),
                ("job options.randseed", "1"), ("write.io_bytes", 4096),
                ("trim.total_ios", 1), ("read.short_ios", 1), ("read.drop_ios", 1),
                ("read.iops", 400), ("read.total_ios", 32760), ("read.bw_bytes", 0),
                ("read.lat_ns.max", 300), ("read.lat_ns.mean", float("nan")),
                ("read.lat_ns.N", 3000), ("read.lat_ns.percentile.99.000000", -1),
                ("read.lat_ns.percentile.95.000000", 4e6), ("read.lat_ns", None),
                ("iodepth_level.1", 25), ("iodepth_level.2", 0.1), ("sync.total_ios", True)]:
            with self.subTest(field=key), self.assertRaises(ValueError):
                raw = fixture(job)
                target = raw["jobs"][0]
                path = key.split(".", 3)
                for k in path[:-1]:
                    target = target[k]
                target[path[-1]] = val
                s.parse(job, raw)
        raw = fixture(job)
        raw["jobs"].append(raw["jobs"][0])
        for bad in (raw, fixture(job, duration=59999), {}, {"jobs": []}):
            with self.assertRaises(ValueError):
                s.parse(job, bad)
        seq = s.jobs("raid0", "xfs", 1)[1]
        short = fixture(seq)
        short["jobs"][0]["read"]["io_bytes"] -= s.MIB
        with self.assertRaises(ValueError):
            s.parse(seq, short)


class Reports(unittest.TestCase):
    def setUp(self):
        self.subset = {"stacks": ["shorafs-t1"], "layouts": ["raid0"]}
        self.rows = [s.parse(job, fixture(job, duration=60000 + job["rep"] * 1000))
                     for job in s.matrix(**self.subset)]

    def test_three_rounds(self):
        stats = s.summarize(reversed(self.rows), **self.subset)
        self.assertEqual(len(stats), 6)
        self.assertEqual((stats[0]["min_runtime_ms"], stats[0]["median_runtime_ms"],
                          stats[0]["max_runtime_ms"]), (61000, 62000, 63000))
        self.assertEqual(stats[0]["max_max_ms"], 3.999)
        self.assertIsNone(stats[0]["median_post_sync_ms"])
        for changes in ({"fio_version": "fio-3.36"}, {"smoke": True}, {"post_sync_ms": 1},
                        {"ios": 1}, {"runtime_ms": -1}, {"p99_ms": None}, {"wall_ms": float("inf")}):
            bad = [dict(self.rows[0], **changes), *self.rows[1:]]
            with self.assertRaises(ValueError):
                s.summarize(bad, **self.subset)
        for bad in (self.rows[:-1], self.rows + self.rows[:1], [self.rows[0], *self.rows[:-1]]):
            with self.assertRaises(ValueError):
                s.summarize(bad, **self.subset)
        with self.assertRaises(ValueError):
            s.summarize(self.rows)

    def test_controls_and_comparison(self):
        with tempfile.TemporaryDirectory() as tmp:
            for s15 in (False, True):
                table, archive = controls_fixture(Path(tmp), s15)
                ref = s.baseline(table, archive, s15=s15)
                self.assertEqual(len(ref), 48)
                cells = s.reference_cells(ref)
                self.assertEqual(len(cells), 24)
                self.assertEqual(cells[0]["reference_rounds"], 3 if s15 else 1)
                self.assertEqual((cells[0]["rate_fs"], cells[0]["p99_fs"]), ("ext4", "xfs"))
                summary = s.summarize(self.rows, **self.subset)
                report = s.compare(summary, ref)
                self.assertEqual(len(report), 6)
                self.assertTrue(all(not r["p99_ok"] for r in report))
                self.assertTrue(all(r["rate_ok"] == (s15 and r["workload"] == "randread-qd1")
                                    for r in report))
                self.assertEqual(report[0]["aspirational_rate"], 800)
                self.assertEqual(report[-1]["aspirational_rate"], report[-1]["reference_rate"] * 10)
                for invalid in (ref[1:], ref + ref[:1]):
                    with self.assertRaises(ValueError):
                        s.compare(summary, invalid)
                for invalid in (summary[1:], [dict(summary[0], smoke=True)], summary + summary):
                    with self.assertRaises(ValueError):
                        s.compare(invalid, ref)
                lines = table.read_text().splitlines(keepends=True)
                for malformed in (lines[:-1], lines + [lines[-1]],
                                  [lines[0], lines[1].replace(",3,", ",9,"), *lines[2:]]):
                    table.write_text("".join(malformed))
                    with self.assertRaises(ValueError):
                        s.baseline(table, archive, s15=s15)
                table.write_text("".join(lines))
                with tarfile.open(archive, "w:gz"):
                    pass
                with self.assertRaises(ValueError):
                    s.baseline(table, archive, s15=s15)

    def test_repository_controls(self):
        root = Path(__file__).resolve().parents[2]
        archive = root / "docs/evidence/s15-hc620-dm-controls.tar.gz"
        if not archive.exists():
            self.skipTest("historical evidence outside this snapshot")
        reference = s.baseline(root / "benchmarks/results/s15-hc620-dm-jobs.csv", archive, s15=True)
        controls = s.reference_cells(reference)
        self.assertAlmostEqual(controls[0]["reference_rate"], 569.284225, places=5)
        self.assertEqual(controls[0]["reference_p99_ms"], 64.749568)
        for row in controls:
            self.assertEqual(row["rate_qd_pct"], 99.954224 if row["qd"] == 16 else 100)


if __name__ == "__main__":
    unittest.main()
