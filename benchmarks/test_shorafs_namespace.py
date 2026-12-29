"""Replay the namespace benchmark's size and accounting invariants."""

import csv
from pathlib import Path
import unittest
import zipfile

ROOT = Path(__file__).resolve().parent / "results"
COUNTS = (1024, 8192, 32768, 65536)


def name_bytes(shape, count):
    if shape == "long":
        return 7 + 255 * count
    if shape == "nested":
        names = sum(len(f"f{i}") for i in range(32))
        return 7 + sum(len(f"branch-{k}") + 7 * len("dir") + names for k in range(count // 32))
    return 7 + sum(len(f"f{i}") for i in range(count))


class Namespace(unittest.TestCase):
    def test_overlap_windows(self):
        for suffix in ("-base", ""):
            with (ROOT / f"s4-overlap-windows{suffix}.csv").open() as stream:
                rows = csv.DictReader(stream, strict=True)
                for shuffled in (0, 1):
                    for access in ("mount", "check", "bounded"):
                        row = next(rows)
                        self.assertEqual(row.pop("access"), access)
                        n = 96 * 8
                        passes = 96 if suffix else 1 + shuffled
                        # The 512-slot cache retains 256 of these mappings
                        # across each subsequent walk of the same 768 slots.
                        self.assertEqual({k: int(v) for k, v in row.items()}, dict(
                            windows=96, shuffled=shuffled, extents=n, nodes=passes * n,
                            slot_loads=n + 512 * (passes - 1), slot_hits=256 * (passes - 1),
                            payload_bytes=0 if access == "mount" else 4096 * n,
                            bitmap_bytes=8 << 20, verified_bytes=(2 * n - 1) * 4096))
                self.assertIsNone(next(rows, None))

    def test_bounded_directories(self):
        expected = [(n, c) for n in (1, 8, 512) for c in (66, 14, 1)]
        visits = set()
        with (ROOT / "s4-bounded-directories.csv").open() as stream:
            for row, (handles, consume) in zip(csv.DictReader(stream, strict=True), expected, strict=True):
                r = {k: int(v) for k, v in row.items()}
                self.assertEqual((r["handles"], r["consume"]), (handles, consume))
                self.assertEqual((r["inodes"], r["entries"]), (65537, 65539))
                # First page includes . and .., then 1,023 full pages,
                # one final child and the empty end-of-directory reply.
                calls = (66 + consume - 1) // consume + 1023 * ((64 + consume - 1) // consume) + 2
                self.assertEqual(r["calls"], calls)
                self.assertLessEqual(0, r["position_bytes"])
                self.assertLessEqual(r["position_bytes"], r["first_bytes"])
                self.assertLess(r["first_bytes"], 256 << 10)
                self.assertLess(r["close_bytes"], r["first_bytes"])
                self.assertGreater(min(r["index_reads"], r["index_hits"], r["elapsed_us"]), 0)
                visits.add((r["index_reads"], r["index_hits"]))
        self.assertEqual(len(visits), 1)

    def test_bounded_reader(self):
        shapes = [("baseline", 0), *((kind, n) for n in (1024, 8192, 65536)
                                     for kind in ("short", "long", "nested"))]
        schedule = [(kind, n, access) for kind, n in shapes for access in ("check", "bounded")]
        for capture in ("s4-bounded.csv", "s4-bounded-clang.csv"):
            with (ROOT / capture).open() as stream:
                for row, key in zip(csv.DictReader(stream, strict=True), schedule, strict=True):
                    shape, count, mode = key
                    with self.subTest(capture=capture, key=key):
                        self.assertEqual((row.pop("shape"), int(row.pop("empty_files")), row.pop("access")), key)
                        r = {k: int(v) for k, v in row.items()}
                        self.assertGreaterEqual(min(r.values()), 0)
                        folders = count // 4 if shape == "nested" else 0
                        entries = count + folders + 1
                        self.assertEqual((r["nonroot_dirs"], r["nonroot_inodes"]), (folders, entries))
                        self.assertEqual(r["name_bytes"], name_bytes(shape, count))
                        self.assertEqual(r["slots"], 3 + 2 * folders + count * (7 if shape == "long" else 2))
                        self.assertEqual((r["mount_events"], r["cached_before"], r["cached_after"]),
                                         (0, min(64, r["used_pages"]), min(64, r["used_pages"])))
                        self.assertEqual(r["mounted_heap"] - r["before_heap"], r["mount_heap_delta_bytes"])
                        for phase in ("media", "assembled", "before", "mounted", "verified"):
                            self.assertGreaterEqual(r[phase + "_peak_kib"], r[phase + "_rss_kib"])
                        if mode == "check":
                            self.assertEqual((r["stride"], r["anchors"], r["name_passes"]), (0, 0, 0))
                        else:
                            stride = 1
                            while entries > 4096 * stride:
                                stride *= 2
                            self.assertEqual(r["stride"], stride)
                            self.assertEqual(r["anchors"], (entries + stride - 1) // stride)
                            self.assertEqual(r["name_passes"], (entries + 8191) // 8192)
                            # Retained glibc heap in the two captured series, excluding temporary bitmaps.
                            self.assertLess(r["mount_heap_delta_bytes"], 1 << 20)

    def verify(self, path):
        schedule = [("baseline", 0), *((kind, size) for size in COUNTS for kind in ("short", "long", "nested"))]
        result = {}
        with path.open() as src:
            for row in csv.DictReader(src, strict=True):
                shape, mode = row.pop("shape"), row.pop("access")
                data = {k: int(v) for k, v in row.items()}
                count = data["empty_files"]
                key = shape, count, mode
                self.assertNotIn(key, result)
                folders = count // 4 if shape == "nested" else 0
                self.assertEqual(data["nonroot_dirs"], folders)
                self.assertEqual(data["nonroot_inodes"], folders + count + 1)
                self.assertEqual(data["name_bytes"], name_bytes(shape, count))
                self.assertEqual(data["slots"], 3 + 2 * folders + count * (7 if shape == "long" else 2))
                self.assertEqual(data["payload_verified_bytes"], 4096 if mode == "ro" else 0)
                self.assertEqual(data["overlap_bytes"], 1024)
                for when in ("before", "after"):
                    self.assertEqual(data["cached_" + when], min(64, data["used_pages"]))
                for stage in ("media", "assembled", "before", "mounted", "verified"):
                    self.assertGreater(data[stage + "_rss_kib"], 0)
                    self.assertGreaterEqual(data[stage + "_peak_kib"], data[stage + "_rss_kib"])
                self.assertEqual(data["mounted_heap"] - data["before_heap"], data["mount_heap_delta_bytes"])
                self.assertGreater(data["mount_heap_delta_bytes"], 0)
                self.assertGreater(data["mount_us"], 0)
                result[key] = data
        self.assertEqual(list(result), [(s, n, m) for s, n in schedule for m in ("ro", "rw")])
        return result

    def test_loader_pair(self):
        base, tight = (self.verify(ROOT / f"s4-namespace-{variant}.csv") for variant in ("base", "tight"))
        for key in base:
            self.assertEqual(base[key]["used_pages"], tight[key]["used_pages"])
            if key[0] == "long":
                self.assertLess(tight[key]["mount_heap_delta_bytes"], base[key]["mount_heap_delta_bytes"])

    def test_single_name_per_inode(self):
        tight, shared = (self.verify(ROOT / f"s4-namespace-{variant}.csv") for variant in ("tight", "shared"))
        for key in shared:
            self.assertEqual(tight[key]["used_pages"], shared[key]["used_pages"])
            if key[1]:
                self.assertLess(shared[key]["mount_heap_delta_bytes"], tight[key]["mount_heap_delta_bytes"])

    def test_inline_slot_addresses(self):
        shared, slots = (self.verify(ROOT / f"s4-namespace-{variant}.csv") for variant in ("shared", "slots"))
        for key in slots:
            self.assertEqual(shared[key]["used_pages"], slots[key]["used_pages"])
            if key[1]:
                self.assertLess(slots[key]["mount_heap_delta_bytes"], shared[key]["mount_heap_delta_bytes"])

    def test_paginated_directories(self):
        phases = (("open", 1), ("open", 8), ("open", 16), ("scan", 16),
                  ("replace", 16), ("rescan", 16), ("close", 0))
        with (ROOT / "s4-directory-cursors.csv").open(newline="") as src:
            table = csv.reader(src, strict=True)
            self.assertEqual(next(table), "layout empty_files policy phase open_handles baseline_heap_bytes "
                             "heap_delta_bytes elapsed_us".split())
            for count in (1024, 8192, 65536):
                for names in ("short", "long"):
                    cost = {}
                    for mode in ("eager", "cursor"):
                        baseline = None
                        for phase, handles in phases:
                            layout, size, policy, label, opened, heap, delta, elapsed = next(table)
                            self.assertEqual((layout, int(size), policy, label, int(opened)),
                                             (names, count, mode, phase, handles))
                            self.assertGreater(int(heap), 0)
                            self.assertGreaterEqual(int(elapsed), 0)
                            self.assertGreater(int(delta), 0)
                            baseline = baseline or int(heap)
                            self.assertEqual(int(heap), baseline)
                            cost[mode, phase, handles] = int(delta)
                        self.assertGreater(cost[mode, "rescan", 16], cost[mode, "close", 0])
                    # A measured property of the archive, not a limit on any allocator.
                    self.assertLess(cost["cursor", "open", 16], cost["eager", "open", 1])
            self.assertEqual(list(table), [])

    def test_packed_name_pages(self):
        base, pages, combined = (self.verify(ROOT / f"s4-name-pages-{stage}.csv")
                                 for stage in ("base", "names", "memory"))
        for key in base:
            with self.subTest(key=key):
                rows = (base[key], pages[key], combined[key])
                self.assertEqual(len({r["used_pages"] for r in rows}), 1)
                old, packed, lazy = (r["mount_heap_delta_bytes"] for r in rows)
                if key[1]:
                    self.assertLess(lazy, packed)
                    self.assertLess(packed, old)
                else:
                    self.assertLessEqual(abs(lazy - old), 1136)

    def test_parent_walk(self):
        control = self.verify(ROOT / "s4-namespace-slots.csv")
        order = ("old", "new", "new", "old", "new", "old", "old", "new")
        with zipfile.ZipFile(ROOT / "s4-namespace-parents.zip") as archive:
            expected = [f"{trial}/{i}-{variant}.csv" for trial in ("paired", "replicate")
                        for i, variant in enumerate(order, 1)]
            self.assertCountEqual(archive.namelist(), expected)
            for name in expected:
                sample = self.verify(zipfile.Path(archive, name))
                for key, row in sample.items():
                    self.assertEqual(row["used_pages"], control[key]["used_pages"])


if __name__ == "__main__":
    unittest.main()
