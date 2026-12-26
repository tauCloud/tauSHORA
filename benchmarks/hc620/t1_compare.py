#!/usr/bin/env python3
"""Compare a separate instrumented T1 run with the completed S6 baseline."""

import argparse
import csv
from pathlib import Path
import sys
import zlib

import s6archive as archive
import s6effects as effects
from s6guest import require
import s6matrix as matrix
import s6report as report
import t1_windows as t1


def select(rows, layouts):
    return [r for r in rows if r["layout"] in layouts and r["stack"] == t1.T1]


def cells(layouts, baseline, candidate):
    """Compare independent triples, keeping the two historical targets separate."""
    def indexed(data):
        triples = {(r["layout"], r["workload"]): r for r in data}
        expected = {(layout, workload) for layout in layouts for workload in matrix.WORKLOADS}
        require(len(triples) == len(data) and triples.keys() == expected and all(
                r["verified_rounds"] == 3 and r["received"] == 3 and r["fio_version"] == "fio-3.39"
                and r["stack"] == t1.T1 for r in data), "incomplete T1 comparison")
        return triples

    before, after = indexed(baseline), indexed(candidate)
    rows = []
    for layout in layouts:
        for workload in matrix.WORKLOADS:
            old, new = before[layout, workload], after[layout, workload]
            same = ("layout", "workload", "qd", "metric", "rate_rule")
            require(all(old[k] == new[k] for k in same), "different workloads")
            result = {k: new[k] for k in same}
            for label, row in (("base", old), ("candidate", new)):
                for k in ("min_rate", "median_rate", "max_rate", "median_p99_ms", "median_p999_ms",
                          "max_max_ms", "median_post_sync_ms", "max_post_sync_ms"):
                    result[label + "_" + k] = row[k]
                for ref in ("original", "s15"):
                    result[label + "_" + ref + "_rate_ok"] = row[ref + "_rate_ok"]
                    result[label + "_" + ref + "_p99_ok"] = row[ref + "_p99_ok"]
            for name in ("rate", "p99_ms"):
                k = "median_" + name
                result[name + "_change_pct"] = round((new[k] / old[k] - 1) * 100, 4)
            rows.append(result)
    return rows


def intervals(callbacks, members, stripes):
    """Keep per-round peaks and their components on the same callback."""
    def key(row):
        return row["layout"], row["rep"], row["phase"]

    devices = {}
    for row in members:
        devices.setdefault(key(row), []).append(row)
    reads = {key(r): r for r in stripes}
    syncs = {key(r): r for r in callbacks if r["operation"] == "sync"}
    rows = []
    for r in callbacks:
        phase = r["phase"]
        if phase not in matrix.WORKLOADS or r["operation"] == "sync":
            continue
        scope = devices[key(r)]
        stripe, sync = reads[key(r)], syncs.get(key(r))
        # A maximum that the cumulative device counter did not replace
        # has only bounds. Different members can run simultaneously.
        lower = max(m["peak_min_ns"] for m in scope)
        upper = max(m["peak_max_ns"] for m in scope)
        data = [m for m in scope if m["operation"] in ("data_write", "data_fua")]
        result = dict(r, sync_max_ms=sync["total_max_ms"] if sync else None,
                      sync_ge_s=sync["callback_ge_s"] if sync else 0,
                      member_peak_lower_ms=lower / 1e6, member_peak_upper_ms=upper / 1e6,
                      zone_close=sum(m["calls"] for m in scope if m["operation"] == "zone_close"),
                      zone_report=sum(m["calls"] for m in scope if m["operation"] == "zone_report"),
                      data_write_calls=sum(m["calls"] for m in data),
                      data_write_bytes=sum(m["bytes"] for m in data))
        for name in ("member_reads", "cache_hits", "prefetched", "retries", "data_read_calls", "data_read_bytes"):
            result[name] = stripe[name]
        for kind in ("read", "write"):
            result["member_" + kind + "_KiB_per_callback"] = round(
                result["data_" + kind + "_bytes"] / (1024 * r["callbacks"]), 6)
        rows.append(result)
    return rows


def compare(baseline, candidate, *, layouts=t1.LAYOUTS):
    _, baseline_checks, baseline_cells = report.load(baseline, final=True)
    effects.read_cold(baseline / "cold.csv", baseline_checks)
    for r in select(baseline_checks, layouts):
        require(r["workers"] == 4 and r["warm_bytes"] == t1.SIZE and
                r["tier_payload_bytes"] == t1.SLOTS * 4096 and
                r["capacity"] == r["stripe_capacity"] == t1.STAGE and
                not r["append_calls"] and not r["append_batches"], "wrong T1 baseline")
    tables = t1.audit(candidate, layouts=layouts)
    for filename, table in zip(("callbacks", "members", "stripe-reads"), tables, strict=True):
        report._check_csv(candidate / (filename + ".csv"), table)
    jobs, _, verified, complete = archive.ingest(candidate / "evidence.jsonl.gz", candidate / "checks.jsonl.gz")
    _, _, candidate_cells = archive.report_tables("candidate", jobs, verified, complete,
                                                   archive.references(report.ROOT))
    summary = cells(layouts, select(baseline_cells, layouts), select(candidate_cells, layouts))
    return summary, intervals(*tables)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--layout", choices=t1.LAYOUTS, help="compare a single-layout candidate archive")
    parser.add_argument("--intervals", action="store_true", help="show measured candidate phases for each round")
    args = parser.parse_args()
    try:
        summaries, phases = compare(args.baseline, args.candidate,
                                    layouts=(args.layout,) if args.layout else t1.LAYOUTS)
    except (AttributeError, KeyError, IndexError, TypeError, ValueError, OverflowError, OSError,
            EOFError, csv.Error, RuntimeError, zlib.error) as exc:
        parser.error(f"invalid T1 comparison ({type(exc).__name__})")
    data = phases if args.intervals else summaries
    writer = csv.DictWriter(sys.stdout, fieldnames=list(data[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(data)


if __name__ == "__main__":
    main()
