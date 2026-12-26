"""Cross-check the S6 maintenance pair schedules and summarize verified traces."""

import argparse
import csv
import statistics
import sys
import zipfile
from pathlib import Path

import shorafs_maintenance as trace

PROFILES = ("u4f", "u4d", "u4a", "h4d", "h4f", "h4a", "u1d", "h1d")
EXPERIMENTS = ("cache", "editor", "pace", "small-gc", "lead", "scan")


def schedule(experiment):
    """Map unique trace labels to the expected workload and matched run position."""
    trace.check(experiment in EXPERIMENTS, "unknown schedule")
    result = {}
    for profile in ("u4f",) if experiment == "small-gc" else PROFILES:
        if experiment == "cache":
            first = "on" if profile in ("u4d", "h4d", "h4a", "h1d") else "off"
            second = "on" if first == "off" else "off"
            for i, arm in enumerate((first, second, second, first)):
                result[f"{profile}-{i}-{arm}"] = profile, arm, arm, i
            continue
        order = ("off", "on") if profile in ("u4f", "h4a", "h4d") else ("on", "off")
        for cache, arms in zip(order, (("old", "new"), ("new", "old")), strict=True):
            prefix = cache if experiment == "small-gc" else f"{profile}-{cache}"
            for i, arm in enumerate((*arms, *reversed(arms))):
                result[f"{prefix}-{i}-{arm}"] = profile, cache, arm, i
    return result


def validate(experiment, name, rows, expected):
    trace.check(name in expected, f"{name} unexpected trace")
    profile, cache, arm, index = expected.pop(name)
    r = rows[0]
    trace.check((r["hot"], r["writers"], r.get("fair"), r.get("adaptive"), r.get("stage_tree_cache"),
                 r["smoke"]) == (int(profile[0] == "h"), int(profile[1]), int(profile[2] == "f"),
                                 int(profile[2] == "a"), int(cache == "on"), int(experiment == "small-gc")),
                f"{name} wrong workload or edit cache")
    trace.check("worst_request_index" in r, f"{name} missing request details")
    trace.check(("sync_dirty_before" in r) == (experiment in ("pace", "small-gc", "lead", "scan")),
                f"{name} wrong stage instrumentation")
    trace.check((trace.OVERLAP[0] in r) == (experiment == "scan"),
                f"{name} wrong admission instrumentation")
    return profile, cache if experiment != "cache" else "paired", arm, index


def summary(group, runs):
    profile, cache, arm = group
    runs = sorted(runs)
    trace.check(len(runs) == 2 and runs[0][0] + runs[1][0] == 3, "invalid pair positions")
    stats = [s for _, _, s in runs]

    def median(key):
        return round(statistics.median(s[key] for s in stats), 6)

    def total(key):
        return sum(s[key] for s in stats)

    def worst(what):
        _, name, s = max(runs, key=lambda v: v[2][what + "_max_ms"])
        return {what + "_max_ms": s[what + "_max_ms"], what + "_ge_s": total(what + "_ge_s"),
                what + "_trace": name, what + "_batch": s["worst_" + what + "_batch"]}

    record = dict(profile=profile, edit_cache=cache, variant=arm,
                  first_MiB_s=stats[0]["MiB_s"], second_MiB_s=stats[1]["MiB_s"],
                  median_MiB_s=median("MiB_s"), updates=total("updates"),
                  syncs=total("batches"), worst_batch_p99_ms=max(s["worst_batch_p99_ms"] for s in stats),
                  **worst("request"), **worst("sync"),
                  sync_blocking=total("sync_blocking"), worker_resets=total("worker_resets"))
    if "min_sync_threshold_before" in stats[0]:
        record.update(cost_before_batches=total("sync_nonzero_cost_before_batches"),
                      minimum_trigger_bytes=min(s["min_sync_threshold_before"] for s in stats),
                      peak_dirty_bytes=max(s["max_sync_dirty_before"] for s in stats))
    if "worst_request_gate_peer_ms" in stats[0]:
        # Copy the partition of the reported worst request. Peaks of
        # individual categories may belong to different requests.
        slow = next(s for _, name, s in runs if name == record["request_trace"])
        for field in trace.OVERLAP:
            key = field[:-2] + "ms" if field.endswith("_ns") else field
            record[key] = slow[key]
        for field in ("peers", "gate_ms", "guard_ms", "hold_ms"):
            key = "worst_request_" + field
            record[key] = slow[key]
    return record


def compare(experiment, path):
    expected = schedule(experiment)
    groups = {}
    batches = 16 if experiment == "small-gc" else 96
    for filename, rows in trace.traces(path, batches):
        name = Path(filename).stem
        profile, cache, arm, index = validate(experiment, name, rows, expected)
        groups.setdefault((profile, cache, arm), []).append((index, name, trace.metrics(rows)))
    trace.check(not expected, f"missing traces {', '.join(sorted(expected))}")
    return [summary(group, groups[group]) for group in sorted(groups)]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("experiment", choices=EXPERIMENTS)
    parser.add_argument("archive", type=Path)
    args = parser.parse_args()
    try:
        data = compare(args.experiment, args.archive)
    except (ValueError, OSError, OverflowError, csv.Error, zipfile.BadZipFile, RuntimeError) as exc:
        parser.error(str(exc))
    writer = csv.DictWriter(sys.stdout, fieldnames=list(data[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(data)
