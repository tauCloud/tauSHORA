#!/usr/bin/env python3
"""Audit the 24 disposable-guest cases before aggregating their fio results."""
import argparse
import csv
import gzip
import io
import json
from pathlib import Path
import re
import sys

import s6matrix as matrix
from s6guest import LAYOUTS, MIB, SIZE, STACKS, require


def case_rows(case):
    layout, stack, rep = (case[key] for key in ("layout", "stack", "rep"))
    require(layout in LAYOUTS and stack in STACKS, "unexpected guest target")
    width = matrix.LAYOUTS[layout]
    require(case["volume"] == dict(id="files", zones=16, capacity_blocks=width * 8192,
                                    zone_blocks=(4 if width == 3 else width) * 8192), "wrong v9 volume")
    require(re.fullmatch(r"[0-9a-f]{64}", case["before"]) and case["before"] == case["after"],
            "cache-free readback mismatch")
    stats = case["stats"]
    require(stats["workers"] == 4 and stats["read_ahead_bytes"] == 0, "wrong FUSE configuration")
    require(all(stats[k] == 0 for k in ("dirty", "failures", "stripe_stage_used_bytes",
                "stripe_stage_errors", "stripe_stage_corrupt", "tier_errors", "tier_corrupt")),
            "cache failure or unflushed data")
    jobs = matrix.jobs(layout, stack, rep, smoke=True)
    require(len(jobs) == len(case["tests"]) == 6, "incomplete guest case")
    rows = []
    for job, test in zip(jobs, case["tests"]):
        require(job["name"] == test["name"], "unexpected job order")
        sync = test["post_sync_ms"]
        require(test["wall_ms"] is not None and (sync is not None) == (job["op"] == "randwrite"),
                "missing or misplaced sync timing")
        rows.append(matrix.parse(job, test["raw"], wall_ms=test["wall_ms"], post_sync_ms=sync))
    if stack == "shorafs-t1":
        measured = sum(r["io_bytes"] for r in rows if r["op"] == "randwrite")
        # Staging counters also cover the fio ramp, which the measured bytes exclude.
        require(stats["capacity"] == MIB and stats["bypass"] >= SIZE and
                stats["staged"] >= measured and stats["drained"] > 0 and
                stats["drained"] + stats["replaced"] == stats["staged"], "invalid file staging")
        require(all(stats[k] > 0 for k in ("slot_writes", "stripe_stage_writes",
                    "stripe_staged_bytes", "stripe_bypass_bytes", "tier_writes")), "inactive T1 path")
    else:
        require(all(stats[k] == 0 for k in ("capacity", "staged", "slot_writes", "stripe_stage_writes",
                    "stripe_staged_bytes", "tier_writes", "tier_hits")), "T1 used in HDD case")
    return rows


def read(path):
    with gzip.open(path, "rt") as f:
        return [json.loads(line) for line in f]


def render(cases):
    require(len({c["kernel"] for c in cases}) == 1, "expected one guest kernel")
    rows = [r for c in cases for r in case_rows(c)]
    summary = matrix.summarize(rows, smoke=True, stacks=STACKS)
    fields = ("layout stack workload qd rounds median_MiB_s min_MiB_s max_MiB_s median_iops min_iops max_iops "
              "median_p50_ms median_p99_ms max_max_ms median_qd_pct median_effective_qd median_wall_ms "
              "median_post_sync_ms max_post_sync_ms").split()
    out = io.StringIO(newline="")
    writer = csv.writer(out, lineterminator="\n")
    writer.writerow(fields)
    for line in summary:
        writer.writerow(round(line[k], 4) if isinstance(line[k], float) else line[k] for k in fields)
    return out.getvalue()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    sys.stdout.write(render(read(parser.parse_args().archive)))
