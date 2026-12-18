from pathlib import Path
import tempfile
import unittest
from dataclasses import replace
from unittest.mock import patch

import media as m


class Media(unittest.TestCase):
    def setUp(self):
        self.empty = m.inv.cmr.Zone(0, m.SECTORS * 512, m.SECTORS * 512, 0, 1, 2)
        self.full = replace(self.empty, cond=14, wptr=self.empty.length)
        self.maps = [[self.empty] * m.inv.ZONES for _ in range(4)]
        self.maps[2][600] = self.full
        self.maps[1][700] = replace(self.empty, wptr=4096)
        self.maps[3][730] = replace(self.empty, cond=2)

    def test_common_disjoint_band(self):
        plan = m.windows(self.maps)
        self.assertEqual(sorted(plan.values()), [731 + 128 * i for i in range(6)])
        self.assertEqual(plan["parallel-3"], 731 + 5 * 128)
        final = [list(zones) for zones in self.maps]
        for i, zones in enumerate(final):
            for pair, first in plan.items():
                if i == 0 or pair.startswith("parallel-"):
                    zones[first:first + 128] = [self.full] * 128
        m.verify_final(self.maps, final, plan)
        final[2][600] = self.empty
        with self.assertRaisesRegex(ValueError, "outside zone"):
            m.verify_final(self.maps, final, plan)
        self.maps[1] = [self.full] * m.inv.ZONES
        with self.assertRaises(ValueError):
            m.windows(self.maps)

    def test_window_bounds_and_state(self):
        zones = [replace(self.empty, start=n * self.empty.length) for n in range(731, 859)]
        m.check_window(zones, 731, False)
        with self.assertRaises(ValueError):
            m.check_window(zones, 731, True)
        for seq, first in [(zones, 0), (zones, 732), (zones[:-1], 731), (zones, m.inv.ZONES - 1)]:
            with self.assertRaises(ValueError):
                m.check_window(seq, first, False)
        for patch in ({"type": 1}, {"cond": 4}, {"wptr": 4096}, {"capacity": 1}):
            with self.assertRaises(ValueError):
                m.check_window([*zones[:-1], replace(zones[-1], **patch)], 731, False)

    def test_stale_last_member_stops_before_fio(self):
        zones = [replace(self.empty, start=n * self.empty.length) for n in range(731, 859)]
        changed = zones[:-1] + [replace(zones[-1], wptr=4096)]
        with tempfile.TemporaryDirectory() as tmp, patch.object(m, "report") as report, \
                patch.object(m.subprocess, "run") as launch:
            report.side_effect = [zones, zones, zones, changed]
            with self.assertRaisesRegex(ValueError, "unexpected zone 858"):
                m.run_job(Path(tmp), [Path(f"fake{i}") for i in range(4)], "parallel", 1, "write", 731)
            launch.assert_not_called()
