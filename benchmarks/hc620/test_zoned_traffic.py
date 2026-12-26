"""Replay the public Linux member traces. This test needs no devices or FUSE."""

import csv
import io
from pathlib import Path
import unittest

import s6archive as archive
import s6matrix as matrix
import s6zoned as zoned
import s6zoned_report as report
import zoned_traffic as traffic


ROOT = Path(__file__).resolve().parents[1] / "results"


class Replay(unittest.TestCase):
    def csv_matches(self, stem, rows):
        out = io.StringIO()
        writer = csv.DictWriter(out, fieldnames=list(rows[0]), lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)
        self.assertEqual(out.getvalue(), (ROOT / f"{stem}.csv").read_text())

    def check_archive(self, stem, stack=None):
        cases = list(archive.records(ROOT / f"{stem}.jsonl.gz"))
        schedule = [entry for rep in matrix.ROUNDS for entry in zoned.order(rep)
                    if stack is None or entry[1] == stack]
        self.assertEqual(len(cases), 36 if stack else 72)
        app, members = report.audit(cases, schedule)
        self.assertEqual((len(app), len(members)), (13 * len(cases), 432 * len(cases)))
        self.csv_matches(stem, app)
        self.csv_matches(stem + "-summary", report.summary(app))
        rows = traffic.traffic(cases, stack)
        self.assertEqual(len(rows), 2 * len(cases))
        self.csv_matches(stem + "-traffic", rows)
        for row in rows:
            if row["phase"] == "seq-write":
                self.assertEqual(row["callbacks"], 3 * 32)
            self.assertEqual(row["close_per_1k"], round(row["zone_close"] * 1000 / row["callbacks"], 6))
        self.assertEqual(sum(r["zone_report"] for r in rows), sum(
            r["calls"] for r in members if r["operation"] == "zone_report" and r["phase"] in matrix.WORKLOADS))
        with self.assertRaisesRegex(RuntimeError, "trial count"):
            traffic.traffic(cases[:-1], stack)
        return rows

    def test_all_layouts(self):
        rows = self.check_archive("s6-zoned")
        for layout in matrix.LAYOUTS:
            for stack in ("shorafs-hdd", "shorafs-t1"):
                writes = {r["mode"]: r for r in rows if r["layout"] == layout and
                          r["stack"] == stack and r["phase"] == "seq-write"}
                self.assertLess(writes["defer"]["zone_close"], writes["base"]["zone_close"])
                self.assertLess(writes["group"]["data_write"], writes["defer"]["data_write"])

    def test_packed_closes(self):
        old, new = (self.check_archive("s6-packed-" + tag, "shorafs-t1") for tag in ("old", "new"))
        for before, after in zip(old, new, strict=True):
            label = tuple(before[k] for k in ("layout", "mode", "phase"))
            self.assertEqual(label, tuple(after[k] for k in ("layout", "mode", "phase")))
            _, mode, phase = label
            if phase == "seq-write":
                for field in ("zone_close", "zone_report", "data_write"):
                    self.assertEqual(before[field], after[field], (label, field))
            elif phase.startswith("randwrite") and mode in ("defer", "group"):
                # The timed jobs complete different numbers of I/Os. Compare
                # exact rates, including the ramp in both counters.
                for field in ("zone_close", "zone_report"):
                    self.assertLess(after[field] * before["callbacks"],
                                    before[field] * after["callbacks"], (label, field))


if __name__ == "__main__":
    unittest.main()
