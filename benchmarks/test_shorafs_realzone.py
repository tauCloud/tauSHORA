"""Guard the large-zone comparison against partial and inconsistent evidence."""

import csv
import tempfile
import unittest
from pathlib import Path

import shorafs_realzone as trace


class RealZone(unittest.TestCase):
    base = Path(__file__).parent / "results/s6-realzone.txt"
    resume = base.with_name("s6-realzone-resume.txt")

    def test_archive(self):
        first, _ = trace.verify(self.base)
        hot, uniform = trace.verify(self.resume)
        self.assertEqual(sum(r["gc_resumed_slices"] for r in hot), 121)
        self.assertEqual(sum(r["gc_stale_hints"] for r in hot), 1049)
        self.assertTrue(all(r["gc_resumed_slices"] == 0 for r in uniform))
        self.assertLess(sum(r["slot_loads"] for r in hot), sum(r["slot_loads"] for r in first))

    def test_budgeted_replay(self):
        before = trace.verify(self.base.with_name("s6-longgc-before.txt"), 96)
        after = trace.verify(self.base.with_name("s6-longgc-bound.txt"), 96)
        for left, right in zip(before, after, strict=True):
            for a, b in zip(left, right, strict=True):
                self.assertEqual(a.keys(), b.keys())
                for key in a:
                    if not key.endswith(("_ms", "_ns", "_us", "_kib", "MiB_s")):
                        self.assertEqual(a[key], b[key], (key, a["hot"], a["batch"]))
        with self.assertRaises(ValueError):
            trace.verify(self.base.with_name("s6-longgc-bound.txt"))

    def test_requested_length(self):
        for bad in (0, 33, 35, 96, 257):
            with self.subTest(batches=bad), self.assertRaises(ValueError):
                trace.verify(self.resume, bad)
        with self.resume.with_name("s6-realzone-resume-hot.csv").open(newline="") as source:
            header, *data = csv.reader(source)
        # Repeat an ordinary clean batch with adjusted counters before GC
        # to exercise a longer trace without making the old proof sufficient.
        for i in range(1, len(data) + 1):
            data[i-1][header.index("batch")] = str(i + 1)
        extra = data[0].copy()
        extra[header.index("batch")] = "1"
        extra[header.index("drained")] = "0"
        extra[header.index("replaced")] = str(16 * trace.MIB)
        extra[header.index("written")] = str(trace.LIVE)
        self.assertEqual(len(trace.parse(iter([header, extra, *data]), True, 35)), 35)
        with self.assertRaises(ValueError):
            trace.parse(iter([header, extra, *data]), True)

    def test_invalid_samples(self):
        with self.resume.with_name("s6-realzone-resume-hot.csv").open(newline="") as source:
            header, *data = csv.reader(source)
        for field, value in (("batch", "3"), ("hot", "0"), ("total_ms", "nan"), ("live", "0"),
                             ("write_max_us", "0"), ("step_ms", "1e7"), ("drained", "1"), ("relocated", "4096"),
                             ("written", "0"), ("gc_audit_us", "999999"), ("gc_resumed_slices", "1")):
            with self.subTest(field=field), self.assertRaises(ValueError):
                row = data[0].copy()
                row[header.index(field)] = value
                trace.parse(iter([header, row, *data[1:]]), True)
        for rows in (data[:-1], data + data[-1:], data[:-1] + data[:1]):
            with self.assertRaises(ValueError):
                trace.parse(iter([header, *rows]), True)

    def test_slot_lookup_preserves_work(self):
        before = trace.verify(self.resume)
        after = trace.verify(self.base.with_name("s6-realzone-pair.txt"))
        for a, b in zip(before, after, strict=True):
            for first, second in zip(a, b, strict=True):
                for key in first:
                    if not key.endswith(("_ms", "_ns", "_us", "_kib", "MiB_s")):
                        self.assertEqual(first[key], second[key], key)

    def test_recovery_evidence(self):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp) / self.resume.name
            for mode in ("hot", "uniform"):
                path = self.resume.with_name(f"{self.resume.stem}-{mode}.csv")
                (log.parent / path.name).write_bytes(path.read_bytes())
            text = self.resume.read_text()
            for key in ("GC resets=", "PASS 139264", "Exit status: 0"):
                with self.subTest(key=key), self.assertRaises(ValueError):
                    log.write_text(text.replace(key, "interrupted", 1))
                    trace.verify(log)
            log.write_text(text)
            (log.parent / path.name).write_bytes(b"")
            with self.assertRaisesRegex(ValueError, "digest mismatch"):
                trace.verify(log)


if __name__ == "__main__":
    unittest.main()
