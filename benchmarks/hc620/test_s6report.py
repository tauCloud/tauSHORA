"""Exercise report generation from synthetic complete and incomplete S6 archives."""

import csv
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import s6archive as archive
import s6report as report
from test_s6archive import build, dump


class Report(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.refs = archive.references(report.ROOT)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        self.data = self.work / "public"
        self.jobs, self.checks = build()

    def publish(self, jobs=None, checks=None, *, final=False):
        dump(self.work / "jobs", self.jobs if jobs is None else jobs)
        dump(self.work / "checks", self.checks if checks is None else checks)
        archive.publish(self.work / "jobs", self.work / "checks", self.data, self.refs, final=final)

    def test_phase_hits_include_cold_single_pages(self):
        for row in self.checks:
            if row["stack"] == report.T1:
                row["metrics"].update(tier_qd1_eligible=100 * row["rep"], tier_qd1_hits=7,
                                      tier_qd32_eligible=0, tier_qd32_hits=0)
        self.publish(final=True)
        result = report.render(self.data, final=True)
        self.assertIn("3.50%（21/600）", result)
        self.assertIn("无请求", result)
        self.assertIn("40.00%（120/300）", result)

    def test_full_final_and_subset(self):
        # Change one stack's rates and p99 independently to check both ratios.
        for rec in self.jobs:
            if rec["job"]["stack"] != "shorafs-hdd":
                continue
            stat = rec["raw"]["jobs"][0][rec["job"]["op"].removeprefix("rand")]
            stat["runtime"] *= 2
            stat["bw_bytes"] //= 2
            stat["iops"] /= 2
            rec["wall_ms"] *= 2
            lat = stat["lat_ns"]
            lat["percentile"]["99.000000"] = 4000000
        self.publish(final=True)
        result = report.render(self.data, final=True)
        for expected in ("336/336", "60/60", "112/112", "两项同时改善 24 项", "2.00 / 0.75",
                         "11 月单轮", "S1.5 三轮", "40.00%（120/300）", "10.50 / 10.50"):
            self.assertIn(expected, result)
        self.assertEqual(result.count("2.00 / 0.75"), 24)
        for secret in ("private", "sha256", "a"*64, str(self.work), "session"):
            self.assertNotIn(secret, result)
        preview = report.render(self.data, layouts=["raid0"], stacks=[report.T1])
        self.assertIn("预览", preview)
        self.assertIn("6/6 格", preview)
        self.assertIn("11 月单轮 | 2/6 | 5/6 | 2/6", preview)
        self.assertIn("528.52 / 2016.40 IOPS", preview)
        self.assertIn("528.52 / 2066.66 IOPS", preview)
        self.assertNotIn("RAID10", preview)
        with self.assertRaises(report.ReportError):
            report.render(self.data, final=True, layouts=["raid0"])

    def test_requirement_scopes_and_tail_range(self):
        # All three sequential reads pass on rate. Two p99 misses affect only T1.
        for r in self.jobs:
            j = r["job"]
            if j["layout"] != "raid0" or j["workload"] != "seq-read":
                continue
            n = j["rep"] - 1
            lat = r["raw"]["jobs"][0]["read"]["lat_ns"]
            lat["percentile"]["99.000000"] = lat["percentile"]["99.900000"] = (3, 490, 500)[n] * 10**6
            lat["max"] = (4, 600, 1050)[n] * 10**6
        self.publish(final=True)
        lines = (self.data / "report.md").read_text().splitlines()
        for stack, expected in ((report.T1, "1/6"), ("xfs", "1/2"), ("btrfs", "1/2"),
                                (report.HDD, "—"), ("raw", "—")):
            line, = [r for r in lines if r.startswith(f"| raid0 | {stack} |")]
            self.assertTrue(line.endswith(f"| {expected} | {expected} |"), line)
        text = report.render(self.data, final=True)
        for item in ("XFS 顺序速率 | 7/8 | 7/8", "Btrfs 顺序速率 | 7/8 | 7/8",
                     "T1 随写至少十倍 | 0/8 | 0/8", "固定顺序读写进阶目标的有 3/8",
                     "最慢一次 I/O 为 1050.00 ms"):
            self.assertIn(item, text)
        _, _, cells = report.load(self.data, final=True)
        cell = cells[1]
        self.assertEqual([cell[k + "_p99_ms"] for k in ("min", "median", "max")], [3, 490, 500])
        self.assertEqual([cell[k + "_max_ms"] for k in ("min", "median", "max")], [4, 600, 1050])
        preview = report.render(self.data, stacks=["xfs"], layouts=["raid0"])
        self.assertIn("XFS 顺序速率 | 1/2 | 1/2", preview)
        self.assertNotIn("| T1 随写", preview)
        self.assertNotIn("| Btrfs", preview)

    def test_partial_groups_and_no_assumed_zeros(self):
        # One complete stack and one group pending a remount.
        self.publish(self.jobs[:24], self.checks[:3])
        text = report.render(self.data)
        self.assertIn("24/336", text)
        self.assertIn("3/60", text)
        self.assertIn("6/112", text)
        self.assertIn("暂无可按同布局", text)
        self.assertNotIn("0.00 / 0.00", text)
        self.assertIn("待齐", text)
        hdd = report.render(self.data, stacks=[report.HDD])
        self.assertIn("0/24 格", hdd)
        self.assertIn("暂无完整三轮结果", hdd)
        self.assertNotIn("速率达标", hdd)
        with self.assertRaises(report.ReportError):
            report.render(self.data, final=True)

    def test_empty_and_zero_queries(self):
        self.publish([], [])
        result = report.render(self.data)
        self.assertIn("0/336", result)
        self.assertNotIn("命中率", result)
        self.assertEqual(report._hit_ratio([{"tier_hits": 0, "tier_misses": 0}]*3), "无查询")
        self.assertEqual(report._hit_ratio([{"tier_hits": 0, "tier_misses": 5}]*3), "0.00%（0/15）")

    def test_weighted_hits_and_missing_counter(self):
        self.checks[0]["metrics"].update(tier_hits=100, tier_misses=0)
        self.checks[1]["metrics"].update(tier_hits=0, tier_misses=1)
        self.checks[2]["metrics"].update(tier_hits=0, tier_misses=99)
        del self.checks[15]["metrics"]["tier_misses"]
        self.publish(final=True)
        result = report.render(self.data, final=True)
        self.assertIn("50.00%（100/200）", result)
        self.assertIn("计数不全", result)

    def test_no_unreviewed_fields_and_no_csv_drift(self):
        self.publish(self.jobs[:18], self.checks[:3])
        for filename, field, value in (("jobs.csv", "report", "final"), ("checks.csv", "tier_hits", "0"),
                                       ("cells.csv", "median_rate", "0")):
            path = self.data / filename
            original = path.read_bytes()
            with path.open(newline="") as f:
                rows = list(csv.reader(f))
            # The last cell is missing. A substituted zero must be rejected even
            # if this layout will not be included in the selected preview.
            rows[-1][rows[0].index(field)] = value
            with path.open("w", newline="") as f:
                csv.writer(f).writerows(rows)
            with self.subTest(filename=filename), self.assertRaisesRegex(report.ReportError, filename):
                report.render(self.data, layouts=["raid0"])
            path.write_bytes(original)
        path = self.data / "evidence.jsonl.gz"
        records = list(archive.records(path))
        records[0]["raw"]["private-name"] = "private-path"
        path.unlink()
        archive.save_evidence(path, records)
        with self.assertRaises(report.ReportError) as caught:
            report.render(self.data)
        self.assertNotIn("private", str(caught.exception))

    def test_cli_check_fails_on_stale_markdown(self):
        self.publish(self.jobs[:18], self.checks[:3])
        output = self.work / "summary.md"
        cli = [sys.executable, "-B", report.__file__, str(self.data)]
        subprocess.run([*cli, "--output", str(output)], check=True)
        subprocess.run([*cli, "--check", str(output)], check=True)
        output.write_text("expired", encoding="utf8")
        result = subprocess.run([*cli, "--check", str(output)], capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(output.read_text(), "expired")


if __name__ == "__main__":
    unittest.main()
