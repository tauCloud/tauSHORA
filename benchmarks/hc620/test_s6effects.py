"""Offline side-effect tables, using synthetic captures and the repository controls."""

import csv
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import s6capture
import s6effects as effects
from test_s6archive import build
from test_s6capture import stream


class Effects(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        jobs, checks = build()
        jobs[0]["raw"]["jobs"][0]["write"]["lat_ns"]["max"] = 1_000_000_000
        jobs[3]["post_sync_ms"] = 1000
        checks[0]["metrics"].update(gc_slices=3, resets=2, relocated=4096, gc_blocking=1)
        cls.groups = [stream([row for row in jobs if row["session"] == c["session"]], c) for c in checks]

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.public = self.work / "public"
        self.cold = self.public / "cold.csv"

    def publish(self, groups, *, final=False):
        log = self.work / "synthetic"
        log.write_text("".join(groups), encoding="utf8")
        s6capture.capture([log], self.public, final=final)

    def test_complete_matrix(self):
        self.publish(self.groups, final=True)
        text = effects.render(self.public, final=True)
        self.assertIn("60/60", text)
        self.assertIn("20/20", text)
        self.assertIn("RAID0 T1 ×3 | 1.00× 25/25/25/25", text)
        self.assertIn("1/18 · 1000.00 | 1/6 · 1000.00", text)
        self.assertIn("RAID0 T1 ×3 | 1/1/1/1", text)
        self.assertIn("RAID0 HDD ×3 | 0/0/0/0", text)
        self.assertNotIn("#1", text)
        self.assertNotIn("private", text)
        self.assertNotIn("a"*64, text)
        self.assertNotIn("b"*64, text)

    def test_preview_until_three_checks(self):
        self.publish(self.groups[:2])
        text = effects.render(self.public)
        self.assertIn("2/60", text)
        self.assertIn("0/20", text)
        self.assertIn("RAID0 T1 #1", text)
        self.assertIn("RAID0 T1 #2", text)
        self.assertNotIn("RAID0 T1 ×3", text)
        self.assertIn("1/6 · 1000.00 | 1/2 · 1000.00", text)
        self.assertIn("0/6 · 4.00 | 0/2 · 10.50", text)
        with self.assertRaises(effects.EffectsError):
            effects.render(self.public, final=True)

    def test_traffic_uses_bytes_and_slot_totals(self):
        def sample(size, sectors):
            return {"op": "randread", "io_bytes": size * 512, "read": sectors}

        one = {"jobs": [sample(100, [200, 0, 0, 0]), sample(300, [0, 100, 100, 0])]}
        two = {"jobs": [sample(100, [0, 0, 0, 0])]}
        three = {"jobs": [sample(50, [0, 0, 0, 400])]}
        self.assertEqual(effects.traffic([one], "randread"), "1.00× 50/25/25/0")
        self.assertEqual(effects.traffic([two], "randread"), "0× 无流量")
        self.assertEqual(effects.traffic([one, two, three], "randread"), "1.00× 25/12/12/50")
        self.assertEqual(effects.traffic([one], "randwrite"), "—")

    def test_cold_integrity(self):
        self.publish([self.groups[0], self.groups[12]])
        with self.cold.open(newline="") as src:
            rows = list(csv.DictReader(src))
        self.assertEqual(rows[1]["stack"], "raw")

        def replace(records):
            with self.cold.open("w", newline="") as dst:
                writer = csv.DictWriter(dst, fieldnames=effects.COLD)
                writer.writeheader()
                writer.writerows(records)

        for used in ("65537", "393216"):
            replace([dict(rows[0], index_used_pages=used), rows[1]])
            self.assertIn(used, effects.render(self.public))
        for key, bad in (("index_used_pages", "393217"), ("index_used_pages", "0"),
                         ("index_cache_pages", "50000"), ("segments", "0"),
                         ("sample_pages", "255"), ("sample_page_bytes", "512"),
                         ("sample_sha256", "1"*64), ("sample_sha256", ""),
                         ("warm_ms", "0"), ("warm_ms", "63000"), ("verify_ms", "88"),
                         ("warm_p99_ms", "nan"), ("warm_MiB_s", "inf"), ("warm_bytes", "4096"),
                         ("elapsed_ms", "11000"), ("payload_ms", "8999"), ("cold_method", "sample"),
                         ("algorithm", "other"), ("sha256_tree", "private-data"),
                         ("read_bytes", "1024"), ("live_bytes", ""), ("rep", "2")):
            replace([dict(rows[0], **{key: bad}), rows[1]])
            with self.subTest(field=key, value=bad), self.assertRaises(effects.EffectsError):
                effects.render(self.public)
        for invalid in (rows[:1], rows + rows[:1], [rows[0], dict(rows[1], transaction="1")],
                        [rows[0], dict(rows[1], cold_method="tree+sample")]):
            replace(invalid)
            with self.assertRaises(effects.EffectsError):
                effects.render(self.public)

    def test_check_and_unverified_tail(self):
        self.publish([self.groups[0].split("S6V ")[0]])
        out = self.work / "table.md"
        command = [sys.executable, "-B", effects.__file__, str(self.public)]
        subprocess.run([*command, "--output", str(out)], check=True)
        self.assertIn("0/60", out.read_text(encoding="utf8"))
        subprocess.run([*command, "--check", str(out)], check=True)
        out.write_text("stale", encoding="utf8")
        self.assertNotEqual(subprocess.run([*command, "--check", str(out)],
                                           capture_output=True).returncode, 0)
        self.assertEqual(out.read_text(encoding="utf8"), "stale")


if __name__ == "__main__":
    unittest.main()
