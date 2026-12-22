#!/usr/bin/env python3
"""Run or verify the S4 file-backed 95% steady workload."""
import argparse
import csv
import io
import math
import os
from pathlib import Path
from statistics import median
import subprocess

MIB = 1024 * 1024
SEEDS = range(51001, 51004)


def jobs(backend):
    for workload in ("hot", "uniform"):
        for i, seed in enumerate(SEEDS):
            modes = ["auto"] if backend == "disk" else ["off", "auto", "pin"]
            for mode in modes[i:] + modes[:i]:
                yield workload, mode, seed


def check(rows, backend):
    expected = {(work, mode, seed, window) for work, mode, seed in jobs(backend)
                for window in range(1, 5)}
    written = {}
    controls = {}
    recovery = {}
    for row in rows:
        work, mode = row["workload"], row["cache"]
        seed, window = int(row["seed"]), int(row["window"])
        key = (work, mode, seed, window)
        if key not in expected:
            raise ValueError(f"unexpected or duplicate window {key}")
        expected.remove(key)
        for k, value in row.items():
            if k not in ("cache", "workload") and (not math.isfinite(float(value)) or float(value) < 0):
                raise ValueError(f"invalid metric {key} {k}")
        if int(row["capacity"]) != 80 * MIB or int(row["live"]) != 76 * MIB:
            raise ValueError(f"wrong occupancy {key}")
        end = int(row["written"])
        start = written.get(key[:3], 76 * MIB)
        if end != start + 64 * MIB - int(row["reclaimed"]) or not 76 * MIB <= end <= 78 * MIB:
            raise ValueError(f"space accounting mismatch {key}")
        written[key[:3]] = end
        resets, copied = int(row["resets"]), int(row["copied"])
        if not 0 < int(row["gc_calls"]) <= min(1024, resets):
            raise ValueError(f"missing GC work {key}")
        if copied + int(row["reclaimed"]) > resets * 2 * MIB or copied > int(row["packs"]) * MIB:
            raise ValueError(f"impossible relocation count {key}")
        if not math.isclose(float(row["logical_wa"]), 1 + copied / (64 * MIB), rel_tol=1e-5):
            raise ValueError(f"write amplification mismatch {key}")
        if not math.isclose(float(row["write_mib_s"]) * float(row["seconds"]), 64, rel_tol=1e-5):
            raise ValueError(f"throughput mismatch {key}")
        if not 0 < float(row["p50_us"]) <= float(row["p99_us"]) <= float(row["max_us"]):
            raise ValueError(f"invalid write latency {key}")
        gc_us = sum(int(row[k]) for k in ("gc_move_us", "gc_flush_us", "gc_reset_us"))
        if not 0 < gc_us <= float(row["seconds"]) * 1e6 * 1.00001:
            raise ValueError(f"invalid GC time {key}")
        outcome = (float(row["reopen_ms"]), int(row["peak_kib"]))
        if min(outcome) <= 0 or recovery.setdefault(key[:3], outcome) != outcome:
            raise ValueError(f"inconsistent recovery metrics {key}")
        hits = int(row["hits"])
        if not 0 <= hits <= 1024 or (mode == "off" and hits) or (mode == "pin" and hits != 1024):
            raise ValueError(f"bad cache count {key}")
        counts = tuple(row[k] for k in ("resets", "gc_calls", "copied", "reclaimed", "packs"))
        if controls.setdefault((work, seed, window), counts) != counts:
            raise ValueError(f"GC work changed between controls {key}")
    if expected:
        raise ValueError(f"missing {len(expected)} windows")


def summary(rows):
    for work, mode in sorted({(r["workload"], r["cache"]) for r in rows}):
        measured = [r for r in rows if r["workload"] == work and r["cache"] == mode and int(r["window"]) > 1]
        rates = [192 / sum(float(r["seconds"]) for r in measured if int(r["seed"]) == seed) for seed in SEEDS]

        def total(k):
            return sum(float(r[k]) for r in measured)

        def mid(k):
            return median(float(r[k]) for r in measured)

        print(f"{work:7} {mode:4} {median(rates):.2f} MiB/s [{min(rates):.2f}, {max(rates):.2f}] "
              f"write p99 {mid('p99_us')/1000:.3f} ms, max {max(float(r['max_us']) for r in measured)/1000:.2f} ms, "
              f"ordinary/GC p99 {mid('normal_p99_us')/1000:.3f}/{mid('gc_p99_us')/1000:.3f} ms, "
              f"read p99 {mid('read_p99_us'):.2f} us, hits {total('hits') / (1024*len(measured)):.2%}, "
              f"WA {1 + total('copied')/(len(measured)*64*MIB):.3f}, resets {int(total('resets'))}, "
              f"GC move/flush/reset fractions "
              + "/".join(f"{total(k)/1e6/total('seconds'):.2%}" for k in ("gc_move_us", "gc_flush_us", "gc_reset_us")))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("backend", choices=("disk", "ram"))
    parser.add_argument("csv", type=Path)
    parser.add_argument("--run", type=Path, help="benchmark executable, creates a new CSV")
    parser.add_argument("--scratch", type=Path, help="temporary files directory for --run")
    args = parser.parse_args()
    if args.run:
        if not args.scratch or not args.scratch.is_dir() or args.csv.exists():
            parser.error("provide an existing scratch directory and a new CSV path")
        env = dict(os.environ, TMPDIR=str(args.scratch.resolve()))
        rows = []
        for work, mode, seed in jobs(args.backend):
            print("Running", work, mode, seed, flush=True)
            data = subprocess.check_output([args.run.resolve(), work, mode, str(seed)], env=env, text=True)
            rows.extend(csv.DictReader(io.StringIO(data)))
        check(rows, args.backend)
        with args.csv.open("x") as out:
            writer = csv.DictWriter(out, fieldnames=rows[0], lineterminator="\n")
            writer.writeheader()
            writer.writerows(rows)
    else:
        with args.csv.open() as source:
            rows = list(csv.DictReader(source))
        check(rows, args.backend)
    summary(rows)


if __name__ == "__main__":
    main()
