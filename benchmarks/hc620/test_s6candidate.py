"""Synthetic candidate evidence. No device, guest or fio invocation."""

from copy import deepcopy
import csv
import io
from pathlib import Path
import unittest
from unittest.mock import patch

import s6archive as archive
import s6candidate as driver
import s6candidate_report as report
import s6dispatch_report as prior
from test_s6matrix import fixture


def counters(op, n, fair, hints, rep):
    data = dict.fromkeys(prior.FIELDS, 0)
    if n:
        q = 3 if fair else 0
        hold = 12 + rep
        data.update(count=n, wait_ns=10*n, queue_ns=q*n, lock_ns=(10-q)*n, hold_ns=hold*n,
                    wait_max_ns=10, hold_max_ns=hold, total_max_ns=10 + hold, worst_entered_ns=110,
                    worst_wait_ns=10, worst_queue_ns=q, worst_lock_ns=10-q, worst_hold_ns=hold)
        if hints:
            data.update(hints=n, hint_ns=5*n, hint_max_ns=5, hint_1s=0, worst_hint_ns=5,
                        total_max_ns=15 + hold)
    return {f"request_{op}_{k}": v for k, v in data.items()}


def recent(on):
    snaps = []
    for i in range(4):
        hits = 128 * max(0, i - (1 if on else 2))
        snaps.append(dict(enabled=True, slots=driver.SLOTS, errors=0, corrupt=0, eligible=max(i - 1, 0)*128,
                          writes=128 if (i >= 2 or i and on) else 0, eligible_hits=hits, hits=hits, misses=0))
    return dict(offset_pages=list(driver.PAGES), passes_ns=[[5000] * 128, [4000] * 128],
                snapshots=snaps, write_ns=1234, flush_ns=500, final_ns=250)


def candidate(stack, rep, suite, mode):
    budget = driver.MIB if stack == driver.T1 else 0
    c = dict(stack=stack, rep=rep, suite=suite, mode=mode, options=driver.options(stack, suite, mode),
             kernel="kernel", fio_version="fio-3.39", builds=dict.fromkeys(("shorafs", "shora", "fio"), "c"*64),
             image=("a" if suite == "write" else "b")*64, layout="raid10", volume=driver.VOLUME,
             seed=None if suite == "write" else driver.expected("cold"), after=driver.expected(suite))
    stats = dict(workers=4, read_ahead_bytes=0, dirty=0, failures=0, stripe_stage_errors=0,
                 stripe_stage_used_bytes=0, stripe_stage_corrupt=0, tier_errors=0, tier_corrupt=0,
                 staged=0, drained=0, replaced=0, capacity=budget, stripe_capacity=budget,
                 tier_hits=0, tier_writes=0, tier_misses=0, stripe_staged_bytes=0, append_bytes=0, append_batches=0)
    fair = mode in ("fair", "both")
    parallel = mode in ("parallel", "both")
    if fair:
        stats.update(fair_requests=1, request_queue_peak=4)
    if parallel:
        stats.update(parallel_reads=1)
    if mode in ("defer", "defer4"):
        stats.update(defer_band_close=1)
    if mode == "defer4":
        stats.update(append_window_bytes=4 << 20, append_batches=8, append_bytes=32 << 20)
    if mode == "recent":
        stats.update(tier_recent_writes=1)
    counts = {"write": (0, 32, 1), "cold": (1024, 0, 1), "recent": (256, 128, 2)}
    for op, count in zip(("read", "write", "sync"), counts[suite]):
        stats.update(counters(op, count, fair, parallel and op == "read", rep))
    if suite == "recent":
        test = recent(mode == "recent")
        stats.update(staged=524288, drained=524288, tier_hits=test["snapshots"][-1]["hits"], tier_writes=128)
    else:
        job = driver.fio_job(stack, rep, suite)
        raw = fixture(job)
        if suite == "cold":
            read = raw["jobs"][0]["read"]
            read.update(io_bytes=4 << 20, total_ios=1024, iops=512, bw_bytes=2 << 20)
            read["lat_ns"]["N"] = read["clat_ns"]["N"] = 1024
        test = dict(raw=archive.retain(raw, job), wall_ms=2200, final_ns=None if suite == "write" else 10)
    return dict(c, stats=stats, test=test)


class Candidate(unittest.TestCase):
    def test_guest_guard(self):
        with patch("os.geteuid", return_value=1000), patch.object(driver, "run") as run:
            with self.assertRaisesRegex(RuntimeError, "disposable QEMU"):
                driver.guard()
            run.assert_not_called()

    def test_workloads(self):
        read = driver.fio_job(driver.T1, 1, "cold")
        self.assertNotIn("time_based", read["options"])
        self.assertNotIn("ramp_time", read["options"])
        self.assertEqual((read["options"]["size"], read["options"]["io_size"],
                          read["options"]["randseed"], read["options"]["iodepth"]), ("128M", "4M", "47011", "32"))
        self.assertEqual(len(set(driver.PAGES)), 128)
        self.assertEqual(len({p % driver.SLOTS for p in driver.PAGES}), 128)
        self.assertNotEqual(driver.expected("cold"), driver.expected("recent"))

    def test_seed_leaves_room_for_overwrites(self):
        with patch.object(driver, "run") as run:
            driver.prepare(Path("/bin"), Path("/guest"))
        calls = [item.args for item in run.call_args_list]
        self.assertEqual([c[1] for c in calls], ["native-member-create"] * 4 + [
            "native-array-create", "native-volume-create", "mkfs"])
        self.assertEqual([c[3:6] for c in calls[:4]], [("4", "28", "32")] * 4)
        self.assertEqual(calls[4][4], "25")
        zones = driver.VOLUME["zones"]
        self.assertEqual(int(calls[5][3]), zones)
        self.assertEqual(zones * driver.VOLUME["capacity_blocks"] * 512 - driver.SIZE,
                         64 * driver.MIB)

    def test_matrix_and_rejections(self):
        cases = [candidate(stack, rep, suite, mode)
                 for rep in (1, 2, 3) for suite in driver.MODES for mode in driver.order(rep, suite)
                 for stack in driver.STACKS if stack == driver.T1 or suite != "recent"]
        self.assertEqual(len(cases), 48)
        rows = list(csv.DictReader(io.StringIO(report.render(cases, summary=True))))
        self.assertEqual(len(rows), 34)
        for row in rows:
            self.assertEqual(row["worst_rep"], "3")
            self.assertEqual(int(row["total_max_ns"]), sum(int(row[f"worst_{k}_ns"])
                             for k in ("wait", "hold", "hint")))
        for wrong in (cases[:-1], cases + cases[:1], [cases[0], *cases[:-1]], cases[::-1]):
            with self.assertRaises(RuntimeError):
                report.audit(wrong)
        for field, value in (("image", "9"*64), ("kernel", "mixed"), ("builds", {}), ("layout", "raid5"),
                             ("volume", dict(driver.VOLUME, zones=16)),
                             ("after", "1"*64), ("rep", True), ("options", [])):
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                report.audit([dict(cases[0], **{field: value}), *cases[1:]])
        with self.assertRaises(RuntimeError):
            report.render(cases[:16], reps=[1], summary=True)
        # Each stack alone is consistent. Reject a different T1 seed.
        changed = [dict(c, image="d"*64) if c["stack"] == driver.T1 and c["suite"] != "write" else c
                   for c in cases]
        with self.assertRaisesRegex(RuntimeError, "different initial images"):
            report.audit(changed)
        invalid = candidate(driver.T1, 1, "write", "defer")
        invalid["stats"]["defer_band_close"] = True
        with self.assertRaisesRegex(RuntimeError, "invalid mount counters"):
            list(report.one(invalid))

    def test_worst_hint_and_failure_counters(self):
        c = candidate(driver.T1, 3, "cold", "both")
        read, sync = report.one(c)
        self.assertEqual((read["worst_wait_ns"], read["worst_hold_ns"], read["worst_hint_ns"]), (10, 15, 5))
        self.assertEqual(sync["worst_hint_ns"], 0)
        for key, value in (("worst_hint_ns", 0), ("worst_hold_ns", 14), ("hints", 1025),
                           ("errors", 1), ("reply_errors", 1), ("interrupted", 1), ("count", 1023),
                           ("hint_1s", 1), ("worst_reply", 1), ("worst_errno", 4), ("hint_max_ns", 6_000_000_000)):
            bad = deepcopy(c)
            bad["stats"]["request_read_" + key] = value
            with self.subTest(key=key), self.assertRaises(RuntimeError):
                report.one(bad)
        for field in ("parallel_reads", "request_read_hints", "request_read_worst_hint_ns", "fair_requests"):
            bad = deepcopy(c)
            del bad["stats"][field]
            with self.subTest(key=field), self.assertRaises(RuntimeError):
                report.one(bad)
        c["test"]["raw"]["jobs"][0]["job options"]["randseed"] = "7"
        with self.assertRaises(ValueError):
            report.one(c)

    def test_sequential_controls(self):
        case = candidate(driver.T1, 1, "write", "defer4")
        for field in ("defer_band_close", "append_window_bytes", "append_batches", "append_bytes",
                      "request_sync_count", "request_write_count"):
            bad = deepcopy(case)
            bad["stats"][field] = 0
            with self.subTest(field=field), self.assertRaises(RuntimeError):
                report.one(bad)

    def test_probe(self):
        for mode in ("default", "recent"):
            case = candidate(driver.T1, 1, "recent", mode)
            read, _, _ = report.one(case)
            self.assertEqual(read["first_hits"], 128 if mode == "recent" else 0)
            self.assertEqual(read["repeat_hits"], 128)
            for key in ("hits", "writes", "eligible", "eligible_hits", "corrupt", "errors"):
                bad = deepcopy(case)
                bad["test"]["snapshots"][2][key] += 1
                with self.subTest(key=key), self.assertRaises(RuntimeError):
                    report.one(bad)
            case["test"]["offset_pages"].reverse()
            with self.assertRaises(RuntimeError):
                report.one(case)


if __name__ == "__main__":
    unittest.main()
