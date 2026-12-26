#!/usr/bin/env python3
"""Offline integrity, fault and matched-profile checks. No mounts or devices."""
import copy
import os
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).parent
REPORT = runpy.run_path(str(HERE / "shorafs-sequential-report.py"))
BENCH = REPORT["bench"]
IO = BENCH["IO"]


class Sequential(unittest.TestCase):
    def test_no_guest_no_devices(self):
        with patch("sys.argv", ["bench", "/bin", "helper.py"]), patch("os.geteuid", return_value=1000), \
                patch("runpy.run_path") as helper, patch("subprocess.Popen") as popen:
            with self.assertRaisesRegex(RuntimeError, "disposable QEMU"):
                BENCH["main"]()
            helper.assert_not_called()
            popen.assert_not_called()

    def test_unique_sectors_and_readback(self):
        measure = BENCH["measure"]
        with tempfile.TemporaryFile() as f:
            fd = f.fileno()
            row = measure(fd, "write", 2 * IO)
            self.assertEqual(len(row["syncs"]), 1)
            self.assertEqual(measure(fd, "cold", 2 * IO)["verified"], 2 * IO)
            sector = os.pread(fd, 512, 0)
            for pos in (512, IO):
                with self.subTest(pos=pos):
                    old = os.pread(fd, 512, pos)
                    os.pwrite(fd, sector, pos)
                    with self.assertRaisesRegex(RuntimeError, "mismatch"):
                        measure(fd, "warm", 2 * IO)
                    os.pwrite(fd, old, pos)
            os.ftruncate(fd, IO)
            with self.assertRaisesRegex(RuntimeError, "short cold"):
                measure(fd, "cold", 2 * IO)

    def test_write_faults_and_barrier_cadence(self):
        measure = BENCH["measure"]
        with patch("os.pwritev", return_value=IO - 1), patch("os.fsync") as sync:
            with self.assertRaisesRegex(RuntimeError, "short write"):
                measure(-1, "write", IO)
            sync.assert_not_called()
        with patch("os.pwritev", return_value=IO), patch("os.fsync", side_effect=OSError("sync failure")):
            with self.assertRaisesRegex(OSError, "sync failure"):
                measure(-1, "write", IO)
        with patch("os.pwritev", return_value=IO) as writes, patch("os.fsync") as sync:
            row = measure(-1, "write", BENCH["SYNC"] + IO)
            self.assertEqual(writes.call_count, BENCH["SYNC"] // IO + 1)
            self.assertEqual(sync.call_count, 2)
            self.assertEqual(len(row["syncs"]), 2)

    def test_nearest_rank_and_stalls(self):
        samples = list(range(1, 100)) + [10**9]
        stats = REPORT["summary"](list(reversed(samples)))
        self.assertEqual((stats["p50_ns"], stats["p99_ns"], stats["stalls"]), (50, 99, 1))

    def test_host_overlap_kept_separate(self):
        path = HERE / "results" / "s4-sequential-overlap.jsonl.gz"
        overlap = REPORT["read"](path)
        self.assertEqual([(r["layout"], r["profile"]) for r in overlap],
                         [("raid10", "raw"), ("raid6", "ahead"), ("raid10", "workers"),
                          ("raid6", "raw"), ("raid6", "raw")])
        for case in overlap:
            REPORT["validate"](case)
        with self.assertRaisesRegex(RuntimeError, "duplicate profile"):
            REPORT["render"](overlap)

    def test_raid10_retries(self):
        base = HERE / "results" / "s4-sequential"
        cases = REPORT["read"](base.with_suffix(".jsonl.gz"))
        retries = REPORT["read"](HERE / "results" / "s4-sequential-retry.jsonl.gz")
        self.assertEqual(sorted((c["layout"], c["profile"]) for c in retries),
                         [("raid10", "ahead"), ("raid10", "workers")])
        # Derive the host-overlap labels again from the independent ten-second samples.
        log = (HERE.parent / "docs" / "evidence" / "s4-sequential.log").read_text()
        samples = {}
        for section in log.split("December 26 retries")[-1].strip().split("\n\n")[1:]:
            header, *lines = section.splitlines()
            profile = header.split()[2]
            samples[profile] = [int(line.split()[-1].split("/")[0]) for line in lines]
        for case in retries:
            tasks = samples[case["profile"]]
            self.assertGreater(len(tasks), 5)
            overlap = any(min(a, b) >= 24 for a, b in zip(tasks, tasks[1:]))
            self.assertEqual(case["host_overlap"], "yes" if overlap else "no")
        latest = {(c["layout"], c["profile"]): c for c in retries}
        rows = REPORT["render"]([latest.get((c["layout"], c["profile"]), c) for c in cases]).splitlines()
        replay = [rows[0], *(r for r in rows[1:] if tuple(r.split(",")[:2]) in latest)]
        self.assertEqual("\n".join(replay) + "\n", (HERE / "results" / "s4-sequential-retry.csv").read_text())

    def test_published(self):
        base = HERE / "results" / "s4-sequential"
        cases = REPORT["read"](base.with_suffix(".jsonl.gz"))
        self.assertEqual({c["layout"] for c in cases}, {"raid10", "raid6"})
        self.assertEqual([(r["layout"], r["profile"]) for r in cases if r["host_overlap"] == "yes"],
                         [("raid10", "workers"), ("raid10", "ahead")])
        self.assertEqual(REPORT["render"](cases), base.with_suffix(".csv").read_text())
        for bad in (cases[:-1], [*cases, cases[0]], [dict(cases[0], kernel="other"), *cases[1:]]):
            with self.assertRaises(RuntimeError):
                REPORT["render"](bad)
        ahead = next(c for c in cases if c["profile"] == "ahead")
        for path in (("phases", 0, "syncs", 0), ("phases", 1, "verified"),
                     ("phases", 2, "elapsed_ns"), ("metrics", "reader", "read_ahead_hits"),
                     ("metrics", "writer", "append_bytes")):
            bad = copy.deepcopy(ahead)
            target = bad
            for key in path[:-1]:
                target = target[key]
            target[path[-1]] = 0
            with self.subTest(path=path), self.assertRaises(RuntimeError):
                REPORT["validate"](bad)


if __name__ == "__main__":
    unittest.main()
