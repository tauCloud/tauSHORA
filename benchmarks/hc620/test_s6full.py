"""Exercise the file workload and the full-geometry report without block devices."""

from copy import deepcopy
import csv
import importlib.util
import io
import os
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import s6archive as archive
import s6full as full
import s6full_report as report
from s6candidate_report import PROFILE
from s6dispatch_report import FIELDS


class Workload(unittest.TestCase):
    def test_geometry(self):
        self.assertEqual(report.TARGET, 26331697905664)
        self.assertLess((report.TARGET - full.CHUNK) * 20, full.CAPACITY * 19)
        self.assertGreaterEqual(report.TARGET * 20, full.CAPACITY * 19)
        for capacity in (True, 0, 19 * full.CHUNK, 160.0 * full.MIB):
            with self.assertRaises(ValueError):
                full.target_bytes(capacity)
        self.assertEqual(full._summary(list(range(1, 100)) + [10**9], 1, 2 * 10**9)["p99_ns"], 99)

    def test_file(self):
        # Scale the MiB marker spacing. The mounted integration uses full 8 MiB groups.
        with tempfile.TemporaryFile() as f, patch.multiple(full, MIB=16384, CHUNK=131072):
            fd, group = f.fileno(), full.CHUNK
            phases = []
            record = lambda phase, row: phases.append((phase, row["calls"]))
            size = full.fill(fd, 20 * group, record, interval=4 * group)
            self.assertEqual(size, 19 * group)
            self.assertEqual(phases, [("fill", 4)] * 4 + [("fill", 3)])
            self.assertEqual(os.pread(fd, 8, 7 * group), (7 * group).to_bytes(8, "little"))
            settings = dict(span=group, turns=17, batches=4, pages=16)
            full.churn(fd, size, record, **settings)
            self.assertEqual(phases[5:], [("overwrite", 1)] * 17 + [("random", 16)] * 4)
            cold = full.verify(fd, size, samples=19, **settings)
            self.assertEqual(cold["checked_bytes"], size)
            self.assertTrue(0 < cold["modified_pages"] <= group // full.PAGE)
            self.assertEqual(cold, full.verify(fd, size, samples=19, **settings))
            for offset in (0, group * 7 + 3, size - 1):
                byte = os.pread(fd, 1, offset)
                os.pwrite(fd, bytes([byte[0] ^ 0xff]), offset)
                with self.assertRaisesRegex(ValueError, "incorrect cold data"):
                    full.verify(fd, size, samples=19, **settings)
                os.pwrite(fd, byte, offset)
            with self.assertRaises(ValueError):
                full.fill(fd, 20 * group, record)
            with self.assertRaises(ValueError):
                full.churn(fd, size, record, span=3 * group)
            with self.assertRaises(ValueError):
                full.verify(fd, size, samples=20, **settings)

    def test_guards(self):
        with tempfile.TemporaryDirectory() as tmp, self.assertRaises(ValueError):
            with full.payload(Path(tmp), True):
                self.fail("ordinary directory accepted as a mount")
        # The mount can vanish right after a successful path check.
        with tempfile.TemporaryDirectory() as tmp, patch.object(Path, "is_mount", return_value=True):
            with self.assertRaisesRegex(ValueError, "dedicated mount"):
                with full.payload(Path(tmp).resolve(), True):
                    self.fail("created a payload below the mount")
            self.assertEqual(os.listdir(tmp), [])
        with self.assertRaises(ValueError):
            full.write_range(-1, None, 1, 20, 0)
        with patch.object(os, "pwrite", return_value=1), self.assertRaisesRegex(ValueError, "short group write"):
            full.write_range(-1, bytearray(full.CHUNK), 0, full.CHUNK, 0)

    def test_payload_stays_on_pinned_mount(self):
        # Replace the directory as soon as it is open. The payload must
        # follow the descriptor, never the path.
        with tempfile.TemporaryDirectory() as tmp:
            point, moved = (Path(tmp).resolve() / name for name in ("mnt", "moved"))
            point.mkdir()
            real_open, real_stat = os.open, os.stat

            def swap(path, *args, **kwargs):
                fd = real_open(path, *args, **kwargs)
                if path == point:
                    point.rename(moved)
                    point.mkdir()
                return fd

            def other_device(path, *args, **kwargs):
                return SimpleNamespace(st_dev=-1) if path == point.parent else real_stat(path, *args, **kwargs)

            with (patch.object(os, "open", swap), patch.object(os, "stat", other_device),
                  patch.object(os, "O_DIRECT", 0), full.payload(point, True) as fd):
                self.assertEqual(os.fstat(fd).st_ino, real_stat(moved / "full-v9").st_ino)
            self.assertEqual(os.listdir(point), [])


class MountedTiming(unittest.TestCase):
    def test_worst_call_can_be_all_waiting(self):
        root = Path(__file__).resolve().parents[2]
        spec = importlib.util.spec_from_file_location("shorafs_full", root / "tests/integration/shorafs-full.py")
        mounted = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mounted)
        # The slowest write of the recorded overwrite window waited 1.07 s
        # for the guard and entered no timed phase.
        rows = archive.records(root / "docs/evidence/s6-full-v9/intervals.jsonl.gz")
        stats = next(row["stats"] for row in rows if row["phase"] == "churn")
        self.assertEqual(sum(v for k, v in stats.items() if k.startswith("request_write_worst_path_")), 0)
        mounted.check_paths(stats)
        for key, value in (("request_write_worst_path_read_ns", stats["request_write_worst_hold_ns"] + 1),
                           ("request_sync_path_durable_ns", 0), ("request_write_path_submit_ns", 0)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                mounted.check_paths(stats | {key: value})
        idle = stats | {k: 0 for k in stats if k.startswith("request_write_path_")}
        with self.assertRaisesRegex(ValueError, "missing path timing"):
            mounted.check_paths(idle)


def counters(entered, read=0, write=0, sync=0):
    stats = {}
    for op, count in (("read", read), ("write", write), ("sync", sync)):
        values = dict.fromkeys(FIELDS, 0)
        values.update({p + k: 0 for p in ("", "worst_") for k in PROFILE})
        if count:
            values.update(count=count, hold_ns=count, hold_max_ns=1, worst_hold_ns=1,
                          total_max_ns=1, worst_entered_ns=entered)
        stats.update({f"request_{op}_{k}": v for k, v in values.items()})
    return stats


def example():
    rows = []
    calls = syncs = all_calls = all_syncs = live = index = 0
    first = 1000 * report.SECOND
    for row in report.plan():
        phase = row["phase"]
        if "calls" in row:
            if phase == "fill":
                live = row["end"]
            space = dict.fromkeys(report.SPACE, 0)
            space.update(capacity=16 * full.MIB, reserve=2 * full.GIB, live=live, written=live, volume=full.CAPACITY)
            row.update(space=space, elapsed_ns=report.SECOND, sync_ns=10000, max_ns=500, p99_ns=200, seconds=0,
                       sectors=[all_syncs] * 5, rss_kib=1000, since_ns=all_syncs * report.SECOND)
            n = row["calls"] if phase == "random" else 8 * row["calls"]
            calls += n
            all_calls += n
            syncs += 1
            all_syncs += 1
        elif phase in ("window", "churn"):
            index += 1
            start = index * first
            row["stats"] = dict(window=index, started_ns=start, sampled_ns=start + syncs * report.SECOND,
                                in_flight=0, crossed=0, **counters(start, write=calls, sync=syncs))
            calls = syncs = 0
        elif phase in ("unmount", "verify"):
            stats = dict.fromkeys(report.MOUNT, 0)
            inputs = [{k: dict.fromkeys(report.member.COUNTERS, 0) for k in report.member.OPS} for _ in range(4)]
            stats.update(workers=4, member_io=dict(begin_ns=1, end_ns=2, inputs=inputs))
            if phase == "unmount":
                for disk in inputs:
                    disk["data_write"].update(calls=report.TARGET // full.CHUNK, bytes=report.TARGET // 2)
                stats.update(counters(first, write=all_calls, sync=all_syncs))
                stats.update(fair_requests=1, request_queue_peak=1, align_append_window=1, defer_band_close=1,
                             append_window_bytes=full.CHUNK, pipelined=4096, stage_tree_cache=1,
                             gc_audit_nodes=8192, gc_audit_yields=0, gc_audit_resumes=0,
                             gc_audit_invalidations=0, gc_audit_us=1, checkpoints=1, checkpoint_max_ns=100,
                             append_calls=report.TARGET // full.MIB, append_batches=report.TARGET // full.CHUNK,
                             append_bytes=report.TARGET, overwrite_bytes=32 * full.GIB,
                             overwrite_calls=32768, overwrite_batches=4096, relocated=0,
                             capacity=512 * full.MIB, stripe_capacity=512 * full.MIB,
                             bypass=report.TARGET + 32 * full.GIB, bypass_overwrites=32 * full.GIB,
                             staged=2 * full.GIB, drained=2 * full.GIB, slot_writes=524288,
                             stripe_bypass_bytes=report.TARGET + 34 * full.GIB)
            else:
                inputs[0]["data_read"].update(calls=1, bytes=report.COLD["checked_bytes"])
                stats.update(counters(first, read=report.COLD["checked_bytes"] // full.MIB))
            row["stats"] = stats
        rows.append(row)
    return rows


class Capture(unittest.TestCase):
    def test_reply_timing_in_guest(self):
        evidence = Path(__file__).resolve().parents[2] / "docs/evidence/s6-full-v9-replies.jsonl.gz"
        normal, delayed = report.archive.records(evidence)
        proof = report.reference(size=304 * full.MIB, span=full.CHUNK, turns=2, batches=2, pages=64, samples=38)
        for row, delay in ((normal, 0), (delayed, 75)):
            self.assertEqual((row["layout"], row["crash"], row["post_reply_ms"]), ("raid10", False, delay))
            self.assertEqual(row["proof"], proof)
            calls, stats = row["intervals"], row["stats"]
            self.assertEqual([r["phase"] for r in calls], ["fill"] * 5 + ["overwrite"] * 2 + ["random"] * 2)
            self.assertEqual([r["calls"] for r in calls], [8, 8, 8, 8, 6, 1, 1, 64, 64])
            for item in calls:
                unit = full.PAGE if item["phase"] == "random" else full.CHUNK
                self.assertEqual(item["bytes"], unit * item["calls"])
            report.path_window(stats, 1, 0, calls)
            window, = report.profiles([*calls, dict(phase="churn", stats=stats)])
            self.assertEqual((window["write_count"], window["sync_count"]), (448, 9))
            self.assertEqual(window["sync_callback_delta_ns"] > 0, bool(delay))

    def test_full_readback_in_guests(self):
        evidence = Path(__file__).resolve().parents[2] / "docs/evidence/s6-full-v9-rehearsal.csv"
        with evidence.open() as stream:
            layouts = [("raid0", 640), ("raid10", 320), ("raid5", 480), ("raid6", 320)]
            rows = csv.DictReader(stream, strict=True)
            for layout, volume in layouts:
                size = volume * 19 // 20 * full.MIB
                expected = report.reference(size=size, span=full.CHUNK, turns=2, batches=2, pages=64,
                                            samples=size // full.CHUNK)
                for termination in ("clean unmount", "SIGKILL"):
                    self.assertEqual(next(rows), dict(layout=layout, volume_MiB=str(volume), termination=termination,
                                                      **{k: str(v) for k, v in expected.items()}))
            self.assertIsNone(next(rows, None))

    def test_published_prefix(self):
        directory = Path(__file__).resolve().parents[2] / "docs/evidence/s6-full-v9"
        records = list(report.archive.records(directory / "intervals.jsonl.gz"))
        calls, complete = report.audit(records, partial=True)
        self.assertFalse(complete)
        self.assertEqual(len(calls), 927)
        self.assertEqual([sum(r["phase"] == phase for r in calls) for phase in ("fill", "overwrite", "random")],
                         [767, 32, 128])
        self.assertEqual(sum(r["bytes"] for r in calls), report.TARGET + 34 * full.GIB)
        self.assertEqual(calls[-1]["live"], report.TARGET)
        self.assertEqual(sum(r["seconds"] for r in calls[:767]), 251)
        self.assertEqual([(r["phase"], r["number"], r["seconds"]) for r in calls[767:] if r["seconds"]],
                         [("random", 4, 1)])
        self.assertEqual(calls[766]["bytes"], 1447 * full.CHUNK)
        self.assertEqual([row["rss_kib"] for row in calls[118:120]], [1292944, 1291900])
        windows = list(report.profiles(records))
        self.assertEqual(len(windows), 98)
        self.assertEqual(sum(w["bytes"] for w in windows[:97]), report.TARGET)
        self.assertEqual(sum(w["write_total_1s"] for w in windows[:97]), 241)
        self.assertEqual(windows[-1]["bytes"], 34 * full.GIB)
        self.assertEqual(windows[-1]["write_total_1s"], 1)
        self.assertEqual(windows[-1]["write_worst_lock_ns"], 1069036258)
        self.assertEqual(windows[42]["sync_callback_delta_ns"], 150021)
        self.assertEqual(sum(w["fdatasync_ns"] for w in windows), sum(r["sync_ns"] for r in calls))
        for row in windows:
            for op in ("write", "sync"):
                self.assertEqual(row[f"{op}_worst_wait_ns"],
                                 sum(row[f"{op}_worst_{k}_ns"] for k in ("queue", "lock", "enroll")))
        bands = list(report.summary(calls, occupancy=True))
        self.assertEqual([r["start_percent"] for r in bands], list(range(0, 95, 5)))
        self.assertEqual((bands[-1]["from_bytes"], bands[-1]["to_bytes"]), (23264 * full.GIB, report.TARGET))
        self.assertEqual((bands[-1]["intervals"], bands[-1]["write_1s"]), (40, 10))
        with self.assertRaises(RuntimeError):
            report.audit(records)
        for filename, rows in (("intervals.csv", calls), ("windows.csv", windows),
                               ("summary.csv", list(report.summary(calls))),
                               ("occupancy.csv", bands)):
            buf = io.StringIO()
            writer = csv.DictWriter(buf, rows[0].keys(), lineterminator="\n")
            writer.writeheader()
            writer.writerows(rows)
            self.assertEqual(buf.getvalue(), (directory / filename).read_text())

    def test_recorded_stripes(self):
        evidence = Path(__file__).resolve().parents[2] / "docs/evidence/s6-full-v9/intervals.jsonl.gz"
        stats, = (r["stats"] for r in report.archive.records(evidence) if r["phase"] == "unmount")
        self.assertEqual((stats["pipelined"], stats["replaced"]), (4096, 1833 * full.PAGE))
        # Each complete 128 KiB stripe has one 64 KiB unit on each of the
        # four members. Unsealed tails do not enter the data-write totals.
        native = report.TARGET + 34 * full.GIB - stats["replaced"]
        self.assertEqual(native, stats["stripe_staged_bytes"] + stats["stripe_bypass_bytes"])
        unit = 64 * 1024
        stripes, tail = divmod(native, 2 * unit)
        self.assertEqual((stripes, tail), (201173382, 92 * 1024))
        writes = [d["data_write"]["bytes"] + d["data_fua"]["bytes"] for d in stats["member_io"]["inputs"]]
        self.assertEqual(writes, [stripes * unit] * 4)


class FullReport(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = example()

    def test_plan(self):
        rows, complete = report.audit(self.source)
        self.assertTrue(complete)
        self.assertEqual([sum(r["phase"] == p for r in rows) for p in ("fill", "overwrite", "random")],
                         [767, 32, 128])
        self.assertEqual(sum(r["bytes"] for r in rows), report.TARGET + 34 * full.GIB)
        self.assertEqual(sum(r["calls"] for r in rows[:767]), 3138983)
        self.assertEqual(sum(r["phase"] == "window" for r in self.source), 97)
        profiles = list(report.profiles(self.source))
        self.assertEqual(len(profiles), 98)
        self.assertEqual(sum(p["bytes"] for p in profiles[:-1]), report.TARGET)
        self.assertEqual(profiles[-1]["bytes"], 34 * full.GIB)
        self.assertEqual(profiles[1]["write_count"], 256 * 1024)
        self.assertFalse(report.audit(self.source[:3], partial=True)[1])
        with self.assertRaises(RuntimeError):
            report.audit(self.source[:-1])
        with self.assertRaises(RuntimeError):
            report.audit([], partial=True)

    def test_phase_totals(self):
        rows, _ = report.audit(self.source)
        for i, row in enumerate(rows, 1):
            row["sync_ns"] = i
        fill, rotate, random = report.summary(rows)
        self.assertEqual(fill["bytes"], report.TARGET)
        self.assertEqual(fill["MiB_s"], round(report.TARGET / (767 * full.MIB), 6))
        self.assertEqual(fill["traffic_input_bytes"], report.TARGET - full.INTERVAL)
        self.assertEqual(fill["hdd_write_bytes"], 766 * 4 * 512)
        self.assertEqual(rotate["traffic_input_bytes"], 32 * full.GIB)
        self.assertEqual(rotate["hdd_write_bytes"], 32 * 4 * 512)
        self.assertEqual(random["optane_write_bytes"], 128 * 512)
        self.assertEqual(random["iops"], 4096)
        self.assertEqual((random["sync_p50_ns"], random["sync_p99_ns"], random["sync_max_ns"]), (863, 926, 927))
        first, = report.summary(rows[:1])
        self.assertEqual(first["traffic_input_bytes"], 0)

    def test_fill_occupancy(self):
        rows, _ = report.audit(self.source)
        # A lower reading at the first interval of the second group
        # still counts as a change relative to the preceding observation.
        rows[40]["rss_kib"] = 2000
        fill = next(report.summary(rows))
        bands = list(report.summary(rows, occupancy=True))
        self.assertEqual([r["start_percent"] for r in bands], list(range(0, 95, 5)))
        for field in ("intervals", "calls", "bytes", "elapsed_ns", "traffic_input_bytes",
                      "hdd_write_bytes", "optane_write_bytes", "write_1s", "sync_1s", "rss_decreases"):
            self.assertEqual(sum(r[field] for r in bands), fill[field])
        end = 0
        for row in bands:
            threshold = row["start_percent"] * full.CAPACITY // 100
            self.assertEqual(row["from_bytes"], end)
            self.assertTrue(threshold <= end < threshold + full.INTERVAL)
            end += row["bytes"]
            self.assertEqual(row["to_bytes"], end)
        self.assertEqual(end, report.TARGET)
        first, next_band = report.summary(rows[:42], occupancy=True)
        self.assertEqual(first, bands[0])
        self.assertEqual(next_band["intervals"], 1)
        self.assertEqual(next_band["traffic_input_bytes"], full.INTERVAL)
        self.assertEqual(next_band["hdd_write_bytes"], 4 * 512)
        self.assertEqual((next_band["rss_hwm_kib"], next_band["rss_last_kib"], next_band["rss_decreases"]),
                         (2000, 1000, 1))

    def test_reclamation_across_boundaries(self):
        rows, _ = report.audit(self.source)
        # Pre-existing cleanup at sync 1. Later resets fall exactly at the
        # first sync in a new occupancy range or workload phase.
        for i, row in enumerate(rows):
            resets = (i >= 41) + (i >= 767) + (i >= 799)
            row.update(resets=36 + resets, relocated=resets * 128 * full.MIB,
                       reclaimed=(36 * 512 + resets * 384) * full.MIB)
        rows[767]["written"] += 512 * full.MIB
        rows[798]["written"] += 32 * full.MIB
        phases = list(report.summary(rows))
        bands = list(report.summary(rows, occupancy=True))
        for field, delta in (("zone_resets", 1), ("relocated_bytes", 128 * full.MIB),
                             ("reclaimed_bytes", 384 * full.MIB)):
            self.assertEqual([r[field] for r in phases], [delta] * 3)
            self.assertEqual([r[field] for r in bands[:2]], [0, delta])
            self.assertEqual(sum(r[field] for r in bands), phases[0][field])
        self.assertEqual(phases[1]["max_nonlive_bytes"], 512 * full.MIB)
        self.assertEqual(phases[1]["last_nonlive_bytes"], 32 * full.MIB)
        self.assertEqual(phases[2]["max_nonlive_bytes"], 0)

    def test_memory_observation_and_counter_regressions(self):
        rows = deepcopy(self.source[:5])
        rows[2]["rss_kib"] = 1292944
        rows[3]["rss_kib"] = rows[4]["rss_kib"] = 1291900
        calls, _ = report.audit(rows, partial=True)
        self.assertEqual(calls[-1]["rss_kib"], 1291900)
        phase, = report.summary(calls)
        self.assertEqual((phase["rss_hwm_kib"], phase["rss_last_kib"], phase["rss_decreases"]),
                         (1292944, 1291900, 1))
        for bad in (0, -1, True):
            broken = deepcopy(rows)
            broken[3]["rss_kib"] = bad
            with self.subTest(rss=bad), self.assertRaises(RuntimeError):
                report.audit(broken, partial=True)
        for key in ("resets", "relocated", "reclaimed", "hits", "misses", "promotions"):
            broken = deepcopy(rows)
            broken[2]["space"][key] = 1
            with self.subTest(counter=key), self.assertRaises(RuntimeError):
                report.audit(broken, partial=True)
        rows[3]["since_ns"] = rows[2]["since_ns"]
        with self.assertRaises(RuntimeError):
            report.audit(rows, partial=True)

    def test_interval(self):
        for key, value in (("end", 1), ("calls", True), ("start", full.CHUNK), ("generation", False),
                           ("host", "unexpected"), ("seconds", 1), ("max_ns", 5), ("sync_ns", report.SECOND),
                           ("elapsed_ns", 18499), ("rss_kib", -1), ("sectors", [9] * 5)):
            rows = deepcopy(self.source[:2])
            rows[0][key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                report.audit(rows, partial=True)
        for key in ("written", "live", "volume", "reserve"):
            rows = deepcopy(self.source[:2])
            rows[0]["space"][key] -= 1
            with self.assertRaises(RuntimeError):
                report.audit(rows, partial=True)
        rows = deepcopy(self.source[:5])
        rows[4]["sectors"][2] = 0
        with self.assertRaises(RuntimeError):
            report.audit(rows, partial=True)

    def test_profile(self):
        for k in ("window", "started_ns", "in_flight", "crossed", "request_write_count", "request_sync_count",
                  "request_write_path_publish_ns", "request_sync_worst_hold_ns"):
            rows = deepcopy(self.source[:2])
            rows[1]["stats"][k] += 32769 if k == "request_write_path_publish_ns" else 1
            with self.subTest(k=k), self.assertRaises(RuntimeError):
                report.audit(rows, partial=True)

    def test_sync_reply_and_callback_end(self):
        rows = deepcopy(self.source[:2])
        sync = rows[0]["sync_ns"]
        stats = rows[1]["stats"]

        def service(hold, path):
            for key in ("hold_ns", "hold_max_ns", "worst_hold_ns", "total_max_ns"):
                stats["request_sync_" + key] = hold
            for key in ("path_durable_ns", "worst_path_durable_ns"):
                stats["request_sync_" + key] = path

        # A worker may return from sending the reply after fdatasync has
        # returned. Keep that excess in the output, including its sign.
        service(sync + 150021, sync - 1)
        report.audit(rows, partial=True)
        window, = report.profiles(rows)
        self.assertEqual((window["fdatasync_ns"], window["sync_callback_delta_ns"]), (sync, 150021))
        service(sync - 1, sync - 1)
        report.audit(rows, partial=True)
        self.assertEqual(next(report.profiles(rows))["sync_callback_delta_ns"], -1)

        # The worker cannot perform the durable operation after sending
        # success, nor can two successful callbacks hold the same guard.
        service(sync + 150021, sync + 1)
        with self.assertRaisesRegex(RuntimeError, "pre-reply"):
            report.audit(rows, partial=True)
        service(report.SECOND - 1, sync - 1)
        with self.assertRaisesRegex(RuntimeError, "window capacity"):
            report.audit(rows, partial=True)

    def test_write_path_must_fit_one_application_write(self):
        rows = deepcopy(self.source[:2])
        stats = rows[1]["stats"]
        peak = rows[0]["max_ns"] + 1
        stats["request_write_hold_ns"] += peak - 1
        for key in ("hold_max_ns", "worst_hold_ns", "total_max_ns", "path_submit_ns", "worst_path_submit_ns"):
            stats["request_write_" + key] = peak
        with self.assertRaisesRegex(RuntimeError, "pre-reply"):
            report.audit(rows, partial=True)

    def test_pipeline_and_stage_counters(self):
        stats = next(r["stats"] for r in self.source if r["phase"] == "unmount")
        # Enabled pipelining does not imply an outstanding predecessor at
        # the moment a write is admitted. Count events, including zero.
        for n in (0, 1, 2, 4096):
            report.mount(dict(stats, pipelined=n), True)
        pages = (report.TARGET + 34 * full.GIB) // full.PAGE
        for n in (True, -1, pages + 1):
            with self.assertRaises(RuntimeError):
                report.mount(dict(stats, pipelined=n), True)
        # Two overwritten slots never drain. One relocated page reaches
        # the array independently. Account for a partially staged stripe.
        staged = dict(stats, replaced=2 * full.PAGE, drained=stats["drained"] - 2 * full.PAGE,
                      relocated=full.PAGE, stripe_staged_bytes=full.PAGE,
                      stripe_bypass_bytes=stats["stripe_bypass_bytes"] - 2 * full.PAGE,
                      stripe_stage_peak_bytes=full.PAGE, stripe_stage_writes=1)
        report.mount(staged, True)
        for field in ("bypass", "bypass_overwrites", "slot_writes", "append_calls", "append_bytes", "overwrite_calls",
                      "overwrite_bytes", "drained", "replaced", "relocated", "stripe_staged_bytes", "stripe_bypass_bytes"):
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                report.mount(dict(staged, **{field: staged[field] + 1}), True)
        cold = next(r["stats"] for r in self.source if r["phase"] == "verify")
        for field in ("slot_writes", "pipelined", "stripe_stage_writes", "tier_hits"):
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                report.mount(dict(cold, **{field: 1}), False)

    def test_recovery(self):
        for phase, key in (("overwrite", "generation"), ("random", "batch"), ("churn", "request_write_count"),
                           ("unmount", "drained"), ("unmount", "request_write_count"), ("verify", "capacity"),
                           ("unmount", "gc_audit_nodes"), ("unmount", "gc_audit_resumes"),
                           ("cold", "checked_bytes"), ("cold", "sample_sha256"), ("complete", "new_errors"),
                           ("complete", "exit")):
            rows = deepcopy(self.source)
            row = next(t for t in rows if t["phase"] == phase)
            data = row.get("stats", row)
            data[key] = data[key] + ("0" if key == "sample_sha256" else 1)
            with self.subTest(phase=phase, key=key), self.assertRaises(RuntimeError):
                report.audit(rows)
