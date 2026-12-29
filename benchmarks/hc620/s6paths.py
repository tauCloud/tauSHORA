"""Validate the 4 GiB RAID10 path profiles independently of the S6 matrix."""

import argparse
import csv
import math
from pathlib import Path
import re
import sys

import s6archive as archive
from s6candidate_report import PATH
from s6guest import MIB, require
import s6member as member
import s6windows as windows

MODES = ("base", "defer", "group", "fair")
OPS = ("write", "read", "randread", "randwrite")
SIZE = 4096 * MIB
SAMPLES = 256
FIELDS = {"mode", "op", "bytes", "runtime_ms", "iops", "max_ns", "p99_ns", "wall_ns", "post_ns",
          "first", "last", "before", "after"}
BASE = {"workers", "member_io"}
STAGE = set("""staged replaced drained bypass dirty failures tier_errors tier_corrupt capacity stripe_capacity
stripe_stage_errors stripe_stage_corrupt stripe_stage_used_bytes stage_tree_cache append_bytes append_batches
append_calls""".split())
OPTIONS = {"defer_band_close", "append_window_bytes", "align_append_window", "fair_requests", "request_queue_peak"}


def check_stats(stats, mode):
    plain = stats.copy()
    final = plain.pop("member_io")
    member.check(final)
    require(not any(row["failures"] for device in final["inputs"] for row in device.values()),
            "failed member operation")
    measured = windows._mount(plain)
    require(plain["workers"] == 4 and "intervening" in measured["read"], "wrong worker count or missing timing")
    fields = {k for k in stats if not k.startswith(windows.PREFIXES)}
    if mode == "reopen":
        require(fields == BASE and measured["read"]["count"] == SAMPLES * len(MODES)
                and not measured["write"]["count"] and not measured["sync"]["count"], "cold sample count")
        require(not any(row["calls"] for device in final["inputs"] for op, row in device.items()
                        if op not in ("data_read", "metadata_read", "zone_report")),
                "cold mount changed or flushed members")
        # No external cache survives the reopen. The members must supply
        # at least the bytes of every 4 KiB sample.
        require(sum(device["data_read"]["bytes"] for device in final["inputs"]) >= SAMPLES * len(MODES) * 4096,
                "cold samples without member reads")
        return
    options = {}
    if mode != "base":
        options["defer_band_close"] = 1
    if mode in ("group", "fair"):
        options.update(align_append_window=1, append_window_bytes=8 * MIB)
    if mode == "fair":
        options.update(fair_requests=1, request_queue_peak=stats["request_queue_peak"])
    require(fields == BASE | STAGE | options.keys() and all(stats[k] == v for k, v in options.items()),
            "unexpected mode or unreviewed fields")
    require(stats["bypass"] == SIZE and stats["capacity"] == stats["stripe_capacity"] == 512 * MIB
            and stats["staged"] == stats["drained"] + stats["replaced"]
            and not any(stats[k] for k in ("dirty", "failures", "tier_errors", "tier_corrupt", "stage_tree_cache",
                                           "stripe_stage_errors", "stripe_stage_corrupt", "stripe_stage_used_bytes")),
            "invalid staging totals")
    require(stats["append_bytes"] <= SIZE and bool(stats["append_bytes"]) == bool(stats["append_batches"])
            == bool(stats["append_calls"]) == (mode in ("group", "fair")), "inconsistent grouped appends")


def check_job(job, mode, op):
    require(job.keys() == FIELDS and (job["mode"], job["op"]) == (mode, op), "profile order or fields")
    random = op.startswith("rand")
    kind = op.removeprefix("rand")
    unit = 4096 if random else MIB
    for k in ("bytes", "runtime_ms", "max_ns", "p99_ns", "wall_ns", "post_ns"):
        require(type(job[k]) is int and job[k] >= 0, "invalid fio counters")
    calls, extra = divmod(job["bytes"], unit)
    iops, runtime = job["iops"], job["runtime_ms"]
    require(not extra and calls and runtime and (runtime >= 30000 if random else job["bytes"] == SIZE)
            and type(iops) in (int, float) and math.isclose(iops, 1000 * calls / runtime, rel_tol=0, abs_tol=1e-6),
            "wrong amount of timed I/O")
    # fio percentiles are histogram-bin representatives and can exceed the exact maximum.
    require(job["p99_ns"] and 0 < job["max_ns"] <= job["wall_ns"] and bool(job["post_ns"]) == (op == "randwrite")
            and job["wall_ns"] + job["post_ns"] <= job["last"]["sampled_ns"] - job["first"]["started_ns"],
            "invalid sampling interval")
    for name in windows.OPS:
        count = calls if name == kind else int(name == "sync" and kind == "write")
        require(job["last"][f"request_{name}_count"] == count, "different callback count")


def summarize(job, attempts):
    op = job["op"]
    prefix = "request_" + op.removeprefix("rand") + "_"
    timing = {k[len(prefix):]: v for k, v in job["last"].items() if k.startswith(prefix)}
    row = {k: job[k] for k in ("mode", "op", "bytes", "runtime_ms", "iops", "max_ns", "p99_ns", "wall_ns", "post_ns")}
    row["MiB_s"] = round(job["bytes"] * 1000 / (MIB * job["runtime_ms"]), 6)
    row["sync_ns"] = job["last"]["request_sync_wait_ns"] + job["last"]["request_sync_hold_ns"]
    for k in ("count", "total_1s", "total_max_ns", "worst_wait_ns", "worst_hold_ns", "worst_intervening",
              "wait_ns", "hold_ns", *PATH):
        row[k] = timing[k]
    row["hold_other_ns"] = row["hold_ns"] - sum(row[k] for k in PATH)
    for name in ("data_write", "data_read", "zone_close", "zone_report", "flush"):
        for key in ("calls", "total_ns"):
            row[name + "_" + key] = sum(a[key] for a in attempts if a["operation"] == name)
    row["member_max_upper_ns"] = max(a["peak_max_ns"] for a in attempts)
    return row


def audit(records):
    require(len(records) == len(MODES) + 1, "need four profiles and a cold comparison")
    rows = []
    for mode, trial in zip(MODES, records[:-1], strict=True):
        require(trial.keys() == {"mode", "jobs", "stats"} and trial["mode"] == mode
                and len(trial["jobs"]) == len(OPS), "missing or unexpected profile")
        stats = trial["stats"]
        check_stats(stats, mode)
        pairs = dict(stats=stats, windows=[], members=[])
        for op, job in zip(OPS, trial["jobs"], strict=True):
            check_job(job, mode, op)
            pairs["windows"].append(dict(name=op, begin=job["first"], end=job["last"]))
            pairs["members"].append(dict(name=op, begin=job["before"], end=job["after"]))
        require(trial["jobs"][-1]["bytes"] == stats["staged"], "random write bytes differ")
        devices = member.audit(pairs, OPS, trailing_reads=SAMPLES)
        for job in trial["jobs"]:
            rows.append(summarize(job, [d for d in devices if d["phase"] == job["op"]]))
    cold = records[-1]
    require(cold.keys() == {"matched_sha256", "stats"} and set(cold["matched_sha256"]) == set(MODES)
            and all(re.fullmatch("[0-9a-f]{64}", digest) for digest in cold["matched_sha256"].values()),
            "missing matched readback digests")
    check_stats(cold["stats"], "reopen")
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("records", type=Path)
    args = parser.parse_args()
    try:
        rows = audit(list(archive.records(args.records)))
    except (OSError, KeyError, ValueError, RuntimeError, TypeError, OverflowError) as error:
        parser.error(str(error))
    out = csv.DictWriter(sys.stdout, rows[0].keys(), lineterminator="\n")
    out.writeheader()
    out.writerows(rows)


if __name__ == "__main__":
    main()
