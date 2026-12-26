#!/usr/bin/env python3
"""Audit the standalone S6 dispatch records and print trial or summary CSV."""

import argparse
import csv
import io
from pathlib import Path
import re
from statistics import median
import sys

import s6archive as archive
import s6dispatch as driver
from s6guest import MIB, STACKS, require
import s6matrix as matrix

TIMES = ("queue", "lock", "enroll", "wait", "hold")
COUNTS = ("count", "wait_1s", "hold_1s", "total_1s")
MAXIMA = ("wait_max_ns", "hold_max_ns", "total_max_ns", "worst_entered_ns")
PAIRED = tuple(f"worst_{name}_ns" for name in TIMES)
OUTCOMES = ("errors", "interrupted", "reply_errors", "worst_errno", "worst_reply")
FIELDS = COUNTS + tuple(f"{name}_ns" for name in TIMES) + MAXIMA + PAIRED + OUTCOMES
RATES = ("MiB_s", "iops", "p99_ms", "max_ms", "wall_ms", "post_sync_ms")
IDENTITY = ("stack", "workload", "mode", "operation")
SECOND = 1_000_000_000


def timing(stats, op, queued):
    fields = {name: stats[f"request_{op}_{name}"] for name in FIELDS}
    require(all(type(x) is int and x >= 0 for x in fields.values()), "invalid request counter")
    require(not any(fields[k] for k in OUTCOMES), "failed or interrupted callback")
    count = fields["count"]
    if not count:
        require(not any(fields.values()), "inactive callback with nonzero counters")
        return fields
    require(fields["worst_entered_ns"] > 0, "missing callback timestamp")
    for prefix in ("", "worst_"):
        require(fields[prefix + "wait_ns"] == sum(fields[prefix + k + "_ns"] for k in TIMES[:3]),
                "wrong admission sum")
    require(fields["worst_wait_ns"] + fields["worst_hold_ns"] == fields["total_max_ns"],
            "unpaired worst callback")
    for k in TIMES:
        require(fields[k + "_ns"] >= fields["worst_" + k + "_ns"], "impossible worst phase")
    for k in ("wait", "hold", "total"):
        peak = fields[k + "_max_ns"]
        slow = fields[k + "_1s"]
        require(peak <= fields["total_max_ns"] and slow <= fields["total_1s"] <= count
                and (peak >= SECOND) == bool(slow), "inconsistent maximum or slow count")
        elapsed = fields["wait_ns"] + fields["hold_ns"] if k == "total" else fields[k + "_ns"]
        require(peak <= elapsed <= count * peak and slow * SECOND <= elapsed, "impossible aggregate")
        if k != "total":
            require(peak >= fields["worst_" + k + "_ns"], "impossible phase peak")
    require(queued or fields["queue_ns"] == 0, "FIFO time without queue")
    require(op != "read" or fields["enroll_ns"] == 0, "enrollment on read")
    return fields


def validate_mode(stats, mode):
    require(all(type(n) is int and n >= 0 for n in stats.values()), "invalid mount counters")
    require(stats["workers"] == 4 and stats["read_ahead_bytes"] == 0, "unexpected worker or read-ahead settings")
    keys = {"fair_requests", "adaptive_requests", "request_grace_ms", "request_grace_passes", "request_queue_peak"}
    expected = set()
    if mode == "fair":
        expected = {"fair_requests", "request_queue_peak"}
    elif mode == "adaptive":
        expected = keys - {"fair_requests"}
    require(keys.intersection(stats) == expected, "dispatch mode mismatch")
    if expected:
        require(stats[mode + "_requests"] == 1 and 1 <= stats["request_queue_peak"] <= 4,
                "invalid worker queue")
    if mode == "adaptive":
        require(stats["request_grace_ms"] == 20, "unexpected grace interval")


def case_rows(case, job, mode):
    stack = job["stack"]
    require(case["options"] == driver.options(stack, mode), "mount options mismatch")
    require(case["volume"] == driver.VOLUME, "unexpected geometry")
    require(re.fullmatch("[0-9a-f]{64}", case["expected"]) and case["after"] == case["expected"],
            "cache-free verification mismatch")
    require(re.fullmatch("[0-9a-f]{64}", case["image"]), "invalid image hash")
    if job["op"] == "write":
        require(case["seed"] is None, "sequential write must start empty")
    else:
        require(re.fullmatch("[0-9a-f]{64}", case["seed"]), "invalid seed")
        if job["op"].endswith("read"):
            require(case["expected"] == case["seed"], "seed changed during read")
    stats, test = case["stats"], case["test"]
    validate_mode(stats, mode)
    driver.clean(stats)
    timed = {op: timing(stats, op, mode in ("fair", "adaptive")) for op in ("read", "write", "sync")}
    require(test["name"] == job["name"] and test["wall_ms"] is not None
            and (test["post_sync_ms"] is not None) == (job["op"] == "randwrite"), "invalid sync or job")
    raw = test["raw"]
    parsed = matrix.parse(job, raw, wall_ms=test["wall_ms"], post_sync_ms=test["post_sync_ms"])
    require(raw == archive.retain(raw, job), "unexpected fio evidence")
    budget = MIB if stack == "shorafs-t1" else 0
    require(stats["capacity"] == stats["stripe_capacity"] == budget, "wrong staging capacity")
    require(stats["staged"] == stats["drained"] + stats["replaced"], "unaccounted staged bytes")
    if not budget:
        require(not any(stats[k] for k in ("staged", "tier_hits", "tier_writes", "stripe_staged_bytes")),
                "external cache active in HDD control")
    elif job["op"] == "randwrite":
        require(stats["staged"] >= parsed["io_bytes"] and stats["drained"] > 0, "missing T1 write activity")
    primary = job["op"].removeprefix("rand")
    if primary == "read":
        require(not timed["write"]["count"] and not timed["sync"]["count"], "unexpected write or sync on read")
    out = []
    for op in ([primary, "sync"] if primary == "write" else [primary]):
        require(timed[op]["count"] > 0, "missing callback")
        item = dict(stack=stack, workload=job["workload"], mode=mode, operation=op, rep=job["rep"],
                    fio_version=parsed["fio_version"], qd=job["qd"])
        item.update({k: parsed[k] if (op == "sync") == (k == "post_sync_ms") else None for k in RATES})
        item.update(queue_peak=stats.get("request_queue_peak", 0), grace_passes=stats.get("request_grace_passes", 0),
                    append_batches=stats["append_batches"], append_bytes=stats["append_bytes"])
        item.update(timed[op])
        out.append(item)
    return out


def audit(cases, stacks, reps, window4):
    require(stacks and len(set(stacks)) == len(stacks) and set(stacks) <= set(STACKS), "bad stack selection")
    expected = {(stack, rep): [(job, mode) for job in matrix.jobs(driver.LAYOUT, stack, rep, smoke=True)
                               for mode in driver.order(rep, job, window4)] for stack in stacks for rep in reps}
    require(len(cases) == sum(map(len, expected.values())), "incomplete or extra dispatch records")
    require(len({c["kernel"] for c in cases}) == 1, "mixed kernels")
    images, seeds, rows = {}, set(), []
    for case in cases:
        key = case["stack"], case["rep"]
        require(case["layout"] == driver.LAYOUT and type(key[1]) is int and expected.get(key),
                "unexpected or duplicate session")
        job, mode = expected[key].pop(0)
        require(case["mode"] == mode and case["workload"] == job["workload"], "wrong order or duplicate record")
        rows.extend(case_rows(case, job, mode))
        empty = job["op"] == "write"
        require(images.setdefault((key, empty), case["image"]) == case["image"], "different starting images")
        if not empty:
            require(images[key, True] != case["image"], "empty and populated images coincide")
            seeds.add(case["seed"])
    require(len(seeds) == 1, "different starting payloads")
    require(len({r["fio_version"] for r in rows}) == 1, "mixed fio versions")
    return rows


def summarize(rows):
    groups = {}
    for row in rows:
        key = tuple(row[k] for k in IDENTITY)
        groups.setdefault(key, []).append(row)
    for key, group in groups.items():
        worst = max(group, key=lambda row: row["total_max_ns"])
        item = dict(zip(IDENTITY, key))
        item.update(rounds=len(group))
        for name in RATES:
            values = [r[name] for r in group if r[name] is not None]
            item["median_" + name] = median(values) if values else None
        item.update({name: sum(r[name] for r in group) for name in COUNTS})
        item["worst_rep"] = worst["rep"]
        for name in ("total_max_ns", *PAIRED):
            item[name] = worst[name]
        yield item


def render(cases, stacks=("shorafs-t1",), reps=matrix.ROUNDS, window4=False, summary=False):
    rows = audit(cases, stacks, reps, window4)
    if summary:
        rows = list(summarize(rows))
    buf = io.StringIO(newline="")
    writer = csv.DictWriter(buf, fieldnames=list(rows[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(rows)
    return buf.getvalue()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path, nargs="+", help="JSONL or JSONL.gz, one record per mount")
    parser.add_argument("--stack", choices=STACKS, nargs="+", default=["shorafs-t1"])
    parser.add_argument("--rep", type=int, choices=matrix.ROUNDS)
    parser.add_argument("--window4", action="store_true")
    parser.add_argument("--summary", action="store_true")
    args = parser.parse_args()
    try:
        cases = [row for path in args.archive for row in archive.records(path)]
        text = render(cases, args.stack, [args.rep] if args.rep else matrix.ROUNDS, args.window4, args.summary)
    except (ValueError, RuntimeError) as exc:
        parser.error(f"invalid dispatch archive ({exc})")
    except (KeyError, TypeError, AttributeError, OverflowError, OSError) as exc:
        parser.error(f"invalid dispatch archive ({type(exc).__name__})")
    sys.stdout.write(text)


if __name__ == "__main__":
    main()
