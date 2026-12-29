"""Phase counter regression tests with standalone synthetic traces."""

import ast
import csv
import gzip
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import s6archive as archive
import s6capture as capture
import s6report as report
import s6tails
from test_s6archive import build
from test_s6capture import STAMP, stream


def extended(record):
    expected = record["job"]
    rec = record["raw"]["jobs"][0]
    stat = rec[expected["op"].removeprefix("rand")]
    slat_n = stat["total_ios"] + int(expected["op"].startswith("rand"))
    stat["slat_ns"] = {"N": slat_n, "mean": 200000, "max": 500000, "other": "private"}
    stat["clat_ns"].update(mean=800000, max=3800000, percentile={"99.000000": 2600000})
    stat.update(iops_min=102, iops_max=930)
    rec["latency_ms"] = {">=2000": 0, "unsafe": "private"}
    return stat, rec


def fixture():
    jobs, checks = build()
    jobs = jobs[:6]
    checks[0]["metrics"]["tier_writes"] = 57
    for rec in jobs:
        extended(rec)
    lines = []
    after = 0
    for line in stream(jobs, checks[0]).splitlines():
        if " TIER " in line and " tier_qd" in line:
            prefix, payload = line.split(" {", 1)
            before, end = ast.literal_eval("[{" + payload.replace("} {", "}, {") + "]")
            before["writes"] = after
            after += 18
            end["writes"] = after
            line = f"{prefix} {before} {end}"
        lines.append(line)
        if line.startswith("S6J "):
            workload = json.loads(line[4:])["job"]["workload"]
        if ((" RESULT " in line and " warm " not in line and not workload.startswith("randread"))
                or (" TIER " in line and " tier_qd" in line)):
            data = {"live": 32 << 30, "written": (32 << 30) + after * 4096, "unrelated": "private"}
            lines.append(f"{STAMP}SPACE {workload} " + json.dumps(data))
    return "\n".join(lines) + "\n"


class Tails(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.logs = self.work / "input.log"
        self.out = self.work / "public"

    def publish(self, text):
        self.logs.write_text(text)
        capture.capture([self.logs], self.out)

    def replay(self):
        again = self.work / "again"
        archive.publish(self.out / "evidence.jsonl.gz", self.out / "checks.jsonl.gz",
                        again, archive.references(report.ROOT))
        for path in again.iterdir():
            self.assertEqual(path.read_bytes(), (self.out / path.name).read_bytes())
            payload = gzip.decompress(path.read_bytes()) if path.suffix == ".gz" else path.read_bytes()
            self.assertNotIn(b"private", payload)

    def test_phase_replay(self):
        self.publish(fixture())
        rows = report.load(self.out, with_tails=True)[-1]
        self.assertEqual(len(rows), 6)
        read = rows[4]
        self.assertNotEqual(read["slat_n"], read["clat_n"])
        self.assertEqual(read["lat_n"], read["clat_n"])
        self.assertIsNone(read["slat_p99_ms"])
        self.assertEqual(read["clat_p99_ms"], 2.6)
        self.assertEqual((read["iops_min"], read["iops_max"]), (102, 930))
        self.assertEqual((read["live_bytes"], read["written_bytes"]), (32 << 30, (32 << 30) + 36 * 4096))
        self.assertEqual((read["tier_hits"], read["tier_eligible"], read["tier_writes"]), (20, 100, 18))
        self.assertIsNone(rows[0]["tier_writes"])
        text = s6tails.render(self.out)
        self.assertIn("6/336", text)
        self.assertIn("有并发进展", text)
        self.assertIn("| 顺读 | 1 | 0 |", text)
        self.replay()
        path = self.out / "tails.csv"
        path.write_text(path.read_text().replace("0.2,,0.5", "0.2,0,0.5", 1))
        with self.assertRaises(report.ReportError):
            report.load(self.out)
        path.unlink()
        with self.assertRaises(report.ReportError):
            s6tails.render(self.out)

    def test_legacy_stability(self):
        jobs, checks = build()
        self.publish(stream(jobs[:6], checks[0]))
        self.assertFalse((self.out / "tails.csv").exists())
        self.assertEqual(report.load(self.out, with_tails=True)[-1], [])
        self.assertIn("缺失值不按零", s6tails.render(self.out))
        self.assertEqual(len(s6tails.overlap_csv(self.out).splitlines()), 1)
        self.replay()
        (self.out / "tails.csv").write_text("unexpected")
        with self.assertRaises(report.ReportError):
            report.load(self.out)

    def test_boundaries_of_peak(self):
        floor = s6tails.progress_floor
        # Half the 201 requests take at least 5 ms. Four may span the
        # boundaries and two can fit in the 2 * (100 + 1 - 96) ms outside.
        self.assertEqual(floor(201, 2, 100, 96, 10), 94)
        self.assertEqual(floor(201, 2, 100, 95.999, 10), 93)
        self.assertEqual(floor(201, 2, 100, 96, 0), 0)
        self.assertEqual(floor(201, 1, 100, 96, 10), 0)
        self.assertEqual(floor(4, 2, 100, 99, 10), 0)
        self.assertEqual(floor(201, 2, 100, 1, 0.1), 0)

    def test_overlap_csv(self):
        self.publish(fixture())
        data = list(csv.DictReader(s6tails.overlap_csv(self.out).splitlines()))
        self.assertEqual(len(data), 6)
        for row in data:
            self.assertEqual(int(row["within_peak_clat_lower"]), 0)
            self.assertAlmostEqual(float(row["slat_at_peak_clat_us_upper"]),
                                   (float(row["lat_max_ms"]) - float(row["clat_max_ms"])) * 1000)
        (self.out / "tails.csv").write_text("unverified")
        with self.assertRaises(report.ReportError):
            s6tails.overlap_csv(self.out)

    def test_raw_phase_binding(self):
        rec = build()[0][0]
        stat, fio = extended(rec)
        stat["slat_ns"]["percentile"] = {"99.000000": 300000}
        stat["lat_ns"]["max"] = 2001001000
        stat["clat_ns"]["max"] = 2001000001
        stat["lat_ns"]["mean"] = 1200000
        stat["clat_ns"]["mean"] = 1000000
        fio["latency_ms"][">=2000"] = 0.01
        saved = archive.measurement(rec, rec["job"])[1]
        self.assertEqual(saved["raw"]["jobs"][0]["latency_ms"], {">=2000": .01})
        self.assertEqual(saved["raw"]["jobs"][0]["write"]["slat_ns"]["percentile"]["99.000000"], 300000)
        for obj, field, value in [(stat["slat_ns"], "N", 32769), (stat["slat_ns"], "max", 2001001001),
                                  (stat["slat_ns"], "mean", float("nan")), (stat["slat_ns"], "mean", 1),
                                  (stat["clat_ns"], "mean", 0), (stat["clat_ns"], "max", 1500000000),
                                  (stat["clat_ns"], "percentile", {"99.000000": 8000000}),
                                  (fio["latency_ms"], ">=2000", 0), (fio["latency_ms"], ">=2000", 101),
                                  (stat, "iops_min", 931)]:
            old, obj[field] = obj[field], value
            with self.subTest(field=field), self.assertRaises(ValueError):
                archive.measurement(rec, rec["job"])
            obj[field] = old

    def test_input_refusals(self):
        text = fixture()
        for before, after in [('SPACE seq-write', 'SPACE seq-read'),
                              ('"live": 34359738368', '"live": 0'),
                              ('"written": 34359738368', '"written": 34359738369'),
                              ("'writes': 18", "'writes': 70"),
                              ('"iops_max": 930', '"iops_max": -1'),
                              ('">=2000": 0', '">=2000": 1')]:
            wrong = text.replace(before, after, 1)
            self.assertNotEqual(wrong, text)
            with self.subTest(before=before), self.assertRaises(capture.CaptureError):
                self.publish(wrong)
            self.assertFalse(self.out.exists())

    def test_cli(self):
        self.publish(fixture())
        output = self.work / "report.md"
        args = [sys.executable, "-B", s6tails.__file__, str(self.out)]
        subprocess.run(args + ["--output", str(output)], check=True)
        subprocess.run(args + ["--check", str(output)], check=True)
        output.write_text("stale")
        self.assertNotEqual(subprocess.run(args + ["--check", str(output)], capture_output=True).returncode, 0)


if __name__ == "__main__":
    unittest.main()
