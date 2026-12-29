"""Exercise private-log capture with synthetic input only."""

import gzip
import json
import tempfile
import unittest
from pathlib import Path

import s6archive as archive
import s6capture as capture
import s6matrix as matrix
import s6report
from test_s6archive import build, read

STAMP = "2026-01-01T01:02:03Z "
SAMPLE = "a" * 64


def stream(jobs, check):
    layout, stack, rep = archive.group(check)
    session = check["session"]
    fs = stack.startswith("shorafs-")
    t1 = stack == "shorafs-t1"
    pool = "private-pool"
    slots = capture.SLOTS if t1 else 0
    lines = ["unrelated private text"]

    def log(*args):
        lines.append(STAMP + " ".join(map(str, args)))

    def emit(key, row):
        lines.append(key + " " + json.dumps(row))

    log("GROUP", session)
    log("FORMAT", layout, stack, rep)
    commands = [("native-array-create", layout, pool, "152" if stack == "xfs" else "130",
                 "--format", "9", "--stripe-unit-kib", "64"), ("native-volume-create", "data", "130")]
    if fs:
        commands += [("mkfs", "data", "--linux", "--format", "3", "--metadata-pages", "393216")]
    if stack == "xfs":
        commands += [("native-volume-create", "meta", "22"), ("block-create", "meta", "131072")]
    for cmd in commands:
        log("CREATING", cmd)
        log("READY", cmd[0])
    cap = matrix.LAYOUTS[layout] * 65536
    vols = [dict(id="data", zones=130, zone_blocks=1 << (cap-1).bit_length(), capacity_blocks=cap)]
    if stack == "xfs":
        vols += [dict(vols[0], id="meta", zones=22)]
    log("INSPECT", layout, 1, 8192, 0, 0, vols)
    log("START", session, "warm")
    log("RESULT", session, "warm", "MiB/s 528.516 IOPS 528.516 P99_ms 4 max_ms 9 post_ms None time_ms 62000")
    tier = dict(enabled=t1, slots=slots, hits=0, misses=0, writes=0, errors=0, corrupt=0,
                eligible=0, eligible_hits=0)
    warm = dict(open_ms=100, warm_ms=62000, warm_bytes=32 << 30)
    if t1:
        warm.update(tier_payload_bytes=capture.SLOTS * 4096)
    if fs:
        log("RECLAIM", dict(live=0, written=0))
        log("TIER", session, "open", tier)
    log("WARM", session, warm, jobs[0]["io_before"])
    metrics = check["metrics"]
    metrics.update(warm, peak_rss_kib=4000, verify_ms=10000)
    for rec in jobs:
        job = rec["job"]
        log("START", session, job["name"])
        emit("S6J", rec)
        row, _ = archive.measurement(rec, job)
        log("RESULT", session, job["name"], "MiB/s", round(row["MiB_s"], 3), "IOPS", round(row["iops"], 3),
            "P99_ms", round(row["p99_ms"], 3), "max_ms", round(row["max_ms"], 3),
            "post_ms", row["post_sync_ms"], "time_ms", row["wall_ms"])
        if fs and job["op"] == "randread":
            prefix = "tier_qd" + str(job["qd"])
            hits = 20 if t1 else 0
            eligible = 100 if t1 else 0
            after = dict(tier, hits=tier["hits"]+hits, eligible=tier["eligible"]+eligible,
                         eligible_hits=tier["eligible_hits"]+hits)
            log("TIER", session, prefix, tier, after)
            tier = after
            metrics[prefix + "_eligible"] = eligible
            metrics[prefix + "_hits"] = hits
    log("SAMPLE", session, SAMPLE)
    if fs:
        stage = capture.STAGE if t1 else 0
        metrics.update(capacity=stage, stripe_capacity=stage, workers=4, split_cache_bytes=16384,
                       drained=metrics["staged"], stripe_staged_bytes=0, stripe_bypass_bytes=capture.SIZE)
        log("FUSE", json.dumps(metrics))
        if t1:
            log("REMOVED", "all three Optane scratch files")
        cold = dict.fromkeys(capture.COLD_FIELDS, 1)
        cold.update(index_cache_pages=65536, bytes=capture.SIZE, live_bytes=capture.SIZE,
                    read_bytes=capture.SIZE + 4096, payload_ms=8000, elapsed_ms=9000)
        log("COLD", session, "algorithm=shoraFS-4K-v1", "sha256_tree=" + "b"*64, "sample_sha256=" + SAMPLE,
            *(f"{k}={v}" for k, v in cold.items()), "result=computed")
    log("INSPECT", layout, 20, 8192, 0, 0, vols)
    emit("S6V", check)
    log("VERIFIED", session, "elapsed_s", check["elapsed_s"], "verify_ms", metrics["verify_ms"], "state",
        (pool, 20), [r[3] for r in jobs[-1]["io_after"][:4]])
    return "\n".join(lines) + "\n"


class Capture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        jobs, checks = build()
        cls.groups = [stream([j for j in jobs if j["session"] == c["session"]], c) for c in checks]

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.work = Path(temp.name)
        self.out = self.work / "out"

    def path(self, text, name="private-log"):
        path = self.work / name
        path.write_text(text)
        return path

    def test_final_archive_and_safe_replay(self):
        path = self.path("".join(self.groups[:30]) + STAMP + "COMPLETE 30 verified groups\n")
        rest = self.work / "part2.gz"
        rest.write_bytes(gzip.compress("".join(self.groups[30:]).encode()))
        self.assertEqual(capture.capture([path, rest], self.out, final=True), (336, 60))
        self.assertIn("112/112", s6report.render(self.out, final=True))
        cold = read(self.out / "cold.csv")
        self.assertEqual(len(cold), 60)
        self.assertEqual(sum(c["cold_method"] == "tree+sample" for c in cold), 24)
        self.assertTrue(all(c["sample_sha256"] == SAMPLE and c["sample_pages"] == "256" for c in cold))
        self.assertEqual(cold[0]["sha256_tree"], "b"*64)
        self.assertEqual(cold[0]["read_bytes"], str((32 << 30) + 4096))
        for row in cold:
            if row["cold_method"] == "sample":
                self.assertEqual(row["sha256_tree"], "")
                self.assertEqual(row["read_bytes"], "")
        for path in self.out.iterdir():
            payload = path.read_bytes()
            if path.suffix == ".gz":
                payload = gzip.decompress(payload)
            self.assertNotIn(b"private", payload)
            self.assertNotIn(STAMP.encode(), payload)

    def test_incomplete_tail_and_retry(self):
        tail = self.groups[1].split("S6V ")[0]
        path = self.path(self.groups[0] + tail)
        self.assertEqual(capture.capture([path], self.out), (6, 1))
        row, = read(self.out / "progress.csv")
        self.assertEqual((row["status"], row["awaiting"], row["observed"]), ("pending", "S6V", "6"))
        self.assertEqual(len(read(self.out / "cold.csv")), 1)
        again = self.work / "retry"
        self.assertEqual(capture.capture([path, self.path(self.groups[1], "retry.log")], again), (12, 2))
        self.assertEqual(read(again / "progress.csv")[0]["status"], "superseded")
        with self.assertRaises(capture.CaptureError):
            capture.capture([path], self.work / "final", final=True)

    def test_live_tail_without_completed_group(self):
        text = self.groups[0].split("S6J ")[0] + 'S6J {"private":"partial'
        path = self.path(text)
        self.assertEqual(capture.capture([path], self.out), (0, 0))
        row, = read(self.out / "progress.csv")
        self.assertEqual((row["observed"], row["awaiting"]), ("0", "S6J"))
        self.assertEqual(read(self.out / "cold.csv"), [])
        self.assertIn("0/336", s6report.render(self.out))

    def test_daemon_warning_and_mismatch(self):
        text = self.groups[0].replace(" FUSE {", " FUSE private warning\n{")
        path = self.path(text.replace('"workers": 4', '"workers": 3', 1))
        with self.assertRaises(capture.CaptureError):
            capture.capture([path], self.out)
        self.assertEqual(capture.capture([self.path(text)], self.out), (6, 1))

    def test_baseline_excludes_other_policies_before_redaction(self):
        for option in capture.NON_BASELINE:
            text = self.groups[0].replace(" FUSE {", ' FUSE {"' + option + '": 1, ', 1)
            with self.subTest(option=option), self.assertRaises(capture.CaptureError):
                capture.capture([self.path(text)], self.out)
            self.assertFalse(self.out.exists())

    def test_baseline_excludes_tracing_before_redaction(self):
        for option in ("member_io", "request_sync_count", "request_read_intervening", "request_write_path_close_ns"):
            text = self.groups[0].replace(" FUSE {", ' FUSE {"' + option + '": 0, ', 1)
            with self.subTest(option=option), self.assertRaises(capture.CaptureError):
                capture.capture([self.path(text)], self.out)
            self.assertFalse(self.out.exists())

    def test_conflicts_and_redaction(self):
        path = self.path(self.groups[0])
        with self.assertRaises(capture.CaptureError):
            capture.capture([path, path], self.out)
        missing = self.groups[0].split("S6V ")[0]
        with self.assertRaises(capture.CaptureError):
            capture.capture([self.path(missing + self.groups[1])], self.out)
        for line in ("S6J {not-private-json}", "S6J " + json.dumps({"session": "private-name"})):
            path = self.path(self.groups[0].split("S6J ")[0] + line + "\n")
            with self.assertRaises(capture.CaptureError) as err:
                capture.capture([path], self.out)
            self.assertNotIn("private", str(err.exception))
            self.assertNotIn(str(self.work), str(err.exception))
        self.assertFalse(self.out.exists())

    def test_index_allocation_can_exceed_cache_capacity(self):
        log = self.groups[0].replace("index_used_pages=1", "index_used_pages=70000")
        self.assertEqual(capture.capture([self.path(log)], self.out), (6, 1))
        self.assertEqual(read(self.out / "cold.csv")[0]["index_used_pages"], "70000")

    def test_cache_removed_only_between_shutdown_and_cold_read(self):
        lines = self.groups[0].splitlines(keepends=True)
        mark, = [n for n, line in enumerate(lines) if " REMOVED " in line]
        self.assertIn(" FUSE ", lines[mark - 1])
        self.assertIn(" COLD ", lines[mark + 1])
        for offset in (-1, 1):
            swapped = lines.copy()
            swapped[mark], swapped[mark + offset] = swapped[mark + offset], swapped[mark]
            with self.subTest(offset=offset), self.assertRaises(capture.CaptureError):
                capture.capture([self.path("".join(swapped))], self.out)
            self.assertFalse(self.out.exists())

    def test_reject_phase_config_and_cold_mismatch(self):
        text = self.groups[0]
        changes = [
            ("'--format', '9'", "'--format', '8'"), ("'--format', '3'", "'--format', '2'"),
            ("'warm_bytes': 34359738368", "'warm_bytes': 1048576"),
            ("'written': 0", "'written': 1"), ("'enabled': True", "'enabled': False"),
            ("'eligible_hits': 20", "'eligible_hits': 10"), ("'hits': 20", "'hits': 19"),
            ("elapsed_ms=9000", "elapsed_ms=8001"), ("elapsed_ms=9000", "elapsed_ms=10001"),
            ("post_ms 10.5", "post_ms 20"), ("P99_ms 3.0", "P99_ms 3.1"),
            ("fio-3.39", "fio-3.36"), ("sha256_tree=b", "sha256_tree=X"),
            ("sample_sha256=a", "sample_sha256=b"), ("live_bytes=34359738368", "live_bytes=4096"),
            ("index_cache_pages=65536", "index_cache_pages=2"), ("result=computed", "result=mismatch"),
            ("index_used_pages=1", "index_used_pages=393217"), ("INSPECT raid0 1", "INSPECT raid0 -1"),
            ("REMOVED", "KEEP"), ("COLD", "SKIP"), ("SAMPLE", "SKIP"),
            ("verify_ms 10000", "verify_ms 5"), ("elapsed_s 1000", "elapsed_s 10"),
        ]
        for before, after in changes:
            with self.subTest(before=before):
                wrong = text.replace(before, after, 1)
                self.assertNotEqual(text, wrong)
                with self.assertRaises(capture.CaptureError):
                    capture.capture([self.path(wrong)], self.out)
                self.assertFalse(self.out.exists())
