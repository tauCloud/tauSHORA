#!/usr/bin/env python3
"""Replay timed HC620 capacity sweeps and align checkpoint and fio intervals."""
import argparse
import csv
from pathlib import Path
import sys

from media import require
import steady
import steadyreport as report
import stallwindows

STAGES = "capture barrier encode invalidate prepare write flush verify certificate".split()


def intervals(lines):
    """Keep write completion gaps over one second, including time to first I/O."""
    last = 0
    for line in lines:
        stamp, _, op, _, _ = map(int, line.split(","))
        require(op == 1 and stamp >= last, "invalid write timeline")
        if stamp - last > 1000:
            yield last, stamp
        last = stamp


def write_gaps(root, name, job):
    log = root / "lat" / (name + "_lat.1.log")
    if log.exists():
        with log.open() as stream:
            gaps = list(intervals(stream))
    else:
        with (root / (name + ".gaps.csv")).open() as stream:
            gaps = [(int(a), int(b)) for a, b in csv.reader(stream)]
    seconds = report.seconds(root, name, job)
    require([(end // 1000, end - start) for start, end in gaps] ==
            [(s[0], s[5]) for s in seconds if s[5] > 1000], "gap summary mismatch")
    last = 0
    for start, end in gaps:
        second = seconds[end // 1000]
        require(last <= start and second[3] == end, "invalid gap boundaries")
        last = end
    return gaps


def stages(stat, start_ms, gaps):
    """Wall times are relative to fio job_start. The duration uses the monotonic clock."""
    require(len(stat["stages"]) == len(stat["checkpoints"]), "missing stage detail")
    for sample, detail in zip(stat["checkpoints"], stat["stages"]):
        require(sample == [detail[k] for k in ("checkpoints", "checkpoint_ns", "last_ns", "last_runs")],
                "stage detail does not match publication")
        count, _, duration, runs = sample
        ns = {stage: detail[stage + "_ns"] for stage in STAGES}
        ns["other"] = duration - sum(ns.values())
        require(min(ns.values()) >= 0 and detail["publish_unix_ns"] > 0 and
                0 <= detail["page_bytes"] <= detail["span_bytes"], "invalid stage timing or span")
        end = (detail["publish_unix_ns"] - start_ms * 1000000) / 1e6
        start = end - duration / 1e6
        overlap, gap = max(((max(0, min(end, b) - max(start, a)), b - a) for a, b in gaps), default=(0, 0))
        yield dict(checkpoint=count, runs=runs, page_bytes=detail["page_bytes"], span_bytes=detail["span_bytes"],
                   start_ms=start, end_ms=end, total_ms=duration / 1e6,
                   **{key + "_ms": value / 1e6 for key, value in ns.items()},
                   gap_ms=gap if overlap else 0, overlap_ms=overlap)


RUNS = (("base", "control-1"), ("trial", "large-1"), ("fixed", "large-1"))


def records(directory, view, runs=RUNS):
    rows, details, windows = [], [], []
    builds = set()
    baseline = report.read(directory / "base", "before")
    for role, case in runs:
        root = directory / role
        require(report.read(root, "before") == baseline, "drive counters changed across runs")
        builds.add(report.read(root, case + ".open")["sha256"])
        current = list(report.rows(root, stalls=True, only_case=case))
        require(not any(r["steps"] or r["copies"] or r["reclaimed"] for r in current), "unexpected GC")
        rows.extend(dict(build=role, **r) for r in current)
        index = {(case, r["phase"], r["op"]): r for r in current}
        fills = stallwindows.window(steady.large())
        windows.append(dict(build=role, **stallwindows.measure(root, root / "hist", case, fills, index)))
        for job in steady.large():
            name = case + "-" + job.phase
            stat = report.read(root, name + ".stats")
            info, = report.read(root, "results/" + name)["jobs"]
            gaps = write_gaps(root, name, job) if steady.directions(job) == ("write",) else []
            if job in fills:
                require(len(stat["stages"]) == stat["after"]["checkpoints"] - stat["before"]["checkpoints"],
                        "fill missed a checkpoint")
            for stage in stages(stat, info["job_start"], gaps):
                details.append(dict(build=role, case=case, phase=job.phase, **stage))
    require(len(builds) == len(runs), "expected distinct binaries")
    return {"jobs": rows, "stages": details, "windows": windows}[view]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("view", choices=("jobs", "stages", "windows"))
    parser.add_argument("--trial-only", action="store_true", help="compare baseline and polling trial only")
    args = parser.parse_args()
    data = records(args.directory, args.view, RUNS[:2] if args.trial_only else RUNS)
    writer = csv.DictWriter(sys.stdout, fieldnames=list(data[0]), lineterminator="\n")
    writer.writeheader()
    for row in data:
        writer.writerow({k: round(v, 6) if isinstance(v, float) else v for k, v in row.items()})
