"""Check the retained S6 worker turns against their run and batch records."""

import csv
import io
from pathlib import Path
import unittest
import zipfile

import shorafs_maintenance as trace


ROOT = Path(__file__).resolve().parent / "results"
RUN = "s6-guard-turns"


def table(stream):
    return list(csv.DictReader(stream, strict=True))


def measurements(archive, name, kind):
    with archive.open(f"{name}/{kind}.csv") as data:
        return [{k: int(v) for k, v in r.items()} for r in table(io.TextIOWrapper(data))]


class Guards(unittest.TestCase):
    def test_original_traces(self):
        with (ROOT / f"{RUN}.csv").open() as data:
            saved = table(data)
        self.assertEqual(len(saved), 10)
        for (name, rows), record in zip(trace.traces(ROOT / f"{RUN}.zip"), saved, strict=True):
            label = Path(name).stem
            self.assertEqual(record.pop("trace"), f"{RUN}.zip/{label}.csv")
            self.assertEqual(record, {k: str(v) for k, v in trace.metrics(rows).items()})
            self.assertEqual(rows[0]["writers"], 4)
            self.assertEqual(rows[0]["fair"], int(label.startswith("fair")))
            self.assertEqual(rows[0]["adaptive"], int(label.startswith("adaptive")))
            self.assertEqual(len(rows), 96 if label.startswith("adaptive") or
                             label in ("observed", "guarded") else 8)

    def test_worker_intervals(self):
        names = ["minimal", "small", "observed", "guarded"]
        with (ROOT / f"{RUN}-timing.csv").open() as data:
            saved = table(data)
        self.assertEqual([r["name"] for r in saved], names)
        with zipfile.ZipFile(ROOT / f"{RUN}-detail.zip") as archive, zipfile.ZipFile(ROOT / f"{RUN}.zip") as runs:
            members = [f"{n}/{k}.csv" for n in names for k in ("guards", "joined", "peaks")]
            self.assertCountEqual(archive.namelist(), members)
            for expected in saved:
                name = expected["name"]
                batches = trace.verify_pair(runs.read(f"{name}.csv"), runs.read(f"{name}.log"), None)
                with self.subTest(name=name):
                    self.compare(archive, name, batches, expected)

    def compare(self, archive, name, batches, expected):
        workers = measurements(archive, name, "guards")
        joined = measurements(archive, name, "joined")
        peaks = measurements(archive, name, "peaks")
        spans = [r["end"] - r["begin"] for r in workers]
        self.assertGreater(min(spans), 0)
        self.assertTrue(all(a["end"] <= b["begin"] for a, b in zip(workers, workers[1:])))
        self.assertTrue(all(r["handoff"] in (0, 1) for r in workers))
        by_call = {}
        gaps = []
        for j in joined:
            call = (j["batch"], j["index"])
            self.assertNotIn(call, by_call)
            by_call[call] = j
            self.assertTrue(1 <= j["batch"] <= len(batches) and 0 <= j["index"] <= trace.CALLS)
            self.assertEqual(j["joined"], 1)
            self.assertTrue(0 <= j["handoff_ns"] <= j["wait_ns"])
            start, end, turns = j["first_worker"], j["last_worker"], j["worker_turns"]
            if not turns:
                self.assertEqual((start, end, j["handoffs"], j["first_guard_ns"], j["later_guards_ns"]),
                                 (-1, -1, 0, 0, 0))
                continue
            self.assertTrue(0 <= start <= end < len(workers))
            self.assertEqual(end - start + 1, turns)
            self.assertTrue(workers[start]["handoff"])
            self.assertEqual(sum(w["handoff"] for w in workers[start:end+1]), j["handoffs"])
            self.assertEqual(spans[start], j["first_guard_ns"])
            self.assertEqual(sum(spans[start+1:end+1]), j["later_guards_ns"])
            self.assertLessEqual(workers[end]["end"] - workers[start]["begin"], j["handoff_ns"])
            if turns > 1:
                gaps.append(workers[start+1]["begin"] - workers[start]["end"])
        for peak, batch in zip(peaks, batches, strict=True):
            self.assertEqual(peak["batch"], batch["batch"])
            self.assertTrue(0 <= peak["index"] < trace.CALLS)
            self.assertAlmostEqual(peak["wait_ns"] / 1000, batch["wait_max_us"], delta=0.001)
            match = by_call.get((peak["batch"], peak["index"]))
            self.assertEqual(bool(match), bool(peak["joined"]))
            if match:
                self.assertEqual(peak, match)
            else:
                self.assertEqual(peak["worker_turns"], 0)
        counts = dict(workers=len(workers), explicit=sum(w["handoff"] for w in workers), joined=len(joined),
                      timed_out=sum(not j["handoffs"] for j in joined), multi=len(gaps),
                      multiple_handoffs=sum(j["handoffs"] > 1 for j in joined),
                      max_guards=max(j["worker_turns"] for j in joined),
                      later_ms=round(sum(j["later_guards_ns"] for j in joined) / 1e6, 4),
                      max_later_ms=round(max(j["later_guards_ns"] for j in joined) / 1e6, 4),
                      max_join_ms=round(max(j["handoff_ns"] for j in joined) / 1e6, 4),
                      peak_delayed=sum(j["worker_turns"] > 1 for j in peaks),
                      longest_turn_ms=round(max(spans) / 1e6, 4), gap_lt_2ms=sum(g < 2000000 for g in gaps),
                      min_gap_ns=min(gaps))
        self.assertEqual(expected, dict(name=name, **{k: str(v) for k, v in counts.items()}))


if __name__ == "__main__":
    unittest.main()
