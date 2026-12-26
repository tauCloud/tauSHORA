"""Validate and summarize the fixed 95% Format 3 simulation from its per-window CSV."""

import argparse
import csv
import itertools
import math
from pathlib import Path

MIB = 1 << 20
CAPACITY = {"raid0": 20, "raid10": 10, "raid5": 15, "raid6": 10}
PHASES = {"write": "writes", "sync": "syncs", "maint": "maintenance", "batch": "batches"}
COUNTERS = """resets relocated_bytes blocking_gc staged_bytes drained_bytes replaced_bytes
packed_runs stripe_stage_writes split_hits split_misses payload_read_bytes replayed_bytes""".split()
COLUMNS = ["layout", "stage", "split", "window", "capacity", "live", "seconds", "host_MiB_s"]
for phase, count in PHASES.items():
    COLUMNS.extend([count, phase + "_p99_us", phase + "_max_us", phase + "_ge_1s"])
COLUMNS.extend(COUNTERS)


def check(ok, reason):
    if not ok:
        raise ValueError(reason)


def window(raw, expected):
    check(len(raw) == len(COLUMNS), "wrong column count")
    row = dict(zip(COLUMNS, raw))
    layout, stage, split, index = expected
    for field in COLUMNS[1:]:
        real = field in ("seconds", "host_MiB_s") or field.endswith("_us")
        value = (float if real else int)(row[field])
        check(math.isfinite(value) and value >= 0, "invalid " + field)
        row[field] = value
    check(tuple(row[k] for k in COLUMNS[:4]) == expected, "missing, duplicate or reordered window")
    check(row["capacity"] == CAPACITY[layout] * MIB and row["live"] * 100 == row["capacity"] * 95
          and row["replayed_bytes"] == row["live"], "incomplete 95% recovery")
    check(row["seconds"] > 0 and math.isclose(row["host_MiB_s"], 4 / row["seconds"], rel_tol=1e-8),
          "inconsistent throughput")
    for name, field in PHASES.items():
        maximum = row[name + "_max_us"]
        slow = row[name + "_ge_1s"]
        check(row[field] == (1024 if name == "write" else 128), "wrong request count")
        check(0 < row[name + "_p99_us"] <= maximum <= row["batch_max_us"], "inconsistent latency")
        check(slow <= row[field] and bool(slow) == (maximum >= 1e6), "inconsistent stall count")
    check(row["relocated_bytes"] > 0 and row["resets"] > 0, "no GC")
    check(row["staged_bytes"] == row["drained_bytes"] + row["replaced_bytes"] == stage * 4 * MIB,
          "unbalanced writeback")
    check(bool(row["stripe_stage_writes"]) == bool(row["packed_runs"]) == bool(stage), "wrong stage mode")
    check(bool(row["split_hits"]) == bool(split) and (split or not row["split_misses"]), "wrong split mode")
    return row


def read(path):
    expected = itertools.product(CAPACITY, (0, 1), (0, 1), range(1, 7))
    with path.open(newline="", encoding="utf8") as src:
        records = csv.reader(src, strict=True)
        check(next(records, None) == COLUMNS, "unexpected CSV header")
        return [window(row, key) for row, key in zip(records, expected, strict=True)]


def summarize(rows):
    for key, group in itertools.groupby(rows, lambda r: (r["layout"], r["stage"], r["split"])):
        data = list(group)
        rate = 24 / sum(r["seconds"] for r in data)
        latencies = [" / ".join(f'{max(r[p + "_" + stat + "_us"] for r in data) / 1000:.3f}'
                                for stat in ("p99", "max")) for p in ("write", "sync", "batch")]
        values = [key[0].upper(), str(key[1]), str(key[2]), f"{rate:.2f}", *latencies,
                  str(sum(r["resets"] for r in data)),
                  *(f'{sum(r[k] for r in data) / MIB:.1f}' for k in ("relocated_bytes", "payload_read_bytes"))]
        yield "| " + " | ".join(values) + " |"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=Path)
    args = parser.parse_args()
    try:
        rows = read(args.csv)
    except (OSError, ValueError, OverflowError, csv.Error) as exc:
        parser.error(str(exc))
    print(*summarize(rows), sep="\n")
    for k in ("writes", "syncs", *COUNTERS):
        print(k, sum(r[k] for r in rows))
    for k in PHASES:
        print(k, "max_ms", max(r[k + "_max_us"] for r in rows) / 1000,
              "ge_1s", sum(r[k + "_ge_1s"] for r in rows))


if __name__ == "__main__":
    main()
