"""Synthetic S6 end-to-end archive tests. No NAS, fio or device access."""

import csv
import gzip
import json
import tempfile
import unittest
from pathlib import Path

import s6archive as a
import s6matrix as s
from test_s6matrix import controls_fixture, fixture


def build():
    jobs, checks = [], []
    for layout, stack, rep in a.GROUPS:
        key = f"private-{layout}-{stack}-{rep}"
        ticks = [[100, 10000, 100, 10000] for _ in range(5)]
        for job in s.jobs(layout, stack, rep):
            raw = fixture(job, duration=60000 + 1000 * rep)
            raw["disk_util"] = [{"name": "private-device"}]
            raw["jobs"][0]["private"] = "private-field"
            after = [[r[0] + 10, r[1] + 80, r[2] + 2, r[3] + (1 << 24)] for r in ticks]
            jobs.append(dict(job=job, raw=raw, io_before=ticks, io_after=after, session=key,
                             wall_ms=74000, post_sync_ms=10.5 if job["op"] == "randwrite" else None))
            ticks = after
        metrics = dict(verify_ms=20.7, host="private-name", path="/private-directory")
        if stack.startswith("shorafs-"):
            metrics.update({k: 0 for k in a.FUSE})
        if stack == "shorafs-t1":
            metrics.update(capacity=100, stripe_capacity=100, stripe_staged_bytes=30)
            metrics.update(tier_hits=40, tier_misses=60, staged=77, tier_payload_bytes=80)
        checks.append(dict(layout=layout, stack=stack, rep=rep, sha256="a"*64, verified=True,
                           elapsed_s=1000, session=key, metrics=metrics))
    return jobs, checks


def dump(path, data):
    with path.open("w") as f:
        for record in data:
            print(json.dumps(record), file=f)


def read(path):
    with path.open(newline="") as f:
        return list(csv.DictReader(f))


class Archive(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with tempfile.TemporaryDirectory() as tmp:
            cls.controls = {label: s.baseline(*controls_fixture(Path(tmp), s15), s15=s15)
                            for label, s15 in (("original", False), ("s15", True))}

    def setUp(self):
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.root = Path(td.name)
        self.jobs = self.root / "jobs.jsonl"
        self.checks = self.root / "checks.jsonl"
        self.out = self.root / "report"

    def test_complete_and_replay(self):
        jobs, checks = build()
        dump(self.jobs, jobs)
        dump(self.checks, checks[::-1])
        self.assertEqual(a.publish(self.jobs, self.checks, self.out, self.controls, final=True), (336, 60))
        samples = read(self.out / "jobs.csv")
        verifications = read(self.out / "checks.csv")
        cells = read(self.out / "cells.csv")
        self.assertEqual([len(samples), len(verifications), len(cells)], [336, 60, 112])
        self.assertEqual(float(samples[0]["hdd_interval_write_ratio"]), 1.0)
        self.assertEqual(float(samples[0]["optane_interval_write_ratio"]), 0.25)
        self.assertEqual(samples[1]["hdd_interval_write_ratio"], "")
        self.assertEqual(verifications[0]["tier_lookup_hit_pct"], "40.0")
        self.assertEqual(verifications[0]["staged"], "77")
        self.assertEqual(cells[3]["median_post_sync_ms"], "10.5")
        self.assertEqual(cells[0]["max_max_ms"], "3.999")
        self.assertEqual(cells[0]["median_p99_ms"], "3.0")
        self.assertAlmostEqual(float(cells[0]["median_rate"]), 32768 / 62)
        self.assertEqual(cells[0]["s15_rate_ok"], "False")
        self.assertEqual(cells[2]["s15_rate_ok"], "True")
        self.assertEqual(cells[2]["s15_p99_ok"], "False")
        self.assertIn("112/112", (self.out / "report.md").read_text())
        replay = self.root / "again"
        a.publish(self.out / "evidence.jsonl.gz", self.out / "checks.jsonl.gz", replay,
                  self.controls, final=True)
        for path in self.out.iterdir():
            contents = path.read_bytes()
            self.assertEqual(contents, (replay / path.name).read_bytes())
            if path.suffix == ".gz":
                contents = gzip.decompress(contents)
            self.assertNotIn(b"private", contents)

    def test_incomplete(self):
        jobs, checks = build()
        dump(self.jobs, jobs[:17] + jobs[18:24])
        dump(self.checks, checks[:3])
        with self.assertRaisesRegex(ValueError, "incomplete final"):
            a.publish(self.jobs, self.checks, self.out, self.controls, final=True)
        self.assertFalse(self.out.exists())
        self.assertEqual(a.publish(self.jobs, self.checks, self.out, self.controls), (23, 2))
        cells = read(self.out / "cells.csv")
        self.assertEqual(cells[5]["missing_reps"], "3")
        self.assertEqual(cells[5]["verified_rounds"], "2")
        self.assertEqual(cells[5]["report"], "provisional")
        self.assertTrue(all(r["median_rate"] == r["original_rate_ok"] == "" for r in cells))
        rows = read(self.out / "jobs.csv")
        self.assertEqual(rows[17]["status"], "missing")
        self.assertEqual(rows[17]["p99_ms"], "")
        self.assertEqual(rows[18]["status"], "pending-remount")
        self.assertIn("临时", (self.out / "report.md").read_text())

    def test_aligned_raids_and_lookup_phases(self):
        _, checks = build()
        row = checks[0]
        key = a.group(row)
        metrics = dict(row["metrics"], stripe_capacity=131072, stripe_staged_bytes=0,
                       stripe_bypass_bytes=131072, tier_qd1_eligible=510, tier_qd1_hits=2)
        self.assertEqual(a.verification(dict(row, metrics=metrics), key)["metrics"]["tier_qd1_hits"], 2)
        del metrics["tier_qd32_eligible"], metrics["tier_qd32_hits"]
        for bad in (dict(stripe_capacity=0), dict(stripe_bypass_bytes=0),
                    dict(tier_qd1_hits=511), dict(tier_qd32_hits=0)):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                a.verification(dict(row, metrics={**metrics, **bad}), key)
        hdd = next(c for c in checks if c["stack"] == "shorafs-hdd")
        with self.assertRaises(ValueError):
            a.verification(dict(hdd, metrics=dict(hdd["metrics"], stripe_capacity=131072)), a.group(hdd))

    def test_nonoverlapping_group_phases(self):
        jobs, checks = build()
        check = checks[0]
        # Six 74 s processes, two additional 10.5 ms syncs and 20.7 ms readback.
        dump(self.jobs, jobs[:6])
        dump(self.checks, [dict(check, elapsed_s=444.042)])
        a.ingest(self.jobs, self.checks)
        for shortfall in (10, 20):
            dump(self.checks, [dict(check, elapsed_s=444.042 - shortfall / 1000)])
            with self.assertRaisesRegex(ValueError, "elapsed group time"):
                a.ingest(self.jobs, self.checks)
        dump(self.checks, [dict(check, elapsed_s=444.042, metrics=dict(check["metrics"], warm_ms=10))])
        with self.assertRaisesRegex(ValueError, "elapsed group time"):
            a.ingest(self.jobs, self.checks)

    def test_long_latency_across_ramp(self):
        jobs, _ = build()
        rec = jobs[4]  # One 4 KiB QD32 random reader, 61 s measured, 74 s wall.
        job = rec["job"]
        lat = rec["raw"]["jobs"][0]["read"]["lat_ns"]
        # Completions from the 10 s ramp can exceed directional runtime.
        lat.update(mean=3_100_000, max=68_000_000_000)
        row, _ = a.measurement(rec, job)
        self.assertGreater(row["max_ms"], row["runtime_ms"])
        # A request cannot outlive the process, exceed its population
        # sum, or contribute to more aggregate time than QD allows.
        for maximum, mean in [(75_000_000_000, 3_100_000), (68_000_000_000, 1_000_000),
                              (68_000_000_000, 90_000_000)]:
            lat.update(mean=mean, max=maximum)
            with self.subTest(maximum=maximum, mean=mean), self.assertRaisesRegex(ValueError, "latency"):
                a.measurement(rec, job)

    def test_bad_inputs(self):
        jobs, checks = build()
        first = jobs[0]
        check = checks[0]
        invalid = [
            ([dict(first, post_sync_ms=0)], []), ([dict(first, wall_ms=60998)], []),
            ([dict(jobs[2], wall_ms=70998)], []),
            ([first], [dict(check, metrics=dict(check["metrics"], tier_qd1_hits=19, tier_qd1_eligible=20,
                                                 tier_qd32_hits=22, tier_qd32_eligible=25))]),
            ([first, first], []), (jobs[:1], [check, check]), (jobs[1::-1], []),
            ([dict(first, session="other")], [check]), ([first, dict(jobs[6], session=first["session"])], []),
            ([dict(jobs[3], post_sync_ms=None)], []), ([dict(first, wall_ms=float("nan"))], []),
            ([dict(first, job=dict(first["job"], smoke=True))], []),
            ([dict(first, io_before=first["io_after"], io_after=first["io_before"])], []),
            ([dict(first, io_after=[[0]*4]*4)], []), ([dict(first, io_before=[[True]*4]*5)], []),
            ([first, dict(jobs[1], io_before=first["io_before"])], []),
            ([first], [dict(check, metrics=dict(check["metrics"], dirty=4096))]),
            ([first], [dict(check, metrics=dict(check["metrics"], stripe_stage_errors=1))]),
            ([first], [dict(check, metrics=dict(check["metrics"], capacity=0))]),
            ([first], [dict(check, verified=False)]), ([first], [dict(check, sha256="z"*64)]),
            ([first], [dict(check, metrics={"tier_hits": -1})]),
            ([first], [dict(check, metrics={"tier_hits": 2.5})]),
            ([first], [dict(check, metrics={"open_ms": float("inf")})]),
        ]
        for index, (measurements, validations) in enumerate(invalid):
            with self.subTest(index=index), self.assertRaises(ValueError):
                dump(self.jobs, measurements)
                dump(self.checks, validations)
                a.ingest(self.jobs, self.checks)


if __name__ == "__main__":
    unittest.main()
