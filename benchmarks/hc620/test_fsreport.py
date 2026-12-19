"""Offline validation of the dm-zoned and cache samples used by fsreport."""
import copy
import unittest

from fsreport import dm_activity


class Activity(unittest.TestCase):
    def setUp(self):
        self.before = {
            "md": dict(level="raid10", raid_disks="4", chunk_size="262144", metadata_version="1.2",
                       layout="258", degraded="0", sync_action="idle"),
            "cache": dict(read_hits=12, read_misses=10, write_hits=4, write_misses=12, promotions=4,
                          demotions=1, dirty=0, used=3),
            "zoned": [dict(free_random=i, free_sequential=51616) for i in range(4, 8)],
            "nv": [0] * 17,
        }
        self.after = copy.deepcopy(self.before)
        self.after["cache"]["read_hits"] += 30
        self.after["nv"][2] += 64
        self.after["nv"][6] += 16

    def test_delta(self):
        self.assertEqual(dm_activity(self.before, self.after, "raid10"), [30, 0, 0, 0, 0, 0, 3, 4, 64, 16])

    def test_stale_or_mismatched_state(self):
        for key, value in (("layout", "513"), ("degraded", "1"), ("sync_action", "resync")):
            bad = copy.deepcopy(self.after)
            bad["md"][key] = value
            with self.assertRaises(ValueError):
                dm_activity(self.before, bad, "raid10")
        for key, value in (("dirty", 1), ("write_hits", 0)):
            bad = copy.deepcopy(self.after)
            bad["cache"][key] = value
            with self.assertRaises(ValueError):
                dm_activity(self.before, bad, "raid10")
        self.after["zoned"].pop()
        with self.assertRaises(ValueError):
            dm_activity(self.before, self.after, "raid10")
