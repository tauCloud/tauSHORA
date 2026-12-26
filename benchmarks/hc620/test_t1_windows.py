"""Exercise the T1 comparisons offline using scaled Linux test fixtures."""

import copy
import json
import tempfile
from pathlib import Path
import unittest
from unittest.mock import patch

import s6archive as archive
import s6capture as ingest
import s6matrix as matrix
from test_s6capture import build, stream
import s6sequence_report as sequence
import stripe_windows as stripes
import t1_windows as report


def example(rec):
    # Reuse actual guest counters with their own geometry. No guest
    # record passes the unmodified 32 GiB production checks.
    key = archive.group(rec)
    layout, stack, rep = key
    phases = {k: copy.deepcopy(rec[k]) for k in ("windows", "members", "stats")}
    for k in ("windows", "members"):
        assert phases[k][-1]["name"] == "digest"
        phases[k][-1]["name"] = "sample"
    measurements = {}
    metrics = {k: v for k, v in rec["stats"].items() if k in (*archive.FUSE, "tier_misses")}
    metrics.update(warm_bytes=32 << 20, warm_ms=rec["warm"]["wall_ms"], tier_payload_bytes=767 * 4096)
    for job, full, sample in zip(matrix.jobs(*key, smoke=True), matrix.jobs(*key), rec["jobs"], strict=True):
        data = matrix.parse(job, sample["raw"], wall_ms=sample["wall_ms"], post_sync_ms=sample["post_sync_ms"])
        measurements[full["name"]] = data
        if job["op"] == "randread":
            start, end = sample["tier"]
            for field, label in (("eligible", "eligible"), ("eligible_hits", "hits")):
                metrics[f"tier_qd{job['qd']}_{label}"] = end[field] - start[field]
    fixture = dict(layout=layout, stack=stack, rep=rep, builds=dict(rec["builds"], shorafs_verify="5" * 64),
                   options=report.options(layout), checksum_dirty_pages=8192, volume_zones=130,
                   sample_sha256=rec["after"], evidence=phases)
    # The earlier null_blk archive predates the stripe counters. Make
    # synthetic enclosing samples without deriving hits from device I/O.
    fixture["reads"] = []
    for i, d in enumerate(phases["members"]):
        a, b = d["begin"]["begin_ns"], d["end"]["end_ns"]
        blank = dict.fromkeys(stripes.STRIPE_SAMPLE, 0)
        first = dict(blank, begin_ns=a, end_ns=a, cache_hits=2 * i, cached_bytes=8192)
        last = dict(blank, begin_ns=b, end_ns=b, cache_hits=2 * i + 1, cached_bytes=4096)
        fixture["reads"].append(dict(name=d["name"], before=first, after=last))
    return fixture, measurements, {key: dict(sha256=rec["after"], metrics=metrics)}


class Join(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        path = Path(archive.__file__).resolve().parents[1] / "results" / "s6-zoned.jsonl.gz"
        cls.fixtures = [r for r in archive.records(path) if r["stack"] == report.T1 and
                        r["mode"] == "group" and r["layout"] in report.LAYOUTS]

    def setUp(self):
        self.assertEqual(len(self.fixtures), 6)
        self.enterContext(patch.multiple(report, SIZE=32 << 20, SLOTS=767, STAGE=16 << 20, SAMPLE_PAGES=65))

    def test_all(self):
        for case in self.fixtures:
            self.assertIn(case["layout"], report.LAYOUTS)
            rows, members, reads = report.trial(*example(case))
            self.assertEqual(len(reads), 9)
            self.assertTrue(all(r["cache_hits"] == 1 and r["cache_after_bytes"] == 4096 for r in reads))
            self.assertEqual(sum(r["data_read_bytes"] for r in reads),
                             sum(r["bytes"] for r in members if r["operation"] == "data_read"))
            self.assertEqual((len(rows), len(members)), (13, 432))
            self.assertEqual(sum(r["callbacks"] for r in rows),
                             sum(case["stats"][f"request_{op}_count"] for op in ("read", "write", "sync")))
            self.assertEqual(sum(bool(r["iops"]) for r in rows), 6)
            self.assertEqual(sum(r["post_sync_ms"] is not None for r in rows), 2)
            self.assertEqual([r["phase"] for r in rows if r["operation"] == "sync"],
                             ["warm", "reclaim", "seq-write", "randwrite-qd1", "randwrite-qd32"])
            for row in rows:
                self.assertAlmostEqual(sum(row[k[:-2] + "ms"] for k in sequence.TIMES[1:]), row["total_max_ms"])

    def test_stripe_windows(self):
        for index, side, field, value in ((0, "before", "end_ns", 2**63), (2, "after", "begin_ns", 3),
                                          (8, "after", "cache_hits", 0), (3, "before", "cache_hits", 1),
                                          (0, "before", "degraded", 1), (0, "before", "retries", True),
                                          (4, "before", "private", 1)):
            rec, jobs, verified = example(self.fixtures[0])
            rec["reads"][index][side][field] = value
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                report.trial(rec, jobs, verified)

    def test_configuration(self):
        for k, value in (("checksum_dirty_pages", 4096), ("checksum_dirty_pages", 8192.0), ("volume_zones", 131),
                         ("sample_sha256", "6" * 64), ("options", []), ("builds", {"shora": "9" * 64})):
            rec, jobs, verified = example(self.fixtures[0])
            rec[k] = value
            with self.subTest(k=k), self.assertRaises(RuntimeError):
                report.trial(rec, jobs, verified)
        with self.assertRaises(RuntimeError):
            report.options("raid5")
        self.assertIn("--nearby-mirror-reads", report.options("raid10"))
        self.assertNotIn("--nearby-mirror-reads", report.options("raid6"))
        self.assertNotIn("--join-raid6-reads", report.options("raid6"))

    def test_other_stream_policy_survives_redaction_and_is_rejected(self):
        for option in ("join_raid6_reads", "align_append_window", "retain_read_hints", "bounded"):
            rec, jobs, verified = example(self.fixtures[0])
            rec["evidence"]["stats"][option] = 1
            with self.subTest(option=option), self.assertRaisesRegex(RuntimeError, option):
                report.trial(report.public_record(rec), jobs, verified)

    def test_verification(self):
        for field in ("warm_bytes", "tier_payload_bytes", "tier_qd1_eligible", "tier_qd32_hits", "peak"):
            rec, jobs, verified = example(self.fixtures[0])
            verified[archive.group(rec)]["metrics"][field] = 1 << 44
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                report.trial(rec, jobs, verified)

    def test_wrong_join(self):
        rec, jobs, verified = example(self.fixtures[0])
        job = next(v for k, v in jobs.items() if k.endswith("randwrite-qd32"))
        for field in ("wall_ms", "post_sync_ms", "io_bytes"):
            with self.subTest(field=field), patch.dict(job, {field: 1 << 44}), self.assertRaises(RuntimeError):
                report.trial(rec, jobs, verified)
        other = self.fixtures[-1]
        rec["evidence"]["members"] = other["members"]
        with self.assertRaises(RuntimeError):
            report.trial(rec, jobs, verified)

    def test_missing_or_extra_callbacks(self):
        for key, value in (("capacity", 0), ("append_window_bytes", 0), ("append_batches", 1),
                           ("split_cache_rejects", 1), ("stage_tree_cache", 0), ("tier_recent_writes", 0),
                           ("read_ahead_bytes", 1), ("dirty", 1), ("parallel_reads", 0)):
            rec, jobs, verified = example(self.fixtures[0])
            rec["evidence"]["stats"][key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                report.trial(rec, jobs, verified)
        rec, jobs, verified = example(self.fixtures[0])
        with patch.object(report, "SAMPLE_PAGES", 256), self.assertRaisesRegex(RuntimeError, "sample read"):
            report.trial(rec, jobs, verified)


class Capture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        jobs, checks = build()
        cls.key = ("raid10", report.T1, 1)
        check = next(c for c in checks if archive.group(c) == cls.key)
        cls.plain = stream([j for j in jobs if j["session"] == check["session"]], check)
        cls.text = cls.tagged(cls.plain, check)

    @staticmethod
    def tagged(base, check):
        text = base.replace("'--stripe-unit-kib', '64')", "'--stripe-unit-kib', '64', '--checksum-dirty-pages', '8192')")
        stamp, = [line for line in text.splitlines() if " FUSE " in line]
        stats = json.loads(stamp.split(" FUSE ", 1)[1])
        trial = {k: check[k] for k in ("session", "layout", "stack", "rep")}
        trial.update(sample_sha256=check["sha256"], evidence=dict(stats=stats))
        end, = [line for line in text.splitlines() if " VERIFIED " in line]
        return text.replace(end, "S6T " + json.dumps(trial) + "\n" + end)

    def setUp(self):
        self.work = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.path = self.work / "private"

    def test_profile_separation(self):
        for text, instrumented in ((self.plain, True), (self.text, False),
                                   (self.text.replace("'8192')", "'4096')"), True),
                                   (self.text.replace('"evidence": {"stats": {',
                                                      '"evidence": {"stats": {"other": 1,'), True)):
            self.path.write_text(text)
            with self.assertRaises(ingest.CaptureError):
                ingest.read_log(self.path, 1, {}, [], instrumented=instrumented)
        self.path.write_text(self.text)
        groups = {}
        ingest.read_log(self.path, 1, groups, [], instrumented=True)
        self.assertEqual(set(groups), {self.key})
        self.assertNotIn("session", groups[self.key][3])
        stats = report.public_record(groups[self.key][3])["evidence"]["stats"]
        self.assertNotIn("host", stats)
        self.assertNotIn("path", stats)

    @staticmethod
    def synthetic(text):
        # Counter-only fixtures for all 32 GiB phases, including the 31
        # completions outside the QD32 latency interval. No scaling override.
        from s6dispatch_report import FIELDS
        from test_s6member import sample

        trial, = (json.loads(line[4:]) for line in text.splitlines() if line.startswith("S6T "))
        trial.update(builds=dict.fromkeys(("shora", "shorafs", "shorafs_verify", "fio"), "6" * 64),
                     options=report.options(trial["layout"]), checksum_dirty_pages=8192, volume_zones=130, reads=[])
        stats = trial["evidence"]["stats"]
        trial["evidence"].update(windows=[], members=[])
        staged = (32768 * 2 + 31) * 4096
        routing = dict(staged=staged, drained=staged, append_bytes=64 << 30, append_calls=65536,
                       append_batches=8192)
        stats.update(routing, fair_requests=1, request_queue_peak=2, parallel_reads=1,
                     defer_band_close=1, tier_recent_writes=1, stage_tree_cache=1,
                     append_window_bytes=8 << 20)
        if trial["layout"] == "raid10":
            stats["nearby_mirror_reads"] = 1
        clock, counts = {}, {}

        def counters(when, events):
            out = {}
            for op in ("read", "write", "sync"):
                fields = dict.fromkeys(FIELDS, 0)
                n = events.get(op, 0)
                if n:
                    fields.update(count=n, hold_ns=n, hold_max_ns=1, total_max_ns=1,
                                  worst_hold_ns=1, worst_entered_ns=when or clock[op])
                out.update({"request_" + op + "_" + k: v for k, v in fields.items()})
            return out

        device = sample(1, 0)
        for i, name in enumerate(report.NAMES, 1):
            if name == "reclaim":
                calls = {"sync": 1}
            elif name == "sample":
                calls = {"read": 256}
            else:
                n = 32768 + (31 if name.endswith("qd32") else 0)
                calls = {"read": n} if "read" in name else {"write": n, "sync": 1}
            start, stop = i * 10**12, i * 10**12 + 10**11
            for op, count in calls.items():
                clock.setdefault(op, start + 1)
                counts[op] = counts.get(op, 0) + count
            now = dict(window=i, started_ns=start, in_flight=0, crossed=0)
            opening = dict(now, sampled_ns=start, **counters(start, {}))
            closing = dict(now, sampled_ns=stop, **counters(start + 1, calls))
            trial["evidence"]["windows"].append(dict(name=name, begin=opening, end=closing))
            first = dict(copy.deepcopy(device), begin_ns=start - 2, end_ns=start - 1)
            for m in device["inputs"]:
                for key in ("data_write", "data_read"):
                    m[key].update(calls=i, bytes=i * 4096, total_ns=i, max_ns=1)
            device.update(begin_ns=stop + 1, end_ns=stop + 2)
            trial["evidence"]["members"].append(dict(name=name, begin=first, end=copy.deepcopy(device)))
            blank = dict.fromkeys(stripes.STRIPE_SAMPLE, 0)
            trial["reads"].append(dict(name=name, before=dict(blank, begin_ns=start-3, end_ns=start-3),
                                       after=dict(blank, begin_ns=stop+3, end_ns=stop+3)))
        stats.update(counters(None, counts), member_io=dict(device, begin_ns=stop+4, end_ns=stop+5))
        lines = text.splitlines()
        for i, line in enumerate(lines):
            if " FUSE " in line:
                lines[i] = line.split(" FUSE ")[0] + " FUSE " + json.dumps(stats)
            if line.startswith("S6V "):
                check = json.loads(line[4:])
                check["metrics"].update(routing)
                lines[i] = "S6V " + json.dumps(check)
            if line.startswith("S6T "):
                lines[i] = "S6T " + json.dumps(trial)
        return "\n".join(lines) + "\n"

    def test_full_replay(self):
        self.path.write_text(self.synthetic(self.text))
        out = self.work / "out"
        selection = dict(layouts=("raid10",), rounds=(1,))
        report.capture([self.path], out, **selection)
        calls, members, reads = report.audit(out, **selection)
        self.assertEqual((len(calls), len(members), len(reads)), (13, 432, 9))
        for path in out.glob("*.jsonl.gz"):
            self.assertNotIn("private", json.dumps(list(archive.records(path))))
        with self.assertRaises(RuntimeError):
            report.capture([self.path], out, **selection)
        cold = out / "cold.csv"
        cold.write_text(cold.read_text().replace("a" * 64, "c" * 64))
        with self.assertRaisesRegex(ValueError, "sample"):
            report.audit(out, **selection)

    def test_no_partial_publication(self):
        out = self.work / "out"
        # A complete cold record without callback and device windows cannot pass.
        self.path.write_text(self.text)
        with self.assertRaises((RuntimeError, KeyError, ValueError)):
            report.capture([self.path], out, layouts=("raid10",), rounds=(1,))
        self.assertFalse(out.exists())
        self.path.write_text(self.text.split("S6T ")[0])
        groups, progress = {}, []
        ingest.read_log(self.path, 1, groups, progress, instrumented=True)
        self.assertEqual(groups, {})
        self.assertEqual(progress, [(self.key, 6, "S6T")])


if __name__ == "__main__":
    unittest.main()
