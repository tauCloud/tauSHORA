"""Check the durable prefixes and I/O in the v9 checkpoint cadence comparison."""

import csv
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parent / "results"
MIB = 1 << 20


class CheckpointCadence(unittest.TestCase):
    def check_trace(self, rows, scale):
        interval = 32768 // scale
        for layout in ("raid10", "raid6"):
            capacity = set()
            for target in (0, 4096, 8192):
                for turn in range(13):
                    phase = ("write", "sync")[turn % 2] if turn < 12 else "final"
                    end = min(6, turn // 2 + 1) * interval
                    row = next(rows)
                    self.assertEqual((row.pop("layout"), row.pop("phase")), (layout, phase))
                    r = {k: int(v) for k, v in row.items()}
                    self.assertGreaterEqual(min(r.values()), 0)
                    self.assertEqual((r["dirty_pages"], r["page_target"], r["interval_MiB"], r["end_MiB"]),
                                     (12288 // scale, target // scale, interval, end))
                    capacity.add(r["cmr_member_bytes"])
                    writing = phase == "write"
                    committed = r["prefix_MiB"]
                    # Only an in-flight hard-limit checkpoint may publish a longer unsynced prefix.
                    if writing and not target and r["checkpoints"]:
                        self.assertLess(end - interval, committed)
                        self.assertLess(committed, end)
                        self.assertEqual(committed % 8, 0)
                    else:
                        self.assertEqual(committed, end - interval if writing else end)
                    self.assertEqual(r["data_requests"], interval // 2 if writing else 0)
                    self.assertEqual(r["data_bytes"], r["data_requests"] * 4 * MIB)
                    want = (phase == "final" or (writing and not target and turn in (4, 10))
                            or (phase == "sync" and (target == 4096 or (target == 8192 and turn % 4 == 3))))
                    self.assertEqual(r["checkpoints"], int(want))
                    pages = r["checkpoint_page_bytes"]
                    self.assertEqual(pages % 4096, 0)
                    self.assertEqual(bool(pages), want)
                    self.assertEqual(r["read_bytes"], 4 * pages)
                    if want:
                        self.assertEqual(r["cmr_write_bytes"], 4 * pages + 65536)
                        self.assertEqual((r["flushes"], r["journal_groups"], r["fua"]), (12, 0, 0))
                    elif writing:
                        self.assertFalse(r["cmr_write_bytes"] or r["flushes"] or r["journal_groups"] or r["fua"])
                    else:
                        self.assertTrue(r["cmr_write_bytes"] and r["journal_groups"] and r["fua"])
                        self.assertEqual(r["flushes"], 4)
            self.assertEqual(len(capacity), 1)
        self.assertIsNone(next(rows, None))

    def test_cadence(self):
        with (ROOT / "s6-checkpoint-cadence.csv").open() as f:
            self.check_trace(csv.DictReader(f, strict=True), 1)
