#!/usr/bin/env python3
"""Collect S4 paired reset traces and verify the raw requests or published tables."""
import argparse
import csv
import math
import os
from pathlib import Path
import runpy
from statistics import median
import subprocess

STEADY = runpy.run_path(str(Path(__file__).with_name("shorafs-steady.py")))
SEEDS = STEADY["SEEDS"]
PHASES = ("prepare_ns", "flush_ns", "fua_ns", "checkpoint_ns", "inline_ns", "wait_ns")
COUNTS = ("gc", "journals", "checkpoints", "inline", "queued")
TOTALS = (*PHASES, "checkpoint_flush_ns", "queue_ns", "service_ns", *COUNTS)
SIZES = {40: 4, 160: 6}


def jobs():
    for zones in SIZES:
        for work in ("hot", "uniform"):
            for i, seed in enumerate(SEEDS):
                for depth in ((8, 0) if i % 2 else (0, 8)):
                    yield zones, work, seed, depth


def read(path):
    with path.open() as source:
        return list(csv.DictReader(source))


def save(path, rows):
    with path.open("x") as out:
        writer = csv.DictWriter(out, fieldnames=rows[0], lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def verify_request(r, depth):
    if any(not math.isfinite(float(v)) or float(v) < 0 for k, v in r.items() if k not in ("kind", "workload")):
        raise ValueError("invalid request value")
    ns = float(r["us"]) * 1000
    if ns <= 0 or sum(int(r[k]) for k in PHASES) + float(r["lock_us"]) * 1000 > ns + 1:
        raise ValueError("overlapping foreground phases")
    if int(r["checkpoint_flush_ns"]) > int(r["checkpoint_ns"]):
        raise ValueError("invalid checkpoint flush")
    if (int(r["peak"]) > depth or int(r["inline" if depth else "queued"]) or
            bool(int(r["inline_ns"])) != bool(int(r["inline"])) or
            bool(int(r["service_ns"])) != bool(int(r["queued"])) or
            int(r["gc"]) != int(r["inline"]) + int(r["queued"]) or
            bool(int(r["queued"])) != bool(int(r["max_service_ns"])) or
            int(r["max_service_ns"]) > int(r["service_ns"])):
        raise ValueError("invalid physical reset accounting")


def window_summary(row, requests, depth, ticket):
    writes = [r for r in requests if r["kind"] == "write"]
    syncs = [r for r in requests if r["kind"] == "sync"]
    order = []
    for i in range(1, 1025):
        order.append((i, "write"))
        if i % 64 == 0:
            order.append((i, "sync"))
    order.append((1024, "drain"))
    if [(int(r["op"]), r["kind"]) for r in requests] != order:
        raise ValueError("missing or unordered requests")
    for r in requests:
        verify_request(r, depth)
        if int(r["first_ticket"]) != ticket or r["window"] != row["window"]:
            raise ValueError("lost release or misplaced request")
        ticket += int(r["queued"])
    for series, key, rank in ((writes, "max_us", -1), (writes, "p99_us", 1013), (syncs, "sync_max_us", -1)):
        if not math.isclose(sorted(float(r["us"]) for r in series)[rank], float(row[key]), rel_tol=1e-5):
            raise ValueError(f"inconsistent {key}")
    if sum(int(r["gc"]) > 0 for r in writes) != int(row["gc_calls"]):
        raise ValueError("missing foreground collections")
    identity = dict(zones=int(row["capacity"]) // (2 << 20), workload=row["workload"], seed=row["seed"], depth=depth)
    summary = {**identity, **row, **{k: sum(int(r[k]) for r in requests) for k in TOTALS}}
    # With 1024 writes the nearest-rank p99.9 is the second slowest call.
    summary.update(p999_us=sorted(float(r["us"]) for r in writes)[-2],
                   peak=requests[-1]["peak"], drain_us=requests[-1]["us"],
                   stalls=sum(float(r["us"]) >= 1e6 for r in writes),
                   sync_stalls=sum(float(r["us"]) >= 1e6 for r in syncs),
                   waiting_writes=sum(int(r["wait_ns"]) > 0 for r in writes),
                   max_write_wait_ns=max(int(r["wait_ns"]) for r in writes),
                   max_service_ns=max(int(r["max_service_ns"]) for r in requests))
    # Keep the slowest call of each kind, plus every second-scale outlier.
    worst = [max(group, key=lambda r: float(r["us"])) for group in
             (syncs, [r for r in writes if int(r["gc"])], [r for r in writes if not int(r["gc"])])]
    if summary["waiting_writes"]:
        worst.append(max(writes, key=lambda r: int(r["wait_ns"])))
    tails = [{**identity, **r} for r in requests
             if r in worst or float(r["us"]) >= 1e6 or int(r["max_service_ns"]) >= 10**9]
    return summary, tails, ticket


def collect(directory, binary, scratch):
    windows, tails = [], []
    for zones, work, seed, depth in jobs():
        name = directory / f"{zones}-{work}-{seed}-{depth}"
        if binary:
            print(name, flush=True)
            with name.with_suffix(".csv").open("x") as output, name.with_suffix(".trace").open("x") as trace:
                subprocess.run([binary, work, "auto", str(seed), str(zones), str(depth)],
                               env=dict(os.environ, TMPDIR=str(scratch)), check=True, stdout=output, stderr=trace)
        requests = read(name.with_suffix(".trace"))
        rows = read(name.with_suffix(".csv"))
        if len(rows) != SIZES[zones] or len(requests) != len(rows) * 1041:
            raise ValueError(f"incomplete run {name}")
        ticket = 1
        for i, row in enumerate(rows):
            if (row["workload"], int(row["seed"]), int(row["capacity"])) != (work, seed, zones * (2 << 20)):
                raise ValueError(f"mislabeled run {name}")
            summary, outliers, ticket = window_summary(row, requests[i*1041:(i+1)*1041], depth, ticket)
            windows.append(summary)
            tails.extend(outliers)
    return windows, tails


def key(r):
    return int(r["zones"]), r["workload"], int(r["seed"]), int(r["depth"]), int(r["window"])


def check(windows, tails):
    expected = {(*j, i) for j in jobs() for i in range(1, SIZES[j[0]] + 1)}
    if {key(r) for r in windows} != expected or len(windows) != len(expected):
        raise ValueError("missing or duplicate window")
    seen = set()
    for r in tails:
        identity = (*key(r), r["kind"], int(r["op"]))
        if identity in seen or key(r) not in expected:
            raise ValueError("unexpected slow request")
        seen.add(identity)
        verify_request(r, int(r["depth"]))
    paired = {}
    for row in windows:
        zones, work, seed, depth, number = key(row)
        if not float(row["p99_us"]) * .99999 <= float(row["p999_us"]) <= float(row["max_us"]) * 1.00001:
            raise ValueError("invalid p99.9")
        if (int(row["gc"]) != int(row["resets"]) or int(row["peak"]) > depth or
                int(row["queued" if depth else "inline"]) != int(row["gc"]) or
                int(row["inline" if depth else "queued"]) or int(row["checkpoint_flush_ns"]) > int(row["checkpoint_ns"])):
            raise ValueError("inconsistent reset or checkpoint counts")
        if (sum(int(row[k]) for k in PHASES) > float(row["seconds"]) * 1.00001e9 or
                int(row["max_service_ns"]) > int(row["service_ns"]) or
                bool(int(row["service_ns"])) != bool(int(row["queued"])) or
                bool(int(row["inline_ns"])) != bool(int(row["inline"]))):
            raise ValueError("inconsistent physical reset timing")
        counts = tuple(row[k] for k in ("gc_calls", "resets", "copied", "packs", "reclaimed", "hits"))
        pair = zones, work, seed, number
        if paired.setdefault(pair, counts) != counts:
            raise ValueError(f"work changed between paired runs {pair}")
        slow = [r for r in tails if key(r) == key(row)]
        writes = [float(r["us"]) for r in slow if r["kind"] == "write"]
        syncs = [float(r["us"]) for r in slow if r["kind"] == "sync"]
        waits = [int(r["wait_ns"]) for r in slow if r["kind"] == "write"]
        if (not waits or max(waits) != int(row["max_write_wait_ns"]) or
                not sum(w > 0 for w in waits) <= int(row["waiting_writes"]) <= 1024 or
                bool(int(row["waiting_writes"])) != bool(max(waits))):
            raise ValueError("inconsistent reset backpressure")
        if any(sum(int(r[k]) for r in slow) > int(row[k]) for k in TOTALS):
            raise ValueError("tail totals exceed window")
        if (not writes or not syncs or not math.isclose(max(writes), float(row["max_us"]), rel_tol=1e-5) or
                not math.isclose(max(syncs), float(row["sync_max_us"]), rel_tol=1e-5) or
                sum(us >= 1e6 for us in writes) != int(row["stalls"]) or
                sum(us >= 1e6 for us in syncs) != int(row["sync_stalls"])):
            raise ValueError("inconsistent slow request list")
    for zones, count in SIZES.items():
        for depth in (0, 8):
            subset = [r for r in windows if int(r["zones"]) == zones and int(r["depth"]) == depth]
            STEADY["check"](subset, "disk", zones, count)


def report(windows):
    for zones, count in SIZES.items():
        for work in ("hot", "uniform"):
            for depth in (0, 8):
                rows = [r for r in windows if int(r["zones"]) == zones and r["workload"] == work
                        and int(r["depth"]) == depth and int(r["window"]) > 1]
                rates = [64 * (count-1) / sum(float(r["seconds"]) for r in rows if int(r["seed"]) == s) for s in SEEDS]
                p99 = median(float(r["p99_us"]) for r in rows) / 1000
                maximum = max(float(r["max_us"]) for r in rows) / 1000
                print(zones, work, depth, f"{median(rates):.3f} MiB/s, p99 {p99:.3f} ms, max {maximum:.3f} ms,",
                      sum(int(r["stalls"]) for r in rows), "writes and",
                      sum(int(r["sync_stalls"]) for r in rows), "syncs >= 1 s")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="raw run directory, or results directory with --verify")
    parser.add_argument("--run", type=Path, help="run a fresh matrix with this shora_fs_steady executable")
    parser.add_argument("--scratch", type=Path, default=Path("/tmp"))
    parser.add_argument("--verify", action="store_true", help="verify previously summarized CSVs")
    args = parser.parse_args()
    if args.run and args.verify:
        parser.error("choose either --run or --verify")
    if args.run:
        args.directory.mkdir(parents=True)
    paths = [args.directory / f"s4-reset-{suffix}.csv" for suffix in ("windows", "tails")]
    if args.verify:
        rows, tails = map(read, paths)
    else:
        rows, tails = collect(args.directory, args.run, args.scratch)
    check(rows, tails)
    if not args.verify:
        save(paths[0], rows)
        save(paths[1], tails)
    report(rows)


if __name__ == "__main__":
    main()
