"""Offline accounting and rejection checks for the batch evidence."""
import csv
from pathlib import Path
import tempfile
import unittest

import batchreport


class Batch(unittest.TestCase):
    def test_file_modes(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"files.csv"
            fields = ("source round workload mode requests ram_hits tier_hits tier_puts backing_bytes "
                      "warm_bytes evictions resident_bytes pinned_bytes p99_us warm_us").split()
            with path.open("w") as stream:
                writer = csv.writer(stream)
                writer.writerow(fields)
                for i in (1,2,3):
                    for work in ("hot","selected","scan","mixed"):
                        for mode in ("off","auto","pin","tier"):
                            count = 512 if work == "scan" else 1024
                            hits = 1 if mode == "tier" and work == "hot" else 0
                            writer.writerow(["direct",i,work,mode,count,0,hits,0,(count-hits)*4096,0,0,0,0,1,0])
            self.assertEqual(len(batchreport.files(path)),16)
            with self.assertRaises(ValueError):
                batchreport.files(path,"synthetic")
            good = path.read_text()
            path.write_text(good.replace("4194304","4194303",1))
            with self.assertRaises(ValueError):
                batchreport.files(path)
            path.write_text(good.rsplit("\n",2)[0])
            with self.assertRaises(ValueError):
                batchreport.files(path)

    def test_checkpoint_overlap(self):
        stages = [dict(start_ms=100, end_ms=800, checkpoint=4),
                  dict(start_ms=900, end_ms=1800, checkpoint=5)]
        rows = list(batchreport.aligned_gaps("test", "fill-4", [(200, 1800), (1800, 3000)], stages))
        self.assertEqual((rows[0]["matches"], rows[0]["checkpoint"], rows[0]["overlap_ms"]), (2, 5, 900))
        self.assertEqual((rows[1]["matches"], rows[1]["checkpoint"], rows[1]["overlap_ms"]), (0, "", 0))

    def test_long_profile_and_payload(self):
        a = batchreport.acceptance
        size = 64 << 30
        opts, targets = a.job("raid5", "raw", "write", size=size)
        self.assertEqual((opts["size"], opts["io_size"]), ("88064M", "64G"))
        self.assertEqual(a.job("raid5", "raw", "write")[0]["io_size"], "32G")
        self.assertEqual(a.job("raid10", "btrfs", "read", size=48 << 30)[0]["size"], "48G")
        with self.assertRaises(ValueError):
            a.job("raid5", "raw", "write", size=size-1)
        io = dict(io_bytes=size, total_ios=65536, runtime=80000,
                  lat_ns={"percentile": {"99.000000": 5000000}})
        sample = {"global options": opts, "jobs": [{"jobname": "test-"+targets[0], "error": 0,
                  "job options": {}, "job_start": 1, "write": io}]}
        self.assertEqual(a.sample(sample, "test", "raid5", "raw", "write", size=size), (819.2, 5))
        with self.assertRaises(ValueError):
            a.sample(sample, "test", "raid5", "raw", "write")
        io["total_ios"] -= 1
        with self.assertRaises(ValueError):
            a.sample(sample, "test", "raid5", "raw", "write", size=size)

    def test_terminal_evidence(self):
        log = ["10:30:00 WCE restored and final identities verified", "10:30:01 COMPLETE"]
        self.assertEqual(batchreport.status_events(log)[-1], "COMPLETE")
        for damaged in ([], log[:-1], log[1:], [*log, "10:30:02 error"], [*log, "10:30:02 "]):
            with self.assertRaises(ValueError):
                batchreport.status_events(damaged)
