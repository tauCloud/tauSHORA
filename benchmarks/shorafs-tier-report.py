#!/usr/bin/env python3
"""Verify the shoraFS T1 matrix and pool individual call times by mode."""
import argparse
import csv
import io
import json
from pathlib import Path
import runpy

bench = runpy.run_path(str(Path(__file__).with_name("shorafs-tiers.py")))
require = bench["require"]
MIB = bench["MIB"]
MODES = ("hdd", "read", "rw")


def validate(rows):
    order = [(1, m) for m in MODES] + [(2, m) for m in reversed(MODES)]
    require([(r["trial"], r["mode"]) for r in rows] == order, "missing or reordered run")
    optimized = "append_batches" in rows[0]["counters"]
    for r in rows:
        bench["check"](r)
        require(r["remount"] == r["sha256"], "HDD-only reopen mismatch")
        s = r["counters"]
        require(not any(s[k] for k in ("dirty", "failures", "tier_errors", "tier_corrupt")), "dirty or failed")
        require(s["tier_hits"] <= 512, "too many hot reads")
        require((r["mode"] != "hdd") == bool(s["tier_hits"]), "wrong read path")
        require(len(r["io"]) == 5 and all(len(d) == 4 and min(d) >= 0 for d in r["io"]), "device I/O")
        require(all(d[1] and d[3] for d in r["io"][:4]), "missing HDD I/O")
        if r["mode"] != "hdd":
            require(s["tier_writes"] and r["io"][4][1] and r["io"][4][3], "missing clean tier activity")
        require(("append_batches" in s) == optimized, "mixed policies")
        if optimized:
            require(s["append_calls"] == 512 and 64 <= s["append_batches"] < 512
                    and s["append_bytes"] == 64 * MIB, "append batching")
            sync_count = sum(len(p["syncs"]) for p in r["results"].values())
            require(s["syncs"] == sync_count + 1, "expected one final unmount sync")
            for kind in ("drain_ns", "barrier_ns"):
                require(0 < s["max_" + kind] <= s[kind] <= s["syncs"] * s["max_" + kind], "sync timings")
            require(s["bypass_overwrites"] == (32 * MIB if r["mode"] == "rw" else 0), "overwrite policy")
            require(0 <= s["filled"] * 3 <= s["drained"] and s["filled"] % 4096 == 0, "gap budget")
        if r["mode"] == "rw":
            staged = (8 if optimized else 40) * MIB
            require(s["staged"] == staged == s["replaced"] + s["drained"], "staging balance")
            require(s["bypass"] == 104 * MIB - staged and 0 < s["peak"] <= 512 * 1024, "dispatch")
            require(0 < s["proactive"] <= s["runs"] - s["pressure"], "worker runs")
        else:
            require(not any(s[k] for k in ("bypass", "staged", "peak", "drained", "runs")), "unexpected staging")


def summary(rows):
    validate(rows)
    out = io.StringIO()
    writer = csv.writer(out, lineterminator="\n")
    writer.writerow(["mode", "workload", "calls", "bytes_per_call", "elapsed_ns", "MiB_s", "IOPS", "p50_us",
                     "p99_us", "max_us", "sync_calls", "sync_total_us", "sync_max_us", "stalls_1s"])
    for name, size, _, _ in bench["plan"]():
        for mode in MODES:
            phases = [r["results"][name] for r in rows if r["mode"] == mode]
            calls = sorted(t for p in phases for t in p["samples"])
            sync = [t for p in phases for t in p["syncs"]]
            elapsed = sum(p["elapsed"] for p in phases)
            n = len(calls)
            iops = n * 1e9 / elapsed
            writer.writerow([mode, name, n, size, elapsed, round(iops * size / MIB, 3), round(iops, 2),
                             calls[(n - 1) // 2] / 1000, calls[(99 * n - 1) // 100] / 1000, calls[-1] / 1000,
                             len(sync), sum(sync) / 1000, max(sync, default=0) / 1000,
                             sum(t >= 10**9 for t in calls + sync)])
    return out.getvalue()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("matrix", type=Path)
    parser.add_argument("--verify", type=Path)
    args = parser.parse_args()
    table = summary([json.loads(line) for line in args.matrix.read_text().splitlines()])
    if args.verify:
        require(args.verify.read_text() == table, "published summary differs from traces")
    print(table, end="")
