#!/usr/bin/env python3
"""Validate an HC620 soak trace and pool request latency by workload."""
import argparse
import csv
import gzip
import io
import json
from pathlib import Path
import runpy

soak = runpy.run_path(str(Path(__file__).with_name("shorafs-soak.py")))
require, MIB = soak["require"], soak["MIB"]
DIGEST = "95a7de7aecf761f46ea7f6229b9c828cc263ad560496d1934841da58e59be51e"


def validate(trace, phases):
    require(trace["policy"] in ("sliced", "assisted", "reserve"), "unknown policy")
    require(len(trace["sequence"]) == 2 and trace["sequence"][1] > trace["sequence"][0], "unchanged sequence")
    require(trace["volume"] == "j95" and trace["remount"] == DIGEST, "reopened payload")
    require(trace["groups"] >= 2 and len(phases) >= 12 * trace["groups"], "incomplete workload")
    elapsed = index = staged = bypass = syncs = 0
    last = trace["initial"]

    def occupancy(s):
        require(s["live"] == 19 * 1024 * MIB and s["volume"] == 20 * 1024 * MIB
                and s["live"] <= s["written"] <= s["volume"]
                and 0 <= s["reserve"] <= s["volume"] - s["written"], "95% live space")

    occupancy(last)
    for group in range(trace["groups"]):
        final = group == trace["groups"] - 1
        require(final == (elapsed >= soak["DURATION_NS"]), "duration or restore")
        for name, size, offsets, batch, turn in soak["layout"](group, final):
            require(index < len(phases), "missing phase")
            p = phases[index]
            index += 1
            require((p["group"], p["final"], p["name"], p["size"], p["turn"])
                    == (group, final, name, size, turn), "wrong phase")
            writes, barriers = p["calls"], p["syncs"]
            require(len(writes) == len(offsets) and len(barriers) == len(offsets) // batch, "missing samples")
            require(min(writes) > 0 and min(barriers) > 0 and sum(writes) + sum(barriers) <= p["elapsed"], "clock")
            space = p["space"]
            occupancy(space)
            require(all(space[k] >= last[k] for k in ("relocated", "reclaimed", "resets")), "GC regression")
            last = space
            elapsed += p["elapsed"]
            syncs += len(barriers)
            if name == "stream":
                bypass += len(writes) * size
            else:
                staged += len(writes) * size
    require(index == len(phases), "extra phase")
    c = trace["counters"]
    require(c["capacity"] == 512 * MIB and 0 < c["peak"] <= c["capacity"], "capacity")
    require(4 * MIB <= c["threshold"] <= 8 * MIB and c["cost_ns_per_mib"] > 0, "drain feedback")
    require(c["staged"] == staged == c["replaced"] + c["drained"]
            and 0 <= c["proactive_bytes"] <= c["drained"], "staging accounting")
    require(c["bypass"] == c["bypass_overwrites"] == c["overwrite_bytes"] == bypass
            and 0 < c["overwrite_batches"] < c["overwrite_calls"] == bypass // soak["work"]["STREAM"],
            "pipeline accounting")
    require(c["syncs"] == syncs + 1, "final sync")
    require(not any(c[k] for k in ("dirty", "failures", "tier_errors", "tier_corrupt")), "cache errors")
    require(c["resets"] >= last["resets"] > 0 and c["relocated"] >= last["relocated"]
            and c["gc_slices"] >= c["gc_yields"] > 0, "incremental collection")
    if trace["policy"] == "assisted":
        require(0 < c["gc_assists"] <= c["gc_slices"], "no foreground assistance")
    if trace["policy"] == "reserve":
        for key in ("gc_early_slices", "gc_partial_slices", "gc_assists"):
            require(0 <= c[key] <= c["gc_slices"], "invalid turn count")
        require(0 <= c["gc_partial_loans"] <= c["gc_loans"], "invalid loan count")
        require(c["gc_loans"] * 4096 <= c["gc_borrowed_bytes"] <= c["gc_loans"] * 8 * MIB,
                "invalid loan size")
        require(0 <= c["gc_sync_blocking"] <= c["gc_blocking"], "invalid sync fallback count")
        request, free, tail, moved = (c["gc_blocking_" + k] for k in ("request", "free", "tail", "moved"))
        if c["gc_blocking"]:
            require(0 < request <= 8 * MIB and 0 <= tail <= min(free, 512 * MIB)
                    and 0 <= moved <= 512 * MIB, "invalid slowest fallback")
        else:
            require(request == free == tail == moved == 0, "unexpected fallback details")
    require(0 < c["gc_read_us"] and 0 < c["gc_publish_us"]
            and c["gc_read_us"] + c["gc_publish_us"] <= c["gc_move_us"], "relocation times")
    require(0 < c["gc_slice_max_us"] and c["gc_blocking"] >= 0
            and (c["gc_blocking_max_us"] > 0) == (c["gc_blocking"] > 0), "collection counters")
    require(0 < c["max_drain_ns"] <= c["drain_ns"] and 0 < c["max_barrier_ns"] <= c["barrier_ns"],
            "sync times")
    devices = trace["io"]
    require(len(devices) == 5 and all(len(d) == 4 and min(d) >= 0 and d[2] and d[3] for d in devices),
            "device I/O")
    require(devices[-1][1] * 512 >= c["drained"] and devices[-1][3] * 512 >= staged, "scratch I/O")


def summary(trace, phases):
    validate(trace, phases)
    out = io.StringIO()
    writer = csv.writer(out, lineterminator="\n")
    writer.writerow(["window", "workload", "MiB", "elapsed_ns", "MiB_s", "writes", "p50_us", "p99_us",
                     "p999_us", "max_us", "writes_1s", "syncs", "sync_p50_us", "sync_p99_us", "sync_max_us",
                     "syncs_1s"])
    windows = [("first4", phases[:12])]
    # The sliced run finished 45 ordinary groups before its restore.
    # Only compare the same sequence of writes on a long enough run.
    if trace["groups"] > 45:
        windows.append(("first45groups", [p for p in phases if p["group"] < 45]))
    windows.append(("all", phases))
    for label, window in windows:
        for name in dict.fromkeys(p["name"] for p in window):
            sample = [p for p in window if p["name"] == name]
            writes = sorted(t for p in sample for t in p["calls"])
            syncs = sorted(t for p in sample for t in p["syncs"])
            elapsed = sum(p["elapsed"] for p in sample)
            mib = len(writes) * sample[0]["size"] // MIB

            def stats(values, ranks):
                return [values[(q * len(values) - 1) // 1000] / 1000 for q in ranks]

            writer.writerow([label, name, mib, elapsed, round(mib * 1e9 / elapsed, 3), len(writes),
                             *stats(writes, [500, 990, 999, 1000]), sum(t >= 10**9 for t in writes),
                             len(syncs), *stats(syncs, [500, 990, 1000]), sum(t >= 10**9 for t in syncs)])
    return out.getvalue()


def read_trace(path):
    with gzip.open(path, "rt", encoding="utf-8") as stream:
        return json.loads(next(stream)), list(map(json.loads, stream))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--verify", type=Path)
    args = parser.parse_args()
    result = summary(*read_trace(args.trace))
    if args.verify:
        require(result == args.verify.read_text(), "report mismatch")
    print(result, end="")
