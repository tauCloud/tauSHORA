"""Replay the recorded diagnostic and reject inconsistent windows and cold checks."""

from copy import deepcopy
import csv
import io
from pathlib import Path
import unittest

import s6archive as archive
import s6paths as paths

EVIDENCE = Path(__file__).resolve().parents[2] / "docs/evidence/s6-paths"


class Profiles(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = list(archive.records(EVIDENCE / "path-profiles.jsonl.gz"))

    def test_replay(self):
        rows = paths.audit(self.source)
        self.assertEqual(len(rows), 16)
        buf = io.StringIO()
        out = csv.DictWriter(buf, rows[0].keys(), lineterminator="\n")
        out.writeheader()
        out.writerows(rows)
        self.assertEqual(buf.getvalue(), (EVIDENCE / "measurements.csv").read_text())
        for row in rows:
            self.assertGreaterEqual(row["hold_other_ns"], 0)
        self.assertEqual(rows[1]["worst_intervening"], 4094)
        self.assertEqual(sum(r["total_1s"] for r in rows if r["mode"] == "fair"), 0)

    def test_windows(self):
        for key, value in (("bytes", paths.SIZE - 1), ("runtime_ms", 0), ("max_ns", -1),
                           ("iops", True), ("post_ns", 1), ("private", "unreviewed")):
            broken = deepcopy(self.source)
            broken[0]["jobs"][0][key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                paths.audit(broken)
        for field in ("request_read_count", "request_read_intervening", "request_read_path_close_ns",
                      "request_write_count", "request_sync_count", "request_write_path_install_ns", "failures"):
            broken = deepcopy(self.source)
            broken[0]["stats"][field] += -1 if field.startswith("request_read") else 1
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                paths.audit(broken)

    def test_settings_and_readback(self):
        for settings in ({"defer_band_close": 0}, {"append_window_bytes": 1}, {"fair_requests": 1}):
            broken = deepcopy(self.source)
            broken[2]["stats"].update(settings)
            with self.assertRaises(RuntimeError):
                paths.audit(broken)
        with self.assertRaises(RuntimeError):
            paths.audit(self.source[:-1])
        broken = deepcopy(self.source)
        broken[-1]["matched_sha256"].pop("fair")
        with self.assertRaises(RuntimeError):
            paths.audit(broken)

    def test_cold_member_io(self):
        for op in ("data_write", "data_fua", "metadata_write", "metadata_fua", "flush", "zone_open", "zone_close",
                   "zone_finish", "zone_reset"):
            broken = deepcopy(self.source)
            size = 512 if op in paths.member.TRANSFERS else 0
            broken[-1]["stats"]["member_io"]["inputs"][0][op].update(calls=1, bytes=size, total_ns=1, max_ns=1)
            with self.subTest(op=op), self.assertRaisesRegex(RuntimeError, "cold mount changed or flushed"):
                paths.audit(broken)
        broken = deepcopy(self.source)
        for device in broken[-1]["stats"]["member_io"]["inputs"]:
            device["data_read"] = dict.fromkeys(device["data_read"], 0)
        with self.assertRaisesRegex(RuntimeError, "cold samples without member reads"):
            paths.audit(broken)
