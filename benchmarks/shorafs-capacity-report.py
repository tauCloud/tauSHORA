#!/usr/bin/env python3
"""Check capacity and high-fill traces, then pool calls by workload."""
import argparse
import csv
import io
import json
from pathlib import Path
import runpy

bench = runpy.run_path(str(Path(__file__).with_name("shorafs-capacity.py")))
require, MIB = bench["require"], bench["MIB"]


def validate(row):
    high = row["high"]
    phases = row["phases"]
    plan = list(bench["plan"](high))
    revised = row["policy"] == "revised"
    if high and revised:
        plan = plan[1:]
    require(len(phases) == len(plan), "missing phase")
    require(row["volume"] == ("j95" if high else "j" + str(row["capacity"])), "volume ID")
    staged = bypass = 0
    last_resets = 0
    for p, (name, size, offsets, batch, turn) in zip(phases, plan):
        require((p["name"], p["turn"], p["size"]) == (name, turn, size), "wrong workload")
        calls, syncs = p["calls"], p["syncs"]
        require(len(calls) == len(offsets) and len(syncs) == len(offsets) // batch, "sample count")
        require(min(calls) > 0 and min(syncs) > 0 and sum(calls) + sum(syncs) <= p["elapsed"], "clock")
        s = p["space"]
        require(s["volume"] == (20 if high else 3) * 1024 * MIB, "volume size")
        require(s["live"] == (19 * 1024 if high else 1280 if revised else 640) * MIB, "live occupancy")
        require(s["live"] <= s["written"] <= s["volume"] and s["resets"] >= last_resets, "zone accounting")
        last_resets = s["resets"]
        if size > 65536:
            bypass += size * len(calls)
        else:
            staged += size * len(calls)
    require(not high or last_resets, "no high-fill reclamation")
    c = row["counters"]
    require(c["resets"] >= last_resets and c["relocated"] >= phases[-1]["space"]["relocated"], "GC totals")
    require(c["bypass_overwrites"] == (bench["HOT"] * bench["ROUNDS"] if high else 0), "stream path")
    require(c["capacity"] == row["capacity"] * MIB and 0 < c["peak"] <= c["capacity"], "scratch capacity")
    require(c["bypass"] == bypass and c["staged"] == staged == c["drained"] + c["replaced"], "dispatch")
    require(0 < c["slot_writes"] <= staged // 4096 and c["slot_reads"] > 0, "scratch I/O")
    require(0 <= c["proactive_bytes"] <= c["drained"] and c["proactive"] <= c["runs"], "worker")
    if high and revised:
        require(c["append_bytes"] == c["append_batches"] == c["append_calls"] == 0, "unexpected refill")
    else:
        require(c["pipelined"] > 0 and c["append_bytes"] == len(phases[0]["calls"]) * bench["STREAM"], "pipeline")
        require(0 < c["append_batches"] < c["append_calls"] == len(phases[0]["calls"]), "batching")
    if revised:
        if high:
            require(c["pipelined"] > 0 and c["overwrite_bytes"] == c["bypass_overwrites"] and
                    0 < c["overwrite_batches"] < c["overwrite_calls"] == c["overwrite_bytes"] // bench["STREAM"],
                    "overwrite pipeline")
            require(c["gc_move_us"] > 0 and c["gc_barrier_us"] >= 0 and c["gc_reset_us"] >= 0 and
                    (c["relocated"] == 0 or c["gc_publications"] > 0), "GC timings")
        require(0 < c["packed_runs"] <= c["runs"] and c["packed_ranges"] >= 2 * c["packed_runs"], "packing")
    require(not any(c[k] for k in ("dirty", "failures", "tier_errors", "tier_corrupt")), "dirty or failed")
    require(c["syncs"] == 1 + sum(len(p["syncs"]) for p in phases), "unmount sync")
    for field in ("drain_ns", "barrier_ns"):
        require(0 < c["max_" + field] <= c[field] <= c["syncs"] * c["max_" + field], "sync components")
    # RAID10 writes both copies, but a particular mirror may serve no reads.
    devices = row["io"]
    require(len(devices) == 5 and all(len(d) == 4 and min(d) >= 0 and bool(d[0]) == bool(d[1])
                                      and d[2] and d[3] for d in devices),
            "missing device I/O")
    require(sum(d[1] for d in devices[:4]) * 512 >= c["relocated"], "missing evacuation reads")
    require(devices[4][1] * 512 >= c["drained"] and devices[4][3] * 512 >= staged, "missing stage I/O")
    require(len(row["remount"]) == 64 and int(row["remount"], 16) > 0, "reopen digest")


def summary(rows):
    expected = [(False, m) for m in bench["CAPACITIES"]] + [(True, 512)]
    require(len({r["policy"] for r in rows}) == 1 and rows[0]["policy"] in ("initial", "revised"), "policy")
    require([(r["high"], r["capacity"]) for r in rows] == expected, "capacity matrix")
    require(len({r["remount"] for r in rows[:-1]}) == 1, "inconsistent reopened content")
    out = io.StringIO()
    writer = csv.writer(out, lineterminator="\n")
    writer.writerow(["volume", "stage_MiB", "phase", "writes", "write_bytes", "elapsed_ns", "MiB_s", "IOPS",
                     "p50_us", "p99_us", "p999_us", "max_us", "syncs", "sync_total_us", "sync_max_us",
                     "write_stalls_1s", "sync_stalls_1s"])
    for row in rows:
        validate(row)
        for name in dict.fromkeys(p["name"] for p in row["phases"]):
            phases = [p for p in row["phases"] if p["name"] == name]
            calls = sorted(t for p in phases for t in p["calls"])
            syncs = [t for p in phases for t in p["syncs"]]
            elapsed = sum(p["elapsed"] for p in phases)
            n = len(calls)
            size = phases[0]["size"]
            iops = n * 1e9 / elapsed
            writer.writerow([row["volume"], row["capacity"], name, n, size, elapsed, round(iops * size / MIB, 3),
                             round(iops, 2), *[calls[(q*n-1)//1000] / 1000 for q in (500, 990, 999, 1000)],
                             len(syncs), sum(syncs) / 1000, max(syncs) / 1000,
                             sum(t >= 10**9 for t in calls), sum(t >= 10**9 for t in syncs)])
    return out.getvalue()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--verify", type=Path)
    args = parser.parse_args()
    result = summary([json.loads(line) for line in args.trace.read_text().splitlines()])
    if args.verify:
        require(result == args.verify.read_text(), "published table differs from call times")
    print(result, end="")
