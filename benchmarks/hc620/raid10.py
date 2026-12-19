#!/usr/bin/env python3
"""Replay only the three native RAID10 series, including per-member traffic."""
import argparse
import csv
from pathlib import Path
import re
import sys

import acceptance as a
import fsbench
from fsreport import read
from media import require
import raw


def traffic(stat, baseline):
    require(stat["errors_before"] == stat["errors_after"] == baseline, "member errors")
    disks = stat["diskstats_delta"]
    require(len(disks) == 4 and all(len(d) == 17 for d in disks), "invalid diskstats")
    # Only cumulative sector fields. The in-flight gauge can legitimately decrease.
    require(all(type(d[i]) is int and d[i] >= 0 for d in disks for i in (2, 6)), "sector counter reset")
    return [d[2] for d in disks], [d[6] for d in disks]


def rows(root):
    baseline = read(root, "before")
    require(len(baseline) == 4 and read(root, "after") == baseline, "member errors")
    for stack in ("raw", "xfs", "btrfs"):
        for rep in a.ROUNDS:
            prefix = f"raid10-{stack}-{rep}"
            if stack == "raw":
                raw.check_queue("raid10", read(root, prefix + ".queue"))
                digest = read(root, prefix + ".edges")
                # Each following round checks the previous edges before reset.
                verify = f"raid10-raw-{rep + 1}" if rep < max(a.ROUNDS) else "raid10-verify"
            else:
                verify = prefix + "-verify"
                for case in (prefix, verify):
                    fsbench.check_queue("raid10", stack, read(root, case + ".queue"))
                    require(read(root, case + ".mount")["fs"] == stack, "unexpected filesystem")
                digest = read(root, prefix + ".verified")
                require(digest["ok"] is True, "failed reassembly check")
            require(re.fullmatch("[0-9a-f]{64}", digest["sha256"]), "invalid fingerprint")
            metrics = read(root, prefix + ".metrics")
            require(metrics["native_metrics"]["uring_queues"] == 8, "unexpected member queues")
            reopen = a.number(read(root, verify + ".metrics")["open_ns"], "reopen")
            peak = a.number(metrics["peak_rss_kib"], "peak RSS")
            for op in ("write", "read"):
                name = prefix + "-" + op
                result = read(root, "results/" + name)
                require(result["fio version"] == "fio-3.39", "unexpected fio version")
                template = a.template(name, *a.job("raid10", stack, op))
                require((root / (name + ".fio.in")).read_text() == template, "changed job template")
                rate, _ = a.sample(result, name, "raid10", stack, op)
                job, = result["jobs"]
                lat = job[op]["lat_ns"]
                pct = [a.number(lat["percentile"][f"{p:.6f}"], "latency") for p in (50, 95, 99, 99.9)]
                require(pct == sorted(pct), "invalid latency distribution")
                reads, writes = traffic(read(root, name + ".stats"), baseline)
                amp = round(sum(writes) * 512 / a.SIZE, 6) if op == "write" else ""
                yield ["raid10", stack, rep, op, job[op]["runtime"], round(rate, 6),
                       *(round(x / 1e6, 6) for x in (*pct, lat["max"])), *reads, *writes,
                       amp, peak, round(reopen / 1e6, 3)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    try:
        data = list(rows(args.directory))
    except (OSError, KeyError, ValueError, TypeError, IndexError) as exc:
        parser.error(str(exc))
    out = csv.writer(sys.stdout, lineterminator="\n")
    out.writerow(("layout stack rep op runtime_ms MiB_s p50_ms p95_ms p99_ms p999_ms max_ms "
                  "read0_512 read1_512 read2_512 read3_512 write0_512 write1_512 write2_512 write3_512 "
                  "hdd_write_amplification pair_peak_rss_kib reopen_ms").split())
    out.writerows(data)


if __name__ == "__main__":
    main()
