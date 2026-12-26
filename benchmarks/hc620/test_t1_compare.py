"""Exercise the isolated comparison and reject mixed or unfinished sessions."""

import tempfile
from pathlib import Path
import unittest

import s6archive as archive
import s6capture as ingest
import t1_compare as compare
import t1_windows as t1
from test_s6capture import build, stream
import test_t1_windows as fixture


def fixtures(root):
    jobs, checks = build()
    normal, instrumented = [], []
    for check in checks:
        text = stream([j for j in jobs if j["session"] == check["session"]], check)
        normal.append(text)
        if check["stack"] == t1.T1 and check["layout"] in t1.LAYOUTS:
            instrumented.append(fixture.Capture.synthetic(fixture.Capture.tagged(text, check)))
    path, base, candidate = (root / n for n in ("log", "base", "candidate"))
    path.write_text("".join(normal))
    ingest.capture([path], base, final=True)
    path.write_text("".join(instrumented))
    t1.capture([path], candidate)
    return base, candidate


class Comparison(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.base, cls.candidate = fixtures(Path(cls.enterClassContext(tempfile.TemporaryDirectory())))

    def test_compare(self):
        rows, stages = compare.compare(self.base, self.candidate)
        self.assertEqual(len(rows), 12)
        self.assertEqual(len(stages), 36)
        for row in rows:
            self.assertEqual(row["rate_change_pct"], 0)
            self.assertEqual(row["p99_ms_change_pct"], 0)
            for control in ("s15", "original"):
                for metric in ("rate_ok", "p99_ok"):
                    suffix = "_" + control + "_" + metric
                    self.assertIs(type(row["base" + suffix]), bool)
                    self.assertEqual(row["base" + suffix], row["candidate" + suffix])
        for row in stages:
            self.assertEqual(row["data_write_bytes"], 4 * 4096)
            self.assertEqual(row["member_peak_upper_ms"], 1e-6)
            self.assertEqual(row["member_peak_lower_ms"], 1e-6)
            self.assertEqual(row["sync_max_ms"], 1e-6 if row["operation"] == "write" else None)
            self.assertEqual(row["post_sync_ms"], 10.5 if row["phase"].startswith("randwrite") else None)

    def test_cannot_mix_archives(self):
        with self.assertRaises((ValueError, RuntimeError)):
            compare.compare(self.base, self.base)
        with self.assertRaises((ValueError, RuntimeError)):
            compare.compare(self.candidate, self.candidate)
        with self.assertRaisesRegex(RuntimeError, "groups"):
            compare.compare(self.base, self.candidate, layouts=("raid10",))

    def test_stale_derivative(self):
        path = self.candidate / "members.csv"
        contents = path.read_bytes()
        self.addCleanup(path.write_bytes, contents)
        path.write_bytes(contents + b"extra\n")
        with self.assertRaises(ValueError):
            compare.compare(self.base, self.candidate)

    def test_private_fields_rejected(self):
        for name in ("checks", "evidence", "windows"):
            path = self.candidate / (name + ".jsonl.gz")
            contents = path.read_bytes()
            rows = list(archive.records(path))
            if name == "windows":
                rows[0]["evidence"]["stats"]["path"] = 1
            else:
                rows[0]["path"] = "/private"
            try:
                path.unlink()
                archive.save_evidence(path, rows)
                with self.subTest(stream=name), self.assertRaises((ValueError, RuntimeError)):
                    t1.audit(self.candidate)
            finally:
                path.write_bytes(contents)

    def test_no_partial_medians(self):
        rows, _, checks, completed = archive.ingest(self.candidate / "evidence.jsonl.gz",
                                                    self.candidate / "checks.jsonl.gz")
        controls = archive.references(compare.report.ROOT)
        _, _, full = archive.report_tables("candidate", rows, checks, completed, controls)
        chosen = compare.select(full, t1.LAYOUTS)
        for field, value in (("received", 2), ("verified_rounds", 2), ("fio_version", "fio-3.36"),
                             ("qd", 999)):
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                compare.cells(t1.LAYOUTS, chosen, [dict(chosen[0], **{field: value}), *chosen[1:]])
        shifted = [dict(r, median_rate=r["median_rate"] * 1.25,
                        median_p99_ms=r["median_p99_ms"] * .5) for r in chosen]
        summary = compare.cells(t1.LAYOUTS, chosen, list(reversed(shifted)))
        self.assertEqual({(r["rate_change_pct"], r["p99_ms_change_pct"]) for r in summary}, {(25, -50)})


if __name__ == "__main__":
    unittest.main()
