"""Captured dmsetup status syntax. These tests do not touch a device."""
import unittest

from dmstats import cache, zoned


class DmStats(unittest.TestCase):
    def test_fresh_generation(self):
        line = "0 27334279168 zoned 52156 zones 0/0 cache 520/520 random 51616/51616 sequential"
        self.assertEqual(zoned(line, fresh=True)["free_random"], 520)
        for field in ("520/520", "51616/51616"):
            used = line.replace(field, "17/" + field.split("/")[1])
            zoned(used)
            with self.assertRaises(ValueError):
                zoned(used, fresh=True)
        for invalid in (line.replace("520/520", "521/520"), line.replace("52156", "52155"), "error"):
            with self.assertRaises(ValueError):
                zoned(invalid)

    def test_device_probe_before_format(self):
        probe = ("0 125829120 cache 8 269/16384 128 9/131072 0 20 0 0 0 9 0 "
                 "1 writethrough 2 migration_threshold 2048 smq 0 rw -")
        self.assertEqual(cache(probe, fresh=True)["used"], 9)
        for changed in ("0 20 1 0 0 9", "0 20 0 0 0 8", "0 20 0 0 1 9", "0 129 0 0 0 9", "0 8 0 0 0 9"):
            with self.assertRaises(ValueError):
                cache(probe.replace("0 20 0 0 0 9", changed), fresh=True)

    def test_cache(self):
        line = ("0 125829120 cache 8 267/16384 128 67/131072 458 119 23 21176 0 67 0 "
                "1 writethrough 2 migration_threshold 2048 smq 0 rw -")
        self.assertEqual(cache(line)["read_hits"], 458)
        with self.assertRaises(ValueError):
            cache(line, fresh=True)
        empty = line.replace("67/131072", "0/131072").replace("458 119 23 21176 0 67 0", "0 0 0 0 0 0 0")
        self.assertEqual(cache(empty, fresh=True)["used"], 0)
        for bad in ("writeback", "passthrough", "fail"):
            with self.assertRaises(ValueError):
                cache(line.replace("writethrough", bad))
        for invalid in (line.replace("67 0 1", "67 2 1"), line.replace("rw -", "ro needs_check"),
                        line.replace("125829120", "125829121"), line.replace(" 128 ", " 256 ")):
            with self.assertRaises(ValueError):
                cache(invalid)
