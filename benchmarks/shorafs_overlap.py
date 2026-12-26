"""Validate and summarize the paired S6 delayed-member append experiment."""

import argparse
import csv
from pathlib import Path
from statistics import median
import sys

MIB = 1 << 20
FIELDS = """rep variant layout window_MiB delay_us_per_MiB callers MiB tickets closes member_bytes
journal peak elapsed_ns lock_wait_ns hold_ns write_cpu_ns max_hold_ns max_wait_and_hold_ns other_ns
encode_ns submit_ns data_crc_ns prefetch_ns wait_reap_ns close_ns busy_ns device_ns overlap_ns
reap_device_ns sync_ns cold_bytes""".split()
MEASURES = """encode_ns submit_ns data_crc_ns overlap_ns wait_reap_ns reap_device_ns hold_ns lock_wait_ns
max_wait_and_hold_ns max_hold_ns write_cpu_ns sync_ns effective wall_effective""".split()
EFFECTS = ("elapsed_ns", "write_cpu_ns", "including_sync_ns")
DATA_MEMBERS = {"raid0": 4, "raid10": 2, "raid5": 3, "raid6": 2}
CASES = {(layout, w, delay, 4) for layout, windows in (("raid10", (0, 4, 8)), ("raid5", (0, 6)))
         for w in windows for delay in (0, 2000, 8000)}
CASES.update({("raid6", 4, 2000, 4), ("raid0", 4, 2000, 4), ("raid10", 4, 2000, 1)})


def require(ok, field):
    if not ok:
        raise ValueError(field)


def sample(row):
    require(row.keys() == set(FIELDS) and all(v and v.isascii() and v.isdecimal() for k, v in row.items()
                                              if k not in ("variant", "layout")), "invalid append row")
    x = {k: int(v) for k, v in row.items() if k not in ("variant", "layout")}
    key = row["layout"], x["window_MiB"], x["delay_us_per_MiB"], x["callers"]
    require(key in CASES and 1 <= x["rep"] <= 6, "unknown trial")
    require(x["MiB"] == 48 and x["tickets"] == 48 // (key[1] or 1)
            and x["closes"] == 4 and x["journal"] == 1 and x["cold_bytes"] == 48 * MIB
            and x["member_bytes"] == 48 * MIB * 4 // DATA_MEMBERS[key[0]], "unexpected trial geometry")
    phases = ("other", "encode", "submit", "data_crc", "prefetch", "wait_reap", "close")
    require(sum(x[k + "_ns"] for k in phases) == x["hold_ns"] <= x["elapsed_ns"]
            and x["max_hold_ns"] <= min(x["hold_ns"], x["max_wait_and_hold_ns"])
            and x["max_wait_and_hold_ns"] <= x["lock_wait_ns"] + x["hold_ns"]
            and x["write_cpu_ns"] and x["sync_ns"], "invalid phase times")
    require(1 <= x["peak"] <= 4 and 0 < x["busy_ns"] <= x["hold_ns"]
            and x["busy_ns"] <= x["device_ns"] <= x["busy_ns"] * x["peak"]
            and x["overlap_ns"] <= x["data_crc_ns"] and x["reap_device_ns"] <= x["wait_reap_ns"]
            and x["overlap_ns"] + x["reap_device_ns"] <= x["busy_ns"], "invalid member intervals")
    x["including_sync_ns"] = x["elapsed_ns"] + x["sync_ns"]
    x["effective"] = x["device_ns"] / x["busy_ns"]
    x["wall_effective"] = x["device_ns"] / x["elapsed_ns"]
    return key, x


def results(stream):
    rows = csv.DictReader(stream, strict=True)
    require(rows.fieldnames == FIELDS, "unexpected columns")
    groups = {key: {"base": {}, "exp": {}} for key in CASES}
    reps = range(1, 7)
    for pos, row in enumerate(rows):
        key, x = sample(row)
        rep = 1 + pos // (2 * len(CASES))
        arm = ("base", "exp")[(pos + rep - 1) % 2]
        require(x["rep"] == rep and row["variant"] == arm, "wrong run order")
        if pos % 2 == 0:
            first = key
        require(first == key and rep not in groups[key][arm], "unpaired or duplicate trial")
        groups[key][arm][rep] = x
    output = []
    for key, g in sorted(groups.items()):
        require(all(set(g[v]) == set(reps) for v in g), "incomplete trial matrix")
        med = [round(median(g[v][i][k] for i in reps) / (1e6 if k.endswith("_ns") else 1), 3)
               for k in MEASURES for v in g]
        delta = [round(median((g["exp"][i][k] / g["base"][i][k] - 1) * 100 for i in reps), 2)
                 for k in EFFECTS]
        wins = sum(g["exp"][i]["elapsed_ns"] < g["base"][i]["elapsed_ns"] for i in reps)
        output.append([*key, len(reps), *med, *delta, wins])
    return output


def report(stream, output):
    rows = results(stream)
    writer = csv.writer(output, lineterminator="\n")
    writer.writerow(["layout", "window", "us", "workers", "pairs"]
                    + [v + "_" + k.replace("_ns", "_ms") for k in MEASURES for v in ("base", "exp")]
                    + [k + "_delta_pct" for k in EFFECTS] + ["wins"])
    writer.writerows(rows)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=Path)
    args = parser.parse_args()
    try:
        with args.csv.open(newline="") as stream:
            report(stream, sys.stdout)
    except (ValueError, OverflowError, OSError, csv.Error) as exc:
        parser.error(str(exc))
