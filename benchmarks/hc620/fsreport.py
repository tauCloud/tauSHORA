#!/usr/bin/env python3
"""Replay the HC620 filesystem measurements, including evidence outside fio."""
import argparse
import csv
import json
from pathlib import Path
import re
import sys

import acceptance as a
import fsbench
from dmstats import check_new_cache
from media import require


def read(root, key):
    return json.loads((root / f"{key}.json").read_text())


def healthy_md(info, layout):
    require(info["level"] == layout and info["raid_disks"] == "4" and info["chunk_size"] == "262144"
            and info["metadata_version"] == "1.2" and (layout != "raid10" or info["layout"] == "258"),
            "wrong md geometry")
    if layout != "raid0":
        require(info["degraded"] == "0" and info["sync_action"] == "idle", "md degraded or busy")


def check_dm(root, prefix, layout):
    fresh = read(root, prefix + ".fresh")
    require(len(fresh) == 4 and all(z["free_random"] == 520 and z["free_sequential"] == 51616
                                   for z in fresh), "expected four fresh dm-zoned targets")
    cache = read(root, prefix + ".cache")
    check_new_cache(cache)
    for suffix in ("", "-verify"):
        healthy_md(read(root, prefix + suffix + ".md"), layout)


def dm_activity(before, after, layout):
    for snap in (before, after):
        healthy_md(snap["md"], layout)
        require(snap["cache"]["dirty"] == 0, "dirty writethrough cache")
        require(len(snap["zoned"]) == 4 and all(0 <= z["free_random"] <= 520 and
                0 <= z["free_sequential"] <= 51616 for z in snap["zoned"]), "invalid zone counters")
    keys = ("read_hits", "read_misses", "write_hits", "write_misses", "promotions", "demotions")
    deltas = [after["cache"][k] - before["cache"][k] for k in keys]
    nv = [after["nv"][i] - before["nv"][i] for i in (2, 6)]
    require(min(*deltas, *nv) >= 0, "counter reset during measurement")
    return [*deltas, after["cache"]["used"], min(z["free_random"] for z in after["zoned"]), *nv]


def rows(root, *, native_only=False):
    for layout in a.LAYOUTS:
        for stack in a.STACKS[1:]:
            dm = stack.startswith("dm-")
            if native_only and dm:
                continue
            series = "dm" if dm else "native"
            baseline = read(root, series + ".before")
            require(len(baseline) == 4 and read(root, series + ".after") == baseline, "member errors")
            for rep in a.ROUNDS:
                prefix = f"{layout}-{stack}-{rep}"
                verified = read(root, prefix + ".verified")
                require(verified["ok"] is True and re.fullmatch("[0-9a-f]{64}", verified["sha256"]),
                        f"{prefix} missing reassembly check")
                if dm:
                    check_dm(root, prefix, layout)
                else:
                    for suffix in ("", "-verify"):
                        fsbench.check_queue(layout, stack, read(root, prefix + suffix + ".queue"))
                for op in ("write", "read"):
                    name = prefix + "-" + op
                    result = read(root, "results/" + name)
                    rate, _ = a.sample(result, name, layout, stack, op)
                    job, = result["jobs"]
                    stat = read(root, name + ".stats")
                    require(stat["errors_before"] == stat["errors_after"] == baseline, name + " errors")
                    disks = stat["diskstats_delta"]
                    require(len(disks) == 4 and all(len(d) == 17 for d in disks), "invalid diskstats")
                    totals = [sum(d[i] for d in disks) for i in (2, 6, 13, 15)]
                    amp = round(totals[1] * 512 / a.SIZE, 6) if op == "write" else ""
                    latency = job[op]["lat_ns"]
                    pct = [round(latency["percentile"][f"{p:.6f}"] / 1e6, 6) for p in (50, 95, 99, 99.9)]
                    if dm:
                        memory = ["", ""]
                        cache = dm_activity(read(root, name + ".before"), read(root, name + ".after"), layout)
                    else:
                        mem = read(root, name + ".memory")
                        memory = [mem["VmRSS"], mem["VmHWM"]]
                        cache = [""] * 10
                    yield [layout, stack, rep, op, job[op]["runtime"], round(rate, 4), *pct,
                           round(latency["max"] / 1e6, 6), job["iodepth_level"]["16"], *totals, amp,
                           round(stat["elapsed_ns"] / 1e6, 3), *memory, *cache]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--native-only", action="store_true", help="validate only native XFS and Btrfs")
    args = parser.parse_args()
    try:
        data = list(rows(args.directory, native_only=args.native_only))
    except (OSError, KeyError, ValueError, TypeError, IndexError) as exc:
        parser.error(str(exc))
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(("layout stack rep op runtime_ms MiB_s p50_ms p95_ms p99_ms p999_ms max_ms qd16_pct "
                  "hdd_reads_512 hdd_writes_512 hdd_discards_512 hdd_flushes hdd_write_amplification "
                  "process_ms rss_kib hwm_kib read_hits read_misses write_hits write_misses promotions "
                  "demotions used_cache_blocks min_free_random optane_reads_512 optane_writes_512").split())
    out.writerows(data)


if __name__ == "__main__":
    main()
