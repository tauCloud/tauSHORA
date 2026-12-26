"""Offline checks using synthetic and archived fio results."""

from contextlib import contextmanager
from copy import deepcopy
import csv
import gzip
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

import s6archive
import s6dispatch as driver
import s6dispatch_report as report
import s6matrix
from test_s6matrix import fixture


def samples(op, mode, rep, active):
    # The largest wait, hold and total are from three different requests.
    ns = dict.fromkeys(report.FIELDS, 0)
    if active:
        fifo = 0 if mode in ("default", "window4") else 30
        ns.update(count=100, queue_ns=fifo, lock_ns=200 - fifo, wait_ns=200,
                  hold_ns=300 + rep, wait_max_ns=95, hold_max_ns=100,
                  total_max_ns=140 + rep, worst_entered_ns=70, worst_queue_ns=fifo,
                  worst_lock_ns=70 - fifo, worst_wait_ns=70, worst_hold_ns=70 + rep)
    return {"request_" + op + "_" + key: value for key, value in ns.items()}


def records(stacks=("shorafs-t1",), reps=(1,), window4=False):
    for stack in stacks:
        for rep in reps:
            for job in s6matrix.jobs(driver.LAYOUT, stack, rep, smoke=True):
                for mode in driver.order(rep, job, window4):
                    write = job["op"].endswith("write")
                    sequential = job["op"] == "write"
                    t1 = stack == "shorafs-t1"
                    data = s6archive.retain(fixture(job), job)
                    test = dict(name=job["name"], wall_ms=4000, raw=data,
                                post_sync_ms=1.25 if job["op"] == "randwrite" else None)
                    capacity = driver.MIB if t1 else 0
                    amount = data["jobs"][0]["write"]["io_bytes"] if t1 and not sequential else 0
                    stats = dict(workers=4, read_ahead_bytes=0, dirty=0, failures=0, stripe_stage_errors=0,
                                 stripe_stage_used_bytes=0, stripe_stage_corrupt=0, tier_errors=0, tier_corrupt=0,
                                 staged=amount, drained=amount, replaced=0, capacity=capacity, stripe_capacity=capacity,
                                 tier_hits=0, tier_writes=0, stripe_staged_bytes=0, append_bytes=0, append_batches=0)
                    for op in ("read", "write", "sync"):
                        stats.update(samples(op, mode, rep, op == "read" or write))
                    if mode == "fair":
                        stats.update(fair_requests=1, request_queue_peak=3)
                    if mode == "adaptive":
                        stats.update(adaptive_requests=1, request_queue_peak=4, request_grace_ms=20,
                                     request_grace_passes=16)
                    expected = "b" * 64 if write else "a" * 64
                    yield dict(layout=driver.LAYOUT, stack=stack, rep=rep, workload=job["workload"], mode=mode,
                               options=driver.options(stack, mode), volume=driver.VOLUME, kernel="test-kernel",
                               image=("c" if sequential else "d") * 64, seed=None if sequential else "a" * 64,
                               expected=expected, after=expected, test=test, stats=stats)


class Dispatch(unittest.TestCase):
    def setUp(self):
        self.cases = list(records())

    def test_guest_guard(self):
        with patch("sys.argv", ["s6dispatch", "bin"]), patch("os.geteuid", return_value=1000), \
                patch.object(driver, "run") as run:
            with self.assertRaisesRegex(RuntimeError, "disposable QEMU"):
                driver.main()
            run.assert_not_called()

    def test_snapshot_isolation(self):
        with tempfile.TemporaryDirectory() as work:
            source, target = Path(work) / "source", Path(work) / "target"
            source.mkdir()
            target.mkdir()
            for p in driver.members(source):
                with p.open("wb") as f:
                    f.seek(12345)
                    f.write(b"test")
                    f.truncate(65536)
            driver.clone(source, target)
            for a, b in zip(driver.members(source), driver.members(target)):
                self.assertEqual(a.read_bytes(), b.read_bytes())
                self.assertFalse(os.path.samefile(a, b))
                b.write_bytes(b"modified")
                self.assertEqual(a.read_bytes()[12345:12349], b"test")

    def test_recovery_order(self):
        for index, job in enumerate(s6matrix.jobs(driver.LAYOUT, "shorafs-t1", 1, smoke=True)):
            case = self.cases[index * 3]
            events = []

            @contextmanager
            def mounted(fs, paths, point, options, stats):
                if stats is None:
                    self.assertEqual(options, ["--read-only"])
                    self.assertFalse(any((root / x).exists() for x in driver.CACHE))
                    events.append("readonly")
                else:
                    for x in driver.CACHE:
                        (root / x).touch()
                    stats.update(case["stats"])
                    events.append("writable")
                yield point / "payload"
                events.append("unmount")

            def run(binary, command, *args):
                events.append(command)
                if command == "check":
                    self.assertFalse(any((root / x).exists() for x in driver.CACHE))
                    return "format=3"
                if command == "native-inspect":
                    return json.dumps(dict(format_version=9, volumes=[driver.VOLUME],
                                           redundancy_restored=True, metadata_pending=False))

            def digest(path):
                events.append("digest")
                return case["expected"]

            with tempfile.TemporaryDirectory() as tmp, patch.object(driver, "clone", return_value="hash"), \
                    patch.object(driver, "run", side_effect=run), patch.object(driver.guest, "mounted", mounted), \
                    patch.object(driver.guest, "workload", return_value=deepcopy(case["test"])), \
                    patch.object(driver.guest, "digest", side_effect=digest):
                root = Path(tmp)
                driver.exercise(root, root, root, job, "default", case["seed"])
                pre = ["digest"] if job["op"].endswith("write") else []
                self.assertEqual(events, ["cache-file-create", "writable", *pre, "unmount",
                                          "check", "native-inspect", "readonly", "digest", "unmount"])

    def test_failure_cleanup(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "test"
            root.mkdir()
            with patch.object(driver.tempfile, "mkdtemp", return_value=str(root)), patch.object(driver, "run") as run:
                with self.assertRaisesRegex(ValueError, "failure"), driver.workspace() as private:
                    (private / "member-0").touch()
                    raise ValueError("failure")
                run.assert_not_called()
                self.assertFalse(root.exists())

    def test_full_comparison(self):
        both = driver.guest.STACKS
        data = list(records(both, s6matrix.ROUNDS, True))
        self.assertEqual(len(data), 114)
        rows = list(csv.DictReader(report.render(data, both, window4=True).splitlines()))
        self.assertEqual(len(rows), 174)
        self.assertEqual(sum(x["operation"] == "sync" for x in rows), 60)
        self.assertTrue(all(bool(x["post_sync_ms"]) == (x["operation"] == "sync"
                            and x["workload"].startswith("randwrite")) for x in rows))
        self.assertTrue(all(bool(x["iops"]) == (x["operation"] != "sync") for x in rows))
        summary = list(csv.DictReader(report.render(data, both, window4=True, summary=True).splitlines()))
        self.assertEqual(len(summary), 58)
        for row in summary:
            self.assertEqual((row["rounds"], row["worst_rep"], row["total_max_ns"]), ("3", "3", "143"))
            self.assertEqual((row["worst_wait_ns"], row["worst_hold_ns"]), ("70", "73"))
        with self.assertRaises(RuntimeError):
            report.render(data, both)

    def test_bad_or_incomplete_groups(self):
        def reject(data):
            with self.assertRaises((RuntimeError, ValueError)):
                report.render(data, reps=[1])
        reject(self.cases[:-1])
        reject([self.cases[0], *self.cases[:-1]])
        reject(self.cases[::-1])
        for changes in [dict(mode="adaptive"), dict(options=driver.options("shorafs-t1", "fair")),
                        dict(rep=2), dict(layout="raid5"), dict(after="0" * 64), dict(kernel="other"),
                        dict(volume=dict(driver.VOLUME, zones=8)), dict(seed="0" * 64)]:
            reject([dict(self.cases[0], **changes), *self.cases[1:]])
        for changes in [dict(image="9" * 64), dict(seed="8" * 64), dict(expected="0" * 64, after="0" * 64)]:
            data = deepcopy(self.cases)
            data[4].update(changes)
            reject(data)
        data = deepcopy(self.cases)
        data[-1]["test"]["post_sync_ms"] = None
        reject(data)
        data = deepcopy(self.cases)
        data[2]["test"]["raw"]["jobs"][0]["job options"]["filename"] = "private"
        reject(data)

    def test_mode_and_pair_corruption(self):
        for index, bad in [(0, dict(fair_requests=1, request_queue_peak=4)), (0, dict(workers=8)),
                           (0, dict(capacity=0)), (0, dict(request_write_queue_ns=1, request_write_lock_ns=199)),
                           (0, dict(request_write_errors=1)), (0, dict(request_sync_reply_errors=1)),
                           (0, dict(request_write_total_1s=1)), (0, dict(request_write_worst_hold_ns=100)),
                           (0, dict(request_write_total_max_ns=195)), (0, dict(request_sync_count=0)),
                           (1, dict(request_queue_peak=5)), (2, dict(request_grace_ms=10)),
                           (2, dict(request_grace_passes=True)), (3, dict(request_write_wait_ns=5)),
                           (3, dict(request_read_worst_queue_ns=1)), (3, dict(request_read_hold_max_ns=10)),
                           (3, dict(request_read_count=1.5)), (4, dict(request_read_lock_ns=111)),
                           (3, dict(request_read_count=1)), (9, dict(staged=0, drained=0)),
                           (10, dict(stripe_stage_used_bytes=4096))]:
            data = deepcopy(self.cases)
            data[index]["stats"].update(bad)
            with self.subTest(index=index, bad=bad), self.assertRaises(RuntimeError):
                report.render(data, reps=[1])

    def test_cli_and_duplicate_keys(self):
        with tempfile.TemporaryDirectory() as tmp:
            archive = Path(tmp) / "results.jsonl.gz"
            command = [sys.executable, "-B", report.__file__, str(archive), "--rep", "1"]
            with gzip.open(archive, "wt") as out:
                for row in self.cases:
                    print(json.dumps(row), file=out)
            text = subprocess.check_output(command, text=True)
            self.assertEqual(text, report.render(self.cases, reps=[1]))
            with gzip.open(archive, "wt") as out:
                print('{"mode":"fair","mode":"default"}', file=out)
            self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)


class RecordedDispatch(unittest.TestCase):
    def test_two_stack_replay(self):
        root = Path(__file__).resolve().parents[1] / "results"
        path = root / "s6-dispatch.jsonl.gz"
        cases = list(s6archive.records(path))
        self.assertEqual(len(cases), 114)
        for summary, suffix in ((False, ""), (True, "-summary")):
            expected = (root / f"s6-dispatch{suffix}.csv").read_bytes()
            actual = report.render(cases, stacks=driver.guest.STACKS, window4=True, summary=summary)
            self.assertEqual(actual.encode(), expected)


if __name__ == "__main__":
    unittest.main()
