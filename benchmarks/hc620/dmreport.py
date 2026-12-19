#!/usr/bin/env python3
"""Replay the paired HC620 controls, preserving each run and its cache state."""
import argparse
import csv
from itertools import groupby
from operator import itemgetter
from pathlib import Path
import re
from statistics import median
import sys

import acceptance as a
import dmrandom
from fsreport import check_dm, dm_activity, read
from media import require


def jobs(prefix, cached):
    yield prefix + "-write", 16, "write"
    yield prefix + "-read", 16, "read"
    if cached:
        yield from dmrandom.cases(prefix)


def metrics(result, name, layout, stack, depth, rw):
    if rw in dmrandom.DIRECTIONS:
        return dmrandom.sample(result, name, depth, rw)
    rate, _ = a.sample(result, name, layout, stack, rw)
    stat = result["jobs"][0][rw]
    lat = stat["lat_ns"]
    pct = lat["percentile"]
    return dict(iops=stat["iops"], MiB_s=rate, mean_ms=lat["mean"] / 1e6,
                p50_ms=pct["50.000000"] / 1e6, p95_ms=pct["95.000000"] / 1e6,
                p99_ms=pct["99.000000"] / 1e6, p999_ms=pct["99.900000"] / 1e6,
                max_ms=lat["max"] / 1e6)


def measurement(root, layout, stack, cached, rep, baseline, name, depth, rw):
    opts = dmrandom.options(depth, rw) if rw in dmrandom.DIRECTIONS else a.job(layout, stack, rw)[0]
    require((root / (name + ".fio.in")).read_text() == a.template(name, opts, ["FILE"]),
            f"{name} template mismatch")
    result = read(root, "results/" + name)
    require(result["fio version"] == "fio-3.39", "unexpected fio version")
    rates = metrics(result, name, layout, stack, depth, rw)
    job, = result["jobs"]
    op = rw.removeprefix("rand")
    stat = read(root, name + ".stats")
    require(stat["errors_before"] == stat["errors_after"] == baseline, "member errors")
    disks = stat["diskstats_delta"]
    require(len(disks) == 4 and all(len(d) == 17 for d in disks), "invalid diskstats")
    activity = dm_activity(read(root, name + ".before"), read(root, name + ".after"), layout, cached=cached)
    fields = ("read_hits read_misses write_hits write_misses promotions demotions used_cache_blocks "
              "min_free_random optane_reads_512 optane_writes_512").split()
    cache = dict(zip(fields, activity, strict=True))
    hit_pct = ""
    if cached:
        hits = cache[op + "_hits"]
        attempts = hits + cache[op + "_misses"]
        require(attempts > 0, "missing cache activity")
        hit_pct = 100 * hits / attempts
    return dict(layout=layout, fs=stack[3:], dm_cache="on" if cached else "off", op=rw, qd=depth,
                rep=rep, runtime_ms=job[op]["runtime"], ios=job[op]["total_ios"], **rates,
                hdd_reads_512=sum(d[2] for d in disks), hdd_writes_512=sum(d[6] for d in disks),
                hit_pct=hit_pct, **cache)


def rows(directory):
    for mode in ("plain", "cache"):
        root = directory / mode
        cached = mode == "cache"
        baseline = read(root, "before")
        require(len(baseline) == 4 and baseline == read(root, "after"), "member errors")
        for layout in a.LAYOUTS:
            for stack in ("dm-ext4", "dm-xfs"):
                for rep in a.ROUNDS:
                    prefix = f"{layout}-{stack}-{rep}"
                    check_dm(root, prefix, layout, cached=cached)
                    verify = read(root, prefix + ".verified")
                    require(verify["ok"] is True and re.fullmatch("[a-f0-9]{64}", verify["sha256"]),
                            "missing reassembly check")
                    for name, depth, rw in jobs(prefix, cached):
                        yield measurement(root, layout, stack, cached, rep, baseline, name, depth, rw)


def summary(records):
    keys = ("layout", "fs", "dm_cache", "op", "qd")
    key = itemgetter(*keys)
    for group, values in groupby(sorted(records, key=key), key):
        runs = list(values)
        require(sorted(r["rep"] for r in runs) == list(a.ROUNDS), "expected three distinct repetitions")
        stats = dict(zip(keys, group, strict=True))
        for field in ("iops", "MiB_s", "mean_ms", "p50_ms", "p95_ms", "p99_ms", "p999_ms", "hit_pct"):
            series = [r[field] for r in runs]
            stats["median_" + field] = median(series) if series[0] != "" else ""
        stats["min_iops"] = min(r["iops"] for r in runs)
        stats["max_iops"] = max(r["iops"] for r in runs)
        stats["worst_p99_ms"] = max(r["p99_ms"] for r in runs)
        stats["max_ms"] = max(r["max_ms"] for r in runs)
        yield stats


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--summary", action="store_true")
    args = parser.parse_args()
    try:
        data = list(rows(args.directory))
        if args.summary:
            data = list(summary(data))
    except (OSError, KeyError, TypeError, IndexError, ValueError) as exc:
        parser.error(str(exc))
    out = csv.DictWriter(sys.stdout, fieldnames=list(data[0]), lineterminator="\n")
    out.writeheader()
    for row in data:
        out.writerow({k: round(v, 6) if isinstance(v, float) else v for k, v in row.items()})


if __name__ == "__main__":
    main()
