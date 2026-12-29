#!/usr/bin/env python3
"""Compare verified S6 file workload JSON Lines against a named baseline."""

import argparse
import csv
import json
from pathlib import Path
import re
from statistics import median
import sys

import s6archive as archive
from s6files import FULL, ROUNDS, SMOKE, plan, require, settings, summary, token


def same(actual, expected):
    # JSON distinguishes true from 1, unlike Python dictionary equality.
    return json.dumps(actual, sort_keys=True, allow_nan=False) == json.dumps(expected, sort_keys=True, allow_nan=False)


def validate(run):
    require(set(run) == {"label", "settings", "rep", "run_id", "verified", "jobs"} and run["verified"] is True,
            "incomplete or unverified run")
    token(run["label"])
    require(type(run["rep"]) is int and run["rep"] in ROUNDS and re.fullmatch("[0-9a-f]{32}", run["run_id"]),
            "invalid repetition or run ID")
    options = run["settings"]
    p = SMOKE if options["smoke"] else FULL
    expected = settings(p, options["series"])
    # Replay need not use the measurement host.
    for key in ("kernel", "python"):
        require(isinstance(options[key], str) and options[key], f"missing {key}")
        expected[key] = options[key]
    require(same(options, expected), "unexpected settings")
    jobs = run["jobs"]
    require(set(jobs) == {name for name, _, _ in plan(p)}, "wrong workload set")
    for name, count, size in plan(p):
        row = jobs[name]
        computed = summary(p, name, count, size, row["elapsed_ns"], row["samples_ns"])
        require(same(row, computed), f"inconsistent summary for {name}")
        if name.startswith("writer-"):
            require(row["elapsed_ns"] == jobs[name.replace("writer-", "mixed-")]["elapsed_ns"],
                    "mixed streams need the same elapsed time")


def metrics(reps, name):
    rows = [jobs[name] for jobs in reps.values()]
    rates = "MiB_s" if name.startswith("mixed-") else "ops_s"
    return dict(rate=median(r[rates] for r in rows), p50_ms=median(r["p50_ns"] for r in rows) / 1e6,
                p99_ms=median(r["p99_ns"] for r in rows) / 1e6, max_ms=max(r["max_ns"] for r in rows) / 1e6)


def compare(runs, baseline):
    groups, seen = {}, set()
    common = None
    for run in runs:
        validate(run)
        common = common or run["settings"]
        require(same(common, run["settings"]), "mismatched settings")
        reps = groups.setdefault(run["label"], {})
        require(run["rep"] not in reps and run["run_id"] not in seen, "duplicate repetition or run")
        seen.add(run["run_id"])
        reps[run["rep"]] = run["jobs"]

    require(baseline in groups and len(groups) >= 2, "need the baseline and another label")
    control = groups.pop(baseline)
    require(all(reps.keys() == control.keys() for reps in groups.values()), "unpaired repetitions")
    for label, reps in sorted(groups.items()):
        for name, _, _ in plan(SMOKE if common["smoke"] else FULL):
            base, trial = metrics(control, name), metrics(reps, name)
            result = "smoke" if common["smoke"] else "preview"
            if not common["smoke"] and len(reps) == len(ROUNDS):
                better = trial["rate"] > base["rate"] and trial["p99_ms"] <= base["p99_ms"]
                result = "win" if better else "miss"
            row = dict(series=common["series"], baseline=baseline, label=label, repetitions=len(reps),
                       workload=name, unit="MiB/s" if name.startswith("mixed-") else "ops/s", result=result)
            for key, value in trial.items():
                row[f"base_{key}"] = base[key]
                row[key] = value
                row[f"{key}_ratio"] = value / base[key]
            yield row


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", type=Path, nargs="+")
    parser.add_argument("--baseline", required=True)
    args = parser.parse_args()
    try:
        runs = (run for path in args.inputs for run in archive.records(path))
        rows = list(compare(runs, args.baseline))
    except (OSError, ValueError, TypeError, KeyError) as error:
        parser.error(str(error))
    out = csv.DictWriter(sys.stdout, rows[0].keys(), lineterminator="\n")
    out.writeheader()
    out.writerows(rows)
