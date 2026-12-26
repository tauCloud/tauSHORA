"""Check the paired read probes on their own and against their controls."""

import csv
from itertools import product
import os
from pathlib import Path
import unittest


class SeededRead(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        default = Path(__file__).with_name("results") / "shorafs-seeded-read.csv"
        with Path(os.getenv("SHORA_SEEDED_CSV", default)).open(newline="", encoding="ascii") as stream:
            cls.rows = list(csv.DictReader(stream))

    def setUp(self):
        keys = product(("no_stripe", "stripe", "second", "first", "recent", "fit"),
                       ("written", "independent"), (1, 2, 3))
        self.runs = {}
        for row, key in zip(self.rows, keys, strict=True):
            self.assertEqual((row["policy"], row["addresses"], int(row["pass"])), key)
            self.runs[key] = {k: int(v) for k, v in row.items() if k not in ("policy", "addresses")}
            self.assertGreaterEqual(min(self.runs[key].values()), 0)

    def test_accounting(self):
        for (policy, addresses, n), r in self.runs.items():
            with self.subTest(policy=policy, addresses=addresses, n=n):
                self.assertEqual(r["calls"], 8192)
                self.assertEqual(r["overlap"], 8192 if addresses == "written" else 118)
                self.assertEqual(r["packs"], 128 if n == 1 else 0)
                self.assertEqual(r["write_records"], 8192 if n == 1 and policy == "recent" else 0)
                self.assertEqual(r["ram_hits"], 8192 if n == 3 and policy == "fit" else 0)
                expected = 0 if policy in ("no_stripe", "stripe") else 8192 - r["ram_hits"]
                self.assertEqual(r["eligible"], expected)
                self.assertLessEqual(r["tier_hits"] + r["fill_records"], r["eligible"])
                self.assertEqual(r["probe_misses"], 0)
                self.assertEqual(r["prefetched"], 0)
                self.assertEqual(r["member_bytes"], r["member_reads"] * 65536)
                self.assertGreaterEqual(r["fs_bytes"], (8192 - r["tier_hits"] - r["ram_hits"]) * 4096)
                self.assertEqual((r["meta_reads"], r["meta_bytes"]), (0, 0))

    def test_packed_locality(self):
        for addresses, count in (("written", 512), ("independent", 8039)):
            base = self.runs["no_stripe", addresses, 1]
            stripe = self.runs["stripe", addresses, 1]
            self.assertEqual(base["raid_hits"], 0)
            self.assertEqual(stripe["member_reads"], count)
            self.assertEqual(base["member_reads"], count + stripe["raid_hits"])
            self.assertEqual(base["fs_bytes"], stripe["fs_bytes"])
            for n in (1, 2, 3):
                second = self.runs["second", addresses, n]
                self.assertEqual(second["member_reads"], self.runs["stripe", addresses, n]["member_reads"])
            self.assertEqual(self.runs["fit", addresses, 3]["member_reads"], 0)

    def test_admission_and_replay(self):
        for addresses, fills, recent in (("written", 7623, 7110), ("independent", 7580, 104)):
            for n in (1, 2, 3):
                first = self.runs["first", addresses, n]
                second = self.runs["second", addresses, n]
                self.assertEqual(first["fill_records"], fills if n == 1 else 0)
                self.assertEqual(first["tier_hits"], 0 if n == 1 else fills)
                self.assertEqual(second["fill_records"] + second["tier_hits"], 0)
                self.assertEqual(self.runs["fit", addresses, n]["fill_records"], 8192 if n == 2 else 0)
            self.assertEqual(self.runs["recent", addresses, 1]["tier_hits"], recent)
        self.assertEqual(self.runs["first", "independent", 2]["member_reads"], 502)
        self.assertEqual(self.runs["stripe", "written", 2]["member_reads"], 0)
        self.assertEqual(self.runs["recent", "independent", 1]["member_reads"], 7939)
        self.assertEqual(self.runs["recent", "written", 1]["member_reads"], 451)


class HintRead(unittest.TestCase):
    coverage = dict(written=8192, independent=118, pairs=132, mixed=2139)
    policies = ("stripe", "first", "recent_only", "recent")
    fields = (
        "plans,hint_members,self_hits,other_hits,double_reads,no_io,t1_with_io,"
        "policy,addresses,pass,calls,overlap,packs,write_records,ram_hits,eligible,"
        "tier_hits,probe_misses,fill_records,raid_hits,prefetched,fs_bytes,member_reads,"
        "member_bytes,meta_reads,meta_bytes"
    ).split(",")

    def load(self, env, filename):
        runs = {}
        default = Path(__file__).with_name("results") / filename
        with Path(os.getenv(env, default)).open(newline="", encoding="ascii") as stream:
            data = csv.DictReader(stream)
            self.assertEqual(data.fieldnames, self.fields)
            for key, row in zip(product(self.policies, self.coverage, (1, 2, 3)), data, strict=True):
                self.assertEqual((row.pop("policy"), row.pop("addresses"), int(row.pop("pass"))), key)
                runs[key] = {k: int(v) for k, v in row.items()}
        return runs

    def check_io(self, runs, counts):
        for (policy, addresses, n), r in runs.items():
            with self.subTest(policy=policy, addresses=addresses, n=n):
                self.assertGreaterEqual(min(r.values()), 0)
                self.assertEqual((r["calls"], r["overlap"]), (8192, self.coverage[addresses]))
                self.assertEqual(r["packs"], 128 if n == 1 else 0)
                self.assertEqual(r["write_records"], 8192 if n == 1 and policy.startswith("recent") else 0)
                self.assertEqual(r["plans"], r["hint_members"])
                self.assertEqual(r["prefetched"], r["hint_members"])
                self.assertEqual(r["self_hits"], r["hint_members"])
                self.assertEqual(r["self_hits"] + r["other_hits"], r["raid_hits"])
                self.assertEqual((r["t1_with_io"], r["double_reads"], r["meta_reads"], r["meta_bytes"]),
                                 (0, 0, 0, 0))
                self.assertEqual(r["member_bytes"], r["member_reads"] * 65536)
                self.assertEqual(r["eligible"], 0 if policy == "stripe" else 8192 - r["ram_hits"])
                self.assertLessEqual(r["tier_hits"] + r["probe_misses"], r["eligible"])
                self.assertLessEqual(r["tier_hits"] + r["ram_hits"], r["no_io"])
                self.assertLessEqual(r["hint_members"], 8192 - r["no_io"])
                self.assertLessEqual(8192 - r["no_io"], r["member_reads"])
                # The second-touch filter can collide on a per-mount hash.
                if n == 1 and not (policy == "recent_only" and r["probe_misses"]):
                    self.assertEqual(r["member_reads"], counts[policy][list(self.coverage).index(addresses)])

    def test_point_hints(self):
        runs = self.load("SHORA_HINT_CSV", "s6-hint-read.csv")
        self.check_io(runs, dict(stripe=(512, 8039, 7345, 6653), first=(512, 8039, 7331, 6659),
                                 recent_only=(301, 7933, 7231, 6076), recent=(451, 7939, 7220, 6150)))
        independent = runs["stripe", "independent", 1]
        self.assertEqual((independent["raid_hits"], independent["self_hits"], independent["no_io"]),
                         (8192, 8039, 153))
        self.assertEqual(runs["recent", "independent", 1]["tier_hits"], 104)
        written = runs["stripe", "written", 1]
        self.assertEqual((written["hint_members"], written["member_reads"], written["no_io"]),
                         (511, 512, 7680))

    def test_retained_hints(self):
        before = self.load("SHORA_HINT_CSV", "s6-hint-read.csv")
        after = self.load("SHORA_RETAINED_CSV", "s6-hint-retained.csv")
        self.check_io(after, dict(stripe=(512, 7992, 4117, 6636), first=(512, 7992, 4117, 6642),
                                  recent_only=(301, 7881, 3999, 6035), recent=(451, 7887, 4003, 6109)))
        for key, row in before.items():
            # A filter collision in an earlier pass also affects the next two passes.
            if key[0] == "recent_only" and any(r["probe_misses"] for table in (before, after)
                                               for k, r in table.items() if k[:2] == key[:2]):
                continue
            with self.subTest(key=key):
                for field in ("ram_hits", "eligible", "tier_hits", "fs_bytes", "fill_records"):
                    self.assertEqual(row[field], after[key][field], field)
                self.assertLessEqual(after[key]["member_reads"], row["member_reads"])


if __name__ == "__main__":
    unittest.main()
