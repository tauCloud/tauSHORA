#!/usr/bin/env python3
"""Pool complete HC620 GC and fill windows without averaging job percentiles."""
import argparse
from collections import Counter
import csv
import math
from pathlib import Path
import sys

from media import require
import steady
import steadyreport as report


def window(jobs):
    return [job for job in jobs if job.phase in ("gc-live", "after-gc", "refill", "gc-stale")
            or job.phase.startswith("fill-")]


def histogram(lines):
    """Bucket fio total write latency by its inclusive millisecond ceiling."""
    counts = Counter()
    for line in lines:
        _, ns, direction, _, _ = map(int, line.split(","))
        require(direction == 1 and ns > 0, "expected write latency")
        counts[(ns + 999999) // 1000000] += 1
    return sorted(counts.items())


def percentile(counts, permille):
    rank = (sum(counts.values()) * permille + 999) // 1000
    for ms in sorted(counts):
        rank -= counts[ms]
        if rank <= 0:
            return ms
    raise ValueError("empty window")


def read_bins(root, hist, name):
    log = root / "lat" / (name + "_lat.1.log")
    if log.exists():
        with log.open() as stream:
            return histogram(stream)
    with (hist / (name + ".csv")).open() as stream:
        return [(int(ms), int(n)) for ms, n in csv.reader(stream)]


def measure(root, hist, case, jobs, records):
    require(len(jobs) == 4 and all(j.rw == "randwrite" and j.depth == 32 for j in jobs),
            "unexpected window")
    counts = Counter()
    gaps = []
    group = []
    for job in jobs:
        name = case + "-" + job.phase
        row = records[case, job.phase, "write"]
        group.append(row)
        bins = read_bins(root, hist, name)
        phase = dict(bins)
        require(all(ms > 0 and n > 0 for ms, n in bins) and len(phase) == len(bins) and
                sum(phase.values()) == job.length * 1024 // job.kib and
                max(phase) == math.ceil(row["max_ms"]), "invalid latency histogram for " + name)
        counts.update(phase)
        gaps.extend(s[5] for s in report.seconds(root, name, job))
    mib = sum(j.length for j in jobs)
    runtime = sum(r["runtime_ms"] for r in group)
    synced = sum(r["app_ms"] + r["fsync_ms"] for r in group)
    return dict(case=case, MiB=mib, ios=sum(counts.values()), runtime_ms=runtime,
                MiB_s=mib * 1000 / runtime, synced_MiB_s=mib * 1000 / synced,
                p99_ceil_ms=percentile(counts, 990), p999_ceil_ms=percentile(counts, 999),
                max_ms=max(r["max_ms"] for r in group), max_gap_ms=max(gaps),
                gaps_over_1000ms=sum(g > 1000 for g in gaps), gaps_over_1500ms=sum(g > 1500 for g in gaps),
                max_fsync_ms=max(r["fsync_ms"] for r in group),
                copies=sum(r["copies"] for r in group), reclaimed=sum(r["reclaimed"] for r in group),
                hdd_amp=sum(r["hdd_write_512"] for r in group) * 512 / (mib * steady.MIB))


def windows(baseline, retest):
    for series, root, cases in (("steady", baseline, steady.cases()), ("stalls", retest, report.stall_cases())):
        records = {(r["case"], r["phase"], r["op"]): r for r in report.rows(root, stalls=series == "stalls")}
        for case, _, _, _, jobs in cases:
            yield dict(series=series, **measure(root, retest / "hist" / series, case, window(jobs), records))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("retest", type=Path)
    args = parser.parse_args()
    data = list(windows(args.baseline, args.retest))
    writer = csv.DictWriter(sys.stdout, fieldnames=list(data[0]), lineterminator="\n")
    writer.writeheader()
    for row in data:
        writer.writerow({k: round(v, 6) if isinstance(v, float) else v for k, v in row.items()})
