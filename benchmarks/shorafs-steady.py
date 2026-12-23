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


def check_batch(row, key, end, resets):
    batches = int(row["batches"])
    proactive = int(row["proactive"])
    bg_resets = int(row["proactive_resets"])
    if not (0 < batches <= resets <= 4 * batches and proactive <= bg_resets <= 4 * proactive):
        raise ValueError(f"bad batch counts {key}")
    if not (int(row["gc_calls"]) <= batches - proactive <= resets - bg_resets <= 4 * (batches - proactive)):
        raise ValueError(f"bad foreground counts {key}")
    # At 95% live, reserve half of the slack up to four 2 MiB zones.
    if int(row["reserve"]) != min(int(row["capacity"]) - end, int(row["capacity"]) // 40, 8 * MIB):
        raise ValueError(f"invalid reserve {key}")
    if int(row["loans"]) > 1024 or int(row["borrowed_bytes"]) != int(row["loans"]) * 65536:
        raise ValueError(f"bad loan accounting {key}")
    if int(row["cooled_bytes"]) > 64 * MIB or int(row["cooled_bytes"]) % 65536:
        raise ValueError(f"bad heat accounting {key}")
    if not float(row["wait_p99_us"]) <= float(row["wait_max_us"]) <= float(row["max_us"]):
        raise ValueError(f"bad lock timing {key}")
    if float(row["read_max_us"]) < float(row["read_p99_us"]):
        raise ValueError(f"bad read timing {key}")


def check(rows, backend, zones=40, windows=4, cases=None):
    capacity = 2 * zones * MIB
    live = capacity * 95 // 100
    expected = {(work, mode, seed, window) for work, mode, seed in (jobs(backend) if cases is None else cases)
                for window in range(1, windows + 1)}
    batch = bool(rows and "batches" in rows[0])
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
        if int(row["capacity"]) != capacity or int(row["live"]) != live:
            raise ValueError(f"wrong occupancy {key}")
        if ("batches" in row) != batch or window != written.get(key[:3], (0, 0))[0] + 1:
            raise ValueError(f"mixed formats or out-of-order window {key}")
        end = int(row["written"])
        _, start = written.get(key[:3], (0, live))
        upper_bound = capacity - (1 if batch else 2) * MIB
        if end != start + 64 * MIB - int(row["reclaimed"]) or not live <= end <= upper_bound:
            raise ValueError(f"space accounting mismatch {key}")
        written[key[:3]] = (window, end)
        resets, copied = int(row["resets"]), int(row["copied"])
        if batch:
            check_batch(row, key, end, resets)
        if not (0 if batch else 1) <= int(row["gc_calls"]) <= min(1024, resets):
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
        # The background worker runs on wall time, so the exact victim
        # sequence can legitimately differ across cache modes.
        if not batch and controls.setdefault((work, seed, window), counts) != counts:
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

        if "batches" in measured[0]:
            print(f"  batches {total('batches'):.0f}, proactive resets {total('proactive_resets'):.0f}, "
                  f"borrowed {total('borrowed_bytes') / MIB:.2f} MiB, "
                  f"write lock p99 {mid('wait_p99_us') / 1000:.3f} ms, "
                  f"worst lock wait {max(float(r['wait_max_us']) for r in measured) / 1000:.2f} ms")


def paired(rows, before):
    def trace(data):
        return {(r["workload"], r["seed"], r["window"]): r["hits"] for r in data}
    if trace(rows) != trace(before) or "batches" not in rows[0] or "batches" in before[0]:
        raise ValueError("expected matching old and new disk runs")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("backend", choices=("disk", "ram"))
    parser.add_argument("csv", type=Path)
    parser.add_argument("--run", type=Path, help="benchmark executable, creates a new CSV")
    parser.add_argument("--scratch", type=Path, help="temporary files directory for --run")
    parser.add_argument("--baseline", type=Path, help="previous executable for paired disk runs")
    parser.add_argument("--before", type=Path, help="previous disk CSV to write or verify")
    args = parser.parse_args()
    if args.before and args.backend != "disk":
        parser.error("paired runs require disk mode")
    if bool(args.baseline) != bool(args.run and args.before):
        parser.error("paired runs require --run, --baseline and --before together")
    paths = [args.csv] + ([args.before] if args.before else [])
    if args.run:
        if (not args.scratch or not args.scratch.is_dir() or any(p.exists() for p in paths)
                or len({p.resolve() for p in paths}) != len(paths)):
            parser.error("provide an existing scratch directory and distinct new output paths")
        env = dict(os.environ, TMPDIR=str(args.scratch.resolve()))
        binaries = [args.run, args.baseline]
        results = [[] for _ in paths]
        for i, (work, mode, seed) in enumerate(jobs(args.backend)):
            order = range(len(paths))
            for j in (order if i % 2 else reversed(order)):
                print("Running", binaries[j], work, mode, seed, flush=True)
                cmd = [binaries[j].resolve(), work, mode, str(seed)]
                data = subprocess.check_output(cmd, env=env, text=True)
                results[j].extend(csv.DictReader(io.StringIO(data)))
    else:
        results = []
        for path in paths:
            with path.open() as source:
                results.append(list(csv.DictReader(source)))
    for rows in results:
        check(rows, args.backend)
    if args.before:
        paired(*results)
    for rows, path in zip(results, paths):
        if args.run:
            with path.open("x") as out:
                writer = csv.DictWriter(out, fieldnames=rows[0], lineterminator="\n")
                writer.writeheader()
                writer.writerows(rows)
        print(path)
        summary(rows)


if __name__ == "__main__":
    main()
