"""Offline checks for mirror read placement and write amplification."""
import unittest

from raid10 import traffic


class Traffic(unittest.TestCase):
    def setUp(self):
        self.baseline = [{"ioerr_cnt": 1, "iotmo_cnt": 0} for _ in range(4)]
        self.disks = [[0] * 17 for _ in range(4)]
        self.stat = dict(errors_before=self.baseline, errors_after=self.baseline, diskstats_delta=self.disks)

    def test_preserve_member_order_and_skew(self):
        for i, disk in enumerate(self.disks):
            disk[2], disk[6], disk[8] = (100 if i < 2 else 0), i, -1
        self.assertEqual(traffic(self.stat, self.baseline), ([100, 100, 0, 0], [0, 1, 2, 3]))

    def test_bad_accounting(self):
        for bad in (dict(errors_after=[]), dict(diskstats_delta=self.disks[:-1]),
                    dict(diskstats_delta=[[0] * 16] * 4)):
            with self.assertRaises(ValueError):
                traffic(self.stat | bad, self.baseline)
        for index in (2, 6):
            self.disks[0][index] = -1
            with self.assertRaises(ValueError):
                traffic(self.stat, self.baseline)
            self.disks[0][index] = 0
