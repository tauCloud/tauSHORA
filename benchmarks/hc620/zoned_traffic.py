"""Summarize Linux member commands per observed FUSE request in the S6 zoned trials."""

import argparse
from collections import defaultdict
import csv
from pathlib import Path
import sys

import s6archive as archive
from s6guest import require
import s6matrix as matrix
import s6member as member
import s6zoned as zoned
import s6zoned_report as report


def traffic(cases, stack=None):
    """Combine counts over the same three repetitions, including each random job's ramp."""
    expected = [case for rep in matrix.ROUNDS for case in zoned.order(rep)
                if stack is None or case[1] == stack]
    apps, devices = report.audit(cases, expected)
    groups = defaultdict(dict)
    windows = defaultdict(list)

    def key(r):
        return r["layout"], r["stack"], r["mode"], r["phase"]

    for row in apps:
        if row["phase"] in matrix.WORKLOADS and row["operation"] in ("read", "write"):
            group = groups[key(row)]
            require(row["rep"] not in group and row["callbacks"] > 0, "missing or duplicate callback interval")
            group[row["rep"]] = row["callbacks"]
    for row in devices:
        if row["phase"] in matrix.WORKLOADS:
            windows[key(row)].append(row)
    require(groups.keys() == windows.keys(), "missing application or member window")
    result = []
    for group, reps in sorted(groups.items()):
        layout, tier, mode, phase = group
        require(sorted(reps) == list(matrix.ROUNDS), "incomplete repetitions")
        samples = windows[group]
        require(len(samples) == len(matrix.ROUNDS) * 4 * len(member.OPS), "incomplete device intervals")
        requests = sum(reps.values())
        counts = {op: sum(x["calls"] for x in samples if x["operation"] == op) for op in member.OPS}
        totals = {op + "_bytes": sum(x["bytes"] for x in samples if x["operation"] == op)
                  for op in member.TRANSFERS}
        # Member intervals contain foreground and background activity.
        # They can overlap in time, so avoid summing them into a wall latency.
        result.append(dict(layout=layout, stack=tier, mode=mode, phase=phase, callbacks=requests,
                           close_per_1k=round(1000 * counts["zone_close"] / requests, 6),
                           report_per_1k=round(1000 * counts["zone_report"] / requests, 6),
                           read_per_1k=round(1000 * counts["data_read"] / requests, 6),
                           write_per_1k=round(1000 * (counts["data_write"] + counts["data_fua"]) / requests, 6),
                           **counts, **totals))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("--stack", choices=("shorafs-hdd", "shorafs-t1"),
                        help="expect an archive containing only the selected stack")
    args = parser.parse_args()
    try:
        rows = traffic(list(archive.records(args.input)), args.stack)
    except (OSError, KeyError, IndexError, TypeError, ValueError, RuntimeError, OverflowError, AttributeError) as exc:
        parser.error(f"invalid Linux traffic archive ({type(exc).__name__})")
    writer = csv.DictWriter(sys.stdout, fieldnames=list(rows[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(rows)


if __name__ == "__main__":
    main()
