"""Linux member sequences are guard-checked and replayed entirely offline."""

import argparse
from copy import deepcopy
from pathlib import Path
import unittest
from unittest.mock import Mock, patch

import s6archive as archive
import s6zoned as zoned
import s6zoned_report as report


class Zoned(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        root = Path(__file__).resolve().parents[1]
        cls.smoke, = archive.records(root / "results" / "s6-zoned-smoke.jsonl.gz")
        cls.expected = [("raid10", "shorafs-t1", "group", 1)]

    def test_protocol(self):
        selection = report.selected(argparse.Namespace(layout=None, stack=None, mode=None, rep=None))
        self.assertEqual(len(set(selection)), 72)
        for i in range(0, 72, 2):
            layout, stack, mode, rep = selection[i]
            layout2, stack2, mode2, rep2 = selection[i+1]
            self.assertEqual((layout, mode, rep), (layout2, mode2, rep2))
            self.assertNotEqual(stack, stack2)
        for layout, stack, mode, rep in selection:
            flags = zoned.options(layout, stack, mode)
            self.assertEqual("--nearby-mirror-reads" in flags, mode == "group" and layout == "raid10")
            self.assertEqual("--stage-tree-cache" in flags, mode == "group" and stack.endswith("t1"))
            self.assertEqual("--defer-band-close" in flags, mode != "base")
            self.assertEqual("--no-defer-band-close" in flags, mode == "base")
            if mode == "group":
                window = flags[flags.index("--append-window-mib") + 1]
                self.assertEqual(window, "6" if layout == "raid5" else "8")
        self.assertEqual(zoned.volume("raid5"), dict(id="files", zones=24, zone_blocks=8192, capacity_blocks=4608))

    def test_guard(self):
        scratch = Mock()
        with patch("os.geteuid", return_value=1000), patch.object(zoned, "run") as run:
            with self.assertRaisesRegex(RuntimeError, "disposable"):
                zoned.capture(Path("shora"), Path("shorafs"), scratch, "raid10", "shorafs-t1", "group", "1")
            scratch.assert_not_called()
            run.assert_not_called()
        with self.assertRaisesRegex(RuntimeError, "fixture"):
            zoned._scratch(Path("unrelated"), Path("other"))

    def test_replay(self):
        rows, io = report.audit([self.smoke], self.expected)
        self.assertEqual((len(rows), len(io)), (13, 9 * 4 * 12))
        for phase, closed, reports, writes in (("seq-write", 12, 44, 20), ("randwrite-qd32", 272, 552, 276)):
            for name, count in (("zone_close", closed), ("zone_report", reports), ("data_write", writes)):
                self.assertEqual(sum(r["calls"] for r in io if r["phase"] == phase and r["operation"] == name),
                                 count)
        with self.assertRaisesRegex(RuntimeError, "three"):
            report.summary(rows)

    def test_explicit_close(self):
        root = Path(__file__).resolve().parents[1]
        base = next(archive.records(root / "results" / "s6-zoned.jsonl.gz"))
        key = [(base["layout"], base["stack"], "base", base["rep"])]
        report.audit([base], key)
        base["options"].append("--no-defer-band-close")
        with self.assertRaises(RuntimeError):
            report.audit([base], key)
        base.update(profile="explicit-close")
        base["stats"].update(band_close_auto=0, immediate_band_close=1)
        report.audit([base], key)
        group = deepcopy(self.smoke)
        group.update(profile="explicit-close")
        group["stats"].update(band_close_auto=0)
        report.audit([group], self.expected)
        with self.assertRaises(RuntimeError):
            report.audit([group, self.smoke], self.expected * 2)
        for change in (lambda r: r["options"].remove("--no-defer-band-close"),
                       lambda r: r["stats"].update(band_close_auto=1),
                       lambda r: r["stats"].update(defer_band_close=1),
                       lambda r: r["stats"].pop("immediate_band_close")):
            copy = deepcopy(base)
            change(copy)
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                report.audit([copy], key)

    def test_corruption(self):
        for change in (lambda r: r.update(cold_order=[0, 1, 2, 3]),
                       lambda r: r.update(mode="defer"),
                       lambda r: r["volume"].update(zone_blocks=3072),
                       lambda r: r["options"].remove("--linux"),
                       lambda r: r["stats"].update(stage_tree_cache=0),
                       lambda r: r["stats"]["member_io"]["inputs"][0]["zone_close"].update(failures=1),
                       lambda r: r["members"][3]["end"].update(begin_ns=1),
                       lambda r: r["members"].pop(),
                       lambda r: r["jobs"].pop()):
            copy = deepcopy(self.smoke)
            change(copy)
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                report.audit([copy], self.expected)


if __name__ == "__main__":
    unittest.main()
