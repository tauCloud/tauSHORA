"""Offline tests for exclusive file jobs and sampled reassembly checks."""
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import acceptance as a
import fsbench as fs
from test_acceptance import sample


class Filesystem(unittest.TestCase):
    def test_native_limits(self):
        attrs = dict(zoned="host-managed", nr_zones="130", logical_block_size="4096",
                     chunk_sectors="2097152", max_open_zones="103", max_active_zones="106",
                     write_cache="write back", fua="1")
        fs.check_queue("raid5", "xfs", attrs)
        with self.assertRaises(ValueError):
            fs.check_queue("raid5", "btrfs", attrs)
        attrs.update(max_open_zones="125", max_active_zones="128", chunk_sectors="1048576")
        fs.check_queue("raid6", "btrfs", attrs)
        with self.assertRaises(ValueError):
            fs.check_queue("raid5", "btrfs", attrs)

    def test_missing_mount_or_stale_payload(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(fs.subprocess, "run") as run:
            root = Path(tmp)
            args = (root, range(4), "raid0", "xfs", 1, root, print, None)
            with self.assertRaises(ValueError):
                fs.measure_pair(*args)
            (root / "payload").write_text("keep")
            with patch.object(Path, "is_mount", return_value=True), self.assertRaises(FileExistsError):
                fs.measure_pair(*args)
            self.assertEqual((root / "payload").read_text(), "keep")
            run.assert_not_called()

    def test_sparse_digest(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(a, "SIZE", 2 << 30):
            path = Path(tmp) / "data"
            with path.open("wb") as out:
                out.write(b"a" * 4096)
                out.seek(a.SIZE - 4096)
                out.write(b"b" * 4096)
            with self.assertRaises(ValueError):
                fs.fingerprint(path)
            with path.open("r+b", buffering=0) as out:
                out.seek(1 << 30)
                out.write(b"c" * 4096)
                before = fs.fingerprint(path)
                out.seek(-1, 2)
                out.write(b"d")
                self.assertNotEqual(before, fs.fingerprint(path))

    def test_pair_uses_file_and_checks_identity(self):
        with (tempfile.TemporaryDirectory() as tmp, patch.object(Path, "is_mount", return_value=True),
              patch.object(fs, "errors", return_value=[0] * 4),
              patch.object(fs, "counters", return_value=[[0] * 17] * 4),
              patch.object(fs, "fingerprint", return_value="ok"),
              patch.object(fs.subprocess, "run") as run):
            root = Path(tmp)
            (root / "results").mkdir()
            def fio(args, *, input, **kwargs):
                op = "read" if "--readonly" in args else "write"
                self.assertIn(f"filename={root}/payload", input)
                self.assertIn(f"rw={op}", input)
                self.assertEqual("end_fsync=1" in input, op == "write")
                self.assertNotIn("zonemode=", input)
                output, = [Path(k[9:]) for k in args if k.startswith("--output=")]
                output.write_text(json.dumps(sample("raid10", "dm-ext4", op)))
                return subprocess.CompletedProcess(args, 0)
            run.side_effect = fio
            events = []
            args = (root, range(4), "raid10", "dm-ext4", 1, root, lambda *a: None)
            self.assertEqual(fs.measure_pair(*args, lambda n, p: events.append(p)), "ok")
            self.assertEqual(events, ["before", "after"] * 2)
            self.assertEqual(run.call_count, 2)
            with tempfile.TemporaryDirectory() as tmp2:
                other = Path(tmp2)
                def replace(name, phase):
                    (other / "payload").rename(other / "old")
                    (other / "payload").touch()
                with self.assertRaisesRegex(ValueError, "lost test file"):
                    fs.measure_pair(other, *args[1:5], other, args[-1], replace)
            self.assertEqual(run.call_count, 2)
