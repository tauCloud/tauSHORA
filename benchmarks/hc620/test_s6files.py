"""Mounted file comparisons on ordinary directories and synthetic report inputs."""

from collections import Counter
from copy import deepcopy
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch

import s6files as files
import s6files_report as report


class Workloads(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.point = Path(tmp.name).resolve()
        self.sentinel = self.point / "pending"
        self.sentinel.write_bytes(b"keep")

    def test_smoke(self):
        command = [sys.executable, "-B", files.__file__, str(self.point), "--label", "local", "--smoke"]
        output = subprocess.check_output(command, timeout=59)
        run = json.loads(output)
        report.validate(run)
        self.assertNotIn(str(self.point), str(run))
        self.assertEqual(list(self.point.iterdir()), [self.sentinel])
        self.assertEqual(self.sentinel.read_bytes(), b"keep")
        jobs = run["jobs"]
        self.assertEqual(len(jobs), 36)
        for size in (4, 16, 64):
            count = jobs[f"create-{size}k"]["calls"]
            self.assertEqual(count, jobs[f"unlink-{size}k"]["calls"])
            for phase in ("cold", "warm"):
                self.assertEqual(jobs[f"read-{size}k-{phase}"]["bytes"], count * size * 1024)
                self.assertEqual(jobs[f"stat-{size}k-{phase}"]["calls"], count)
                self.assertEqual(jobs[f"list-{size}k-{phase}"]["calls"], files.SMOKE.directories)
        for phase in ("write", "read-cold", "read-warm"):
            self.assertEqual(jobs[f"mixed-{phase}"]["bytes"], files.SMOKE.stream_mib * files.MIB)
            self.assertEqual(jobs[f"writer-{phase}"]["bytes"], files.SMOKE.stream_mib * files.PAGE)
        self.assertEqual(jobs["extract"]["calls"], jobs["delete"]["calls"])

    def test_guards(self):
        link = self.point / "link"
        link.symlink_to(self.point)
        for point, profile, label in ((link, files.SMOKE, "local"), (self.point, files.FULL, "xfs"),
                                      (self.point, files.SMOKE, "../escape"), (Path("/"), files.SMOKE, "root")):
            with self.subTest(point=point), self.assertRaises(ValueError):
                files.run(point, label, profile, "test", 1)
        self.assertEqual(set(self.point.iterdir()), {self.sentinel, link})
        existing = self.point / "s6-files-test"
        existing.mkdir()
        with self.assertRaises(FileExistsError), files.scratch(self.point, files.SMOKE, "test"):
            self.fail("reused an existing directory")
        self.assertTrue(existing.is_dir())

    def test_pinned_and_exclusive(self):
        mount = self.point / "mount"
        mount.mkdir()
        with files.scratch(mount, files.SMOKE, "test") as root:
            mount.rename(self.point / "old")
            mount.mkdir()
            files.create(root, "pending", b"first")
            with self.assertRaises(FileExistsError):
                files.create(root, "pending", b"later")
            files.check(root, "pending", b"first")
            os.unlink("pending", dir_fd=root)
            os.symlink(self.sentinel, "link", dir_fd=root)
            with self.assertRaises(OSError):
                files.create(root, "link", b"later")
            os.unlink("link", dir_fd=root)
        self.assertEqual(os.listdir(mount), [])
        self.assertEqual(os.listdir(self.point / "old"), [])
        self.assertEqual(self.sentinel.read_bytes(), b"keep")

    def test_directory_snapshots_and_cold_hint(self):
        real_open, real_list = os.open, os.listdir
        views = {}

        def snapshot(path, flags, *args, **kwargs):
            fd = real_open(path, flags, *args, **kwargs)
            if flags & os.O_DIRECTORY:
                views[fd] = real_list(fd)
            return fd

        with (files.scratch(self.point, files.SMOKE, "test") as root, patch("os.open", snapshot),
              patch("os.listdir", views.__getitem__), patch("os.posix_fadvise") as advice):
            files.small(root, files.SMOKE, 4, {})
        self.assertEqual(advice.call_count, files.SMOKE.directories * files.SMOKE.files)
        self.assertTrue(all(call.args[1:] == (0, 0, os.POSIX_FADV_DONTNEED) for call in advice.call_args_list))

    def test_deterministic_hot_set(self):
        for p in (files.SMOKE, files.FULL):
            hot, random = files.offsets(p, True), files.offsets(p, False)
            self.assertEqual(hot, files.offsets(p, True))
            self.assertEqual(random, files.offsets(p, False))
            self.assertEqual(len(set(hot)), p.pages // 32)
            self.assertEqual(set(Counter(hot).values()), {p.hot_passes})
            self.assertGreater(len(set(random)), len(set(hot)))
            self.assertNotEqual(files.data("hot", 0), files.data("hot", 1))

    def test_transactions(self):
        events = []
        threads = set()
        rename = os.rename

        def track(*args, **kwargs):
            events.append("rename")
            rename(*args, **kwargs)

        def sync(fd):
            events.append("directory" if stat.S_ISDIR(os.fstat(fd).st_mode) else "file")
            if threading.current_thread() != threading.main_thread():
                threads.add(threading.get_ident())

        p = files.SMOKE
        with files.scratch(self.point, files.SMOKE, "test") as root, patch("os.fsync", sync), patch("os.rename", track):
            files.transactions(root, p, {})
        self.assertEqual(len(threads), p.writers)
        self.assertEqual(events, ["directory"] + ["file"] * (p.writers * p.transactions)
                         + ["file", "rename", "directory"] * p.transactions)

    def test_peer_error(self):
        def fail(i):
            raise OSError("writer error")

        with self.assertRaisesRegex(OSError, "writer error"):
            files.parallel(2, [lambda i: None, fail], 1)

    def test_overwrite_sync_and_errors(self):
        with tempfile.TemporaryFile() as f:
            fd = f.fileno()
            buf = bytearray(files.PAGE)
            write = files.overwriter(fd, buf, "hot", [0] * 17, 8)
            with patch("os.fsync") as sync:
                for i in range(17):
                    write(i)
                    self.assertEqual(sync.call_count, (i + 1) // 8 + (i == 16))
            self.assertEqual(os.pread(fd, files.PAGE, 0), buf)
            with patch("os.pwrite", return_value=1), self.assertRaisesRegex(ValueError, "short overwrite"):
                write(0)
            with patch("os.fsync", side_effect=OSError("sync")), self.assertRaisesRegex(OSError, "sync"):
                write(7)

    def test_dropped_overwrite_and_cold_corruption(self):
        real_write = os.pwrite
        p = files.SMOKE
        cold = min(set(range(p.pages)) - set(files.offsets(p, True)))
        first_hot = files.data("hot", 0)

        def corrupt(fd, block, offset):
            if block == first_hot:
                real_write(fd, bytes(files.PAGE), cold * files.PAGE)
            return real_write(fd, block, offset)

        for name, operation in (("random", lambda *_: files.PAGE), ("hot", corrupt)):
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, f"read mismatch in {name}"):
                with files.scratch(self.point, p, name) as root, patch("os.pwrite", operation):
                    files.rewrites(root, p, {})


def fixture(label, rep, latency=100, elapsed=30000, p=files.FULL):
    jobs = {name: files.summary(p, name, count, size, elapsed * count, [latency] * count)
            for name, count, size in files.plan(p)}
    return dict(label=label, rep=rep, run_id=f"{label}{rep:031x}", settings=files.settings(p, "raid10"),
                verified=True, jobs=jobs)


class Report(unittest.TestCase):
    def test_nearest_rank(self):
        row = files.summary(files.SMOKE, "random", 100, 4096, 6000, list(range(100, 0, -1)))
        self.assertEqual((row["p50_ns"], row["p99_ns"], row["max_ns"]), (50, 99, 100))
        self.assertAlmostEqual(row["ops_s"], 100 * 1e9 / 6000)
        with self.assertRaisesRegex(ValueError, "bad elapsed"):
            files.summary(files.SMOKE, "append-sync", 24, 4096, 100, [20] * 8 + [1] * 16)

    def test_medians_and_repetitions(self):
        runs = []
        for rep, latency, elapsed in [(1, 90, 15000), (2, 80, 14000), (3, 200, 45000)]:
            runs.extend([fixture("a", rep), fixture("b", rep, latency, elapsed)])
            rows = list(report.compare(runs, "a"))
            self.assertEqual({row["result"] for row in rows}, {"win" if rep == 3 else "preview"})
        self.assertEqual(rows[0]["rate_ratio"], 2)
        self.assertAlmostEqual(rows[0]["p99_ms_ratio"], .9)
        self.assertAlmostEqual(rows[0]["max_ms_ratio"], 2)

    def test_no_win_for_smoke_tie_or_slower_tail(self):
        for profile, latency, elapsed, result in [(files.SMOKE, 80, 15000, "smoke"),
                                                   (files.FULL, 101, 15000, "miss"),
                                                   (files.FULL, 80, 30000, "miss")]:
            runs = [fixture("a", rep, p=profile) for rep in files.ROUNDS]
            runs.extend(fixture("b", rep, latency, elapsed, profile) for rep in files.ROUNDS)
            self.assertEqual({r["result"] for r in report.compare(runs, "a")}, {result})

    def test_refuse_mismatches(self):
        a, b = (fixture(label, 1, p=files.SMOKE) for label in "ab")
        for runs in ([a], [a, b, b], [a, b, dict(b, rep=2)], [a, dict(b, rep=2)], [a, dict(b, verified=1)],
                     [a, fixture("b", 1)], [a, dict(b, run_id=a["run_id"])]):
            with self.assertRaises(ValueError):
                list(report.compare(runs, "a"))
        for key, value in (("kernel", "other"), ("series", "raid5"), ("seed", 123), ("sync_every", 1),
                           ("writers", 1), ("smoke", 1), ("cache", "warm")):
            with self.subTest(key=key), self.assertRaises(ValueError):
                list(report.compare([a, dict(b, settings=b["settings"] | {key: value})], "a"))
        for key, value in (("p99_ns", 0), ("elapsed_ns", 1), ("ops_s", float("nan")), ("bytes", 1),
                           ("samples_ns", [1]), ("calls", True)):
            damaged = deepcopy(b)
            damaged["jobs"]["random"][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                list(report.compare([a, damaged], "a"))
        del b["jobs"]["delete"]
        with self.assertRaises(ValueError):
            list(report.compare([a, b], "a"))


if __name__ == "__main__":
    unittest.main()
