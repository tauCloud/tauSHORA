"""Offline guards for the four-HC620 native raw measurements."""
from dataclasses import replace
import csv
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import MagicMock, patch

import acceptance as a
from inventory import cmr
import raw
from test_acceptance import sample


def zones(layout, written):
    length, capacity = raw.geometry(layout)
    result = []
    for i in range(130):
        wp = min(written, capacity)
        result.append(cmr.Zone(i * length, length, capacity, wp, 14 if wp == capacity else 4 if wp else 1, 2))
        written -= wp
    return result


class Raw(unittest.TestCase):
    def test_extent_and_edges(self):
        for layout, length, cap, touched in (("raid0", 1024, 1024, 32), ("raid10", 512, 512, 64),
                                             ("raid5", 1024, 768, 43), ("raid6", 512, 512, 64)):
            self.assertEqual(raw.geometry(layout), (length * a.MIB, cap * a.MIB))
            before = zones(layout, 0)
            after = zones(layout, a.SIZE)
            raw.check_extent(layout, before, 0)
            raw.check_extent(layout, after, a.SIZE)
            self.assertEqual(sum(z.cond != 1 for z in after), touched)
            end = (43520 if layout == "raid5" else 32768) * a.MIB
            self.assertEqual(raw.edge_offsets(layout), (0, end - 4096))
            for invalid in (after[:-1], after[::-1], before, zones(layout, a.SIZE + 4096)):
                with self.assertRaises(ValueError):
                    raw.check_extent(layout, invalid, a.SIZE)
            with self.assertRaises(ValueError):
                raw.check_extent(layout, after, 0)

    def test_raid5_short_zone_and_reopen(self):
        state = zones("raid5", a.SIZE)
        state[0] = replace(state[0], wptr=state[0].length)
        raw.check_extent("raid5", state, a.SIZE)
        self.assertEqual(state[42].wptr, 512 * a.MIB)
        with patch.object(raw, "report", return_value=state), patch.object(raw, "edges", return_value="expected"):
            raw.check_reopen("raid5", "expected")
            with self.assertRaises(ValueError):
                raw.check_reopen("raid5", "changed")
            state[42] = replace(state[42], cond=14)
            with self.assertRaises(ValueError):
                raw.check_reopen("raid5", "expected")

    def test_queue(self):
        queue = dict(zoned="host-managed", logical_block_size="4096", nr_zones="130", chunk_sectors="2097152",
                     max_open_zones="125", max_active_zones="128", write_cache="write back", fua="1")
        raw.check_queue("raid5", queue)
        for key in queue:
            with self.assertRaises(ValueError):
                raw.check_queue("raid5", {**queue, key: "0"})

    def test_memory_keeps_only_numeric_fields(self):
        with patch.object(Path, "read_text", side_effect=[
            "Name: private\nVmRSS: 240 kB\nVmHWM: 320 kB\nThreads: 10\n",
            "0000-0000 [rollup]\nPrivate_Dirty: 120 kB\nAnonHugePages: 0 kB\n",
        ]):
            self.assertEqual(raw.memory(123), dict(VmRSS=240, VmHWM=320, Threads=10,
                                                   Private_Dirty=120, AnonHugePages=0))
        with patch.object(Path, "read_text", return_value=""):
            with self.assertRaises(ValueError):
                raw.memory(123)

    def test_only_reset_verified_extents_between_pairs(self):
        members = list(range(4))
        for corrupt in (True, False):
            with (tempfile.TemporaryDirectory() as tmp,
                  patch.object(Path, "read_text", return_value="mock queue"),
                  patch.object(raw, "check_queue"),
                  patch.object(raw, "measure") as measure,
                  patch.object(raw, "memory", return_value={"VmRSS": 240, "VmHWM": 320}) as memory,
                  patch.object(raw, "report") as report,
                  patch.object(raw, "edges") as edges,
                  patch.object(raw.subprocess, "run") as run):
                export = MagicMock()
                export.return_value.__enter__.return_value.poll.return_value = None
                report.side_effect = [zones("raid5", 0), zones("raid5", a.SIZE)] * 3
                edges.side_effect = ["a", "changed"] if corrupt else ["a", "a", "b", "b", "c", "c"]
                args = Path(tmp), "raid5", members, export, MagicMock()
                if corrupt:
                    with self.assertRaisesRegex(ValueError, "edge data changed"):
                        raw.exercise(*args)
                    run.assert_not_called()
                    self.assertEqual(measure.call_count, 2)
                else:
                    raw.exercise(*args)
                    self.assertEqual(export.call_count, 4)
                    self.assertEqual(measure.call_count, 6)
                    self.assertEqual(memory.call_count, 6)
                    self.assertEqual(run.call_count, 2)
                    for call in run.call_args_list:
                        self.assertEqual(call.args[0], ["blkzone", "reset", "-c", "43", raw.DEVICE])
                        self.assertTrue(call.kwargs["check"])

    def test_raw_report(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "results").mkdir()
            for name, layout, stack, rep, op in a.matrix():
                if layout == "media" or stack == "raw":
                    runtime = 40960 if layout == "raid0" else 60000
                    payload = sample(layout, stack, op, runtime, rep)
                    (root / "results" / f"{name}.json").write_text(json.dumps(payload))
            buf = io.StringIO()
            self.assertFalse(a.report(root, buf, raw_only=True))
            rows = list(csv.DictReader(io.StringIO(buf.getvalue())))
            self.assertEqual(len(rows), 12)
            writes = [r for r in rows if r["stack"] == "raw" and r["op"] == "write"]
            self.assertEqual([r["short_rate"] for r in writes], ["PASS", "PASS", "MISS", "PASS"])
            self.assertEqual(float(writes[2]["media_pct"]), 33.33)
            with self.assertRaises(ValueError):
                a.report(root, io.StringIO())
            (root / "results" / "raid6-raw-3-read.json").unlink()
            with self.assertRaises(ValueError):
                a.report(root, io.StringIO(), raw_only=True)
