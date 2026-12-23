#!/usr/bin/env python3
"""Measure adjacent flushes and checkpoint latency on 640 MiB RAID10."""
import argparse
import csv
import os
from pathlib import Path
import runpy
from statistics import median
import subprocess

RESET = runpy.run_path(str(Path(__file__).with_name("shorafs-reset.py")))
ROUNDS = {"uniform": 32, "hot": 12}
SEED = 51003
STAGES = ("queue_ns", "invalidate_ns", "write_ns", "flush_ns", "verify_ns", "certificate_ns")


def jobs():
    for work in ROUNDS:
        for rate in (0, 32):
            for merge in ((1, 0) if rate else (0, 1)):
                yield work, rate, merge


def key(row):
    return row["workload"], int(row["competing_target"]), int(row["merge"])


def call(row):
    return int(row["window"]), row["kind"], int(row["op"])


def validate_data(r):
    for i in range(4):
        queued, service = (int(r[f"data_{name}{i}_ns"]) for name in ("queue", "service"))
        if queued + service > int(r["flush_ns"]) + int(r["checkpoint_ns"]) or min(queued, service) < 0:
            raise ValueError("data barrier timing outside publication")


def collect(root, job, binary=None, scratch=None, *, policy=None, rounds=None, labels=None, extend=None,
            stem=None, extra=None):
    work, rate, merge = job
    mode = "merged" if merge else "scheduled"
    name = root / (stem or f"{work}-{rate}-{policy or mode}")
    rounds = rounds or ROUNDS[work]
    if extra is None:
        extra = [policy] if policy else []
    if binary:
        print(name, flush=True)
        with name.with_suffix(".csv").open("x") as out, name.with_suffix(".trace").open("x") as trace:
            subprocess.run([binary, work, "auto", str(SEED), "320", "8", mode, str(rounds), str(rate), *extra],
                           env=dict(os.environ, TMPDIR=str(scratch)), check=True, stdout=out, stderr=trace)
    rows = RESET["read"](name.with_suffix(".csv"))
    lines = name.with_suffix(".trace").read_text().splitlines()
    boundary = rounds * 1041 + 1
    if len(rows) != rounds or len(lines) <= boundary or not lines[boundary].startswith("window,op,kind,slot,"):
        raise ValueError(f"incomplete run {name}")
    requests = list(csv.DictReader(lines[:boundary]))
    identity = dict(workload=work, competing_target=rate, merge=merge, seed=SEED)
    identity.update(labels or {})
    members = [{**identity, **r} for r in csv.DictReader(lines[boundary:])]
    windows, tails = [], []
    ticket = 1
    for i, row in enumerate(rows):
        batch = requests[i*1041:(i+1)*1041]
        if key(row) != job or int(row["seed"]) != SEED:
            raise ValueError("wrong load or mode")
        for r in batch:
            validate_data(r)
        summary, slow, ticket = RESET["window_summary"](row, batch, 8, ticket)
        if extend:
            extend(summary, batch, slow)
        windows.append(summary)
        tails.extend({**identity, **r} for r in slow)
    return windows, tails, members


def check_job(job, windows, tails, members, *, rounds=None):
    work, rate, merge = job
    rounds = rounds or ROUNDS[work]
    if any(key(r) != job or int(r["seed"]) != SEED for table in (windows, tails, members) for r in table):
        raise ValueError("mislabeled pressure measurement")
    RESET["STEADY"]["check"](windows, "disk", 320, rounds, [(work, "auto", SEED)])
    checkpoints = {}
    seen = set()
    for r in tails:
        window, kind, op = call(r)
        if (call(r) in seen or not 1 <= window <= rounds or not 1 <= op <= 1024
                or kind not in ("write", "sync", "drain") or (kind == "sync" and op % 64)
                or (kind == "drain" and op != 1024) or int(r["depth"]) != 8 or int(r["zones"]) != 320):
            raise ValueError("unexpected tail")
        seen.add(call(r))
        RESET["verify_request"](r, 8)
        validate_data(r)
        if int(r["checkpoints"]):
            checkpoints[call(r)] = int(r["checkpoint_ns"])
    for row in windows:
        slow = [r for r in tails if int(r["window"]) == int(row["window"])]
        RESET["check_schedule"](row)
        RESET["check_window"](row, slow)
        if int(row["scheduled"]) != 1 or int(row["zones"]) != 320:
            raise ValueError("missing scheduler")
        if sum(bool(int(r["checkpoints"])) for r in slow) != int(row["checkpoints"]):
            raise ValueError("missing checkpoint")
        moved = int(row["competing_mib"])
        if bool(rate) != bool(moved) or moved > rate * float(row["seconds"]) + 2:
            raise ValueError("bad competitor accounting")
        groups, merged = int(row["reset_groups"]), int(row["merged_flushes"])
        if (not merge and merged) or int(row["fsyncs"]) < 4 * groups or merged > 4 * (
                groups + int(row["journals"]) + int(row["checkpoints"])):
            raise ValueError("bad barrier accounting")
    expected = {(request, slot) for request in checkpoints for slot in range(4)}
    queued = {}
    for m in members:
        request = call(m)
        pair = request, int(m["slot"])
        if pair not in expected:
            raise ValueError("unexpected member")
        expected.remove(pair)
        durations = [int(m[name]) for name in STAGES]
        ops = int(m["queued_ops"])
        if (min(durations) < 0 or not int(m["certificate_ns"]) or not int(m["flush_ns"])
                or (ops and (ops < 33 or ops % 2 == 0)) or queued.setdefault(request, ops) != ops
                or (not ops and sum(durations) > checkpoints[request])
                or max(durations[1:]) > checkpoints[request] * max(1, ops)
                or int(m["certificate_ns"]) > checkpoints[request]):
            raise ValueError("invalid member timing")
    if expected:
        raise ValueError("missing member")


def check(*tables):
    expected = set(jobs())
    if any(key(r) not in expected for table in tables for r in table):
        raise ValueError("unknown configuration")
    for job in jobs():
        check_job(job, *([r for r in table if key(r) == job] for table in tables))


def report(windows, tails, members):
    for work, rate, merge in jobs():
        rows = [r for r in windows if key(r) == (work, rate, merge)]
        measured = rows[1:]
        seconds = sum(float(r["seconds"]) for r in measured)
        print(work, rate, merge, f"{64 * len(measured)/seconds:.3f} MiB/s,",
              f"p99 {median(float(r['p99_us']) for r in measured)/1000:.3f} ms,",
              f"max {max(float(r['max_us']) for r in measured)/1000:.3f} ms,",
              f"sync max {max(float(r['sync_max_us']) for r in measured)/1000:.3f} ms,",
              f"competing {sum(int(r['competing_mib']) for r in measured)/seconds:.2f} MiB/s,",
              sum(int(r['merged_flushes']) for r in measured), "merged,",
              sum(int(r["stalls"]) for r in rows), "writes and",
              sum(int(r["sync_stalls"]) for r in rows), "syncs >= 1 s including warm-up")
    print(len(windows), "windows,", len(tails), "slow or checkpoint requests,", len(members), "member records")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--run", type=Path)
    mode.add_argument("--verify", action="store_true")
    parser.add_argument("--scratch", type=Path, default=Path("/tmp"))
    args = parser.parse_args()
    root = args.directory
    if args.run:
        root.mkdir(parents=True)
    paths = [root / f"s4-pressure-{suffix}.csv" for suffix in ("windows", "tails", "members")]
    if args.verify:
        tables = [RESET["read"](p) for p in paths]
    else:
        tables = [[], [], []]
        for job in jobs():
            for target, rows in zip(tables, collect(root, job, args.run, args.scratch)):
                target.extend(rows)
    check(*tables)
    if not args.verify:
        for path, rows in zip(paths, tables):
            RESET["save"](path, rows)
    report(*tables)


if __name__ == "__main__":
    main()
