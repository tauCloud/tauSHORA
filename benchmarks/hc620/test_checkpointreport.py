"""Offline checks for checkpoint attribution and gap counting."""
import unittest

import checkpointreport as cp


class Checkpoints(unittest.TestCase):
    def test_gap_boundaries(self):
        self.assertEqual(list(cp.intervals(["1001, 1, 1, 4096, 0",
                                            "2001, 1, 1, 4096, 0",
                                            "3222, 1, 1, 4096, 0"])), [(0, 1001), (2001, 3222)])
        with self.assertRaises(ValueError):
            list(cp.intervals(["100, 1, 0, 4096, 0"]))

    def test_publication_and_gap_alignment(self):
        stage = {k + "_ns": 0 for k in cp.STAGES}
        stage.update(checkpoints=7, checkpoint_ns=5000000000, last_ns=1500000000,
                     last_runs=256, page_bytes=1024**2, span_bytes=2*1024**2,
                     publish_unix_ns=12500000000, write_ns=1000000000, verify_ns=400000000)
        stat = dict(checkpoints=[[7, 5000000000, 1500000000, 256]], stages=[stage])
        result, = cp.stages(stat, 10000, [(0, 1200), (1210, 2600)])
        self.assertEqual((result["start_ms"], result["end_ms"]), (1000, 2500))
        self.assertEqual((result["gap_ms"], result["overlap_ms"]), (1390, 1290))
        self.assertEqual(result["other_ms"], 100)
        late, = cp.stages(stat, 10000, [(3000, 6000)])
        self.assertEqual((late["overlap_ms"], late["gap_ms"]), (0, 0))
        for bad in ([], [stage | {"checkpoints": 8}], [stage | {"flush_ns": 200000000}],
                    [stage | {"span_bytes": 0}], [stage | {"last_runs": 128}]):
            with self.assertRaises(ValueError):
                list(cp.stages(stat | {"stages": bad}, 10000, []))
