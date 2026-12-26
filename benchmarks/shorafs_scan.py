"""Report time shares for the single slowest write in each verified scan batch."""

import argparse
from collections import defaultdict
import csv
import hashlib
import math
from pathlib import Path
import sys
import zipfile

import shorafs_maintenance as trace
from shorafs_maintenance import check
import shorafs_pairs as pairs

BANDS = ("le250ms", "gt250ms_lt1s", "ge1s")
WAIT = tuple(stage + "_" + kind for stage in ("gate", "guard") for kind in trace.KINDS)
PARTS = (*WAIT, "own_write", "own_other_hold")
BATCHES = 96


def band(ns):
    return BANDS[0] if ns <= 250_000_000 else BANDS[1] if ns < 1_000_000_000 else BANDS[2]


def sample(name, group, row):
    def worst(field):
        return row["worst_request_" + field]

    # Clip durations were retained as integer ns. The original hold,
    # write and request totals used ten significant digits in us.
    def ns(us):
        value = round(us * 1000)
        check(float(f"{value / 1000:.10g}") == us, "invalid timing precision")
        return value

    hold, write = ns(worst("hold_us")), ns(worst("write_us"))
    parts = {k: worst(k + "_ns") for k in WAIT}
    parts.update(own_write=write, own_other_hold=hold - write)
    total = sum(parts.values())
    reported = ns(row["request_max_us"])
    # Both hold and the overall request can round above ten seconds.
    check((reported == total or (reported >= 10**10 and math.isclose(reported, total, rel_tol=1e-9)))
          and band(reported) == band(total), "wrong slowest write total")
    profile, cache, arm, _ = group
    return dict(profile=profile, edit_cache=cache, variant=arm, latency_band=band(total), trace=name + ".csv",
                batch=row["batch"], request_index=worst("index"), writer=worst("writer"),
                peers=worst("peers"), own_gc=worst("own_gc"), total=total, **parts)


def collect(path, experiment="scan"):
    """Require the entire scan schedule and all recovery proofs before publication."""
    check(path.suffix == ".zip", "expected a scan ZIP")
    check(experiment in pairs.SCANS, "expected a scan schedule")
    expected = pairs.schedule(experiment)
    seen, result = set(), []
    for filename, rows in trace.traces(path, BATCHES):
        name = Path(filename).stem
        group = pairs.validate(experiment, name, rows, expected)
        # Distinct names alone do not prove two repeats were measured.
        digest = hashlib.sha256()
        for row in rows:
            digest.update(repr(tuple(row.values())).encode("ascii"))
            result.append(sample(name, group, row))
        signature = digest.digest()
        check(signature not in seen, f"{name} duplicates a measured trace")
        seen.add(signature)
    check(not expected, f"missing {len(expected)} scan traces")
    return result


def details(samples):
    for row in sorted(samples, key=lambda r: (-r["total"], r["trace"], r["batch"])):
        record = {key: value for key, value in row.items() if key not in PARTS and key != "total"}
        record["request_ms"] = row["total"] / 1e6
        record.update({key + "_ms": row[key] / 1e6 for key in PARTS})
        yield record


def summarize(samples, pooled=False):
    """Aggregate time first. A short peak gets less weight than a long peak."""
    groups = defaultdict(list)
    for row in samples:
        profile, cache = ("all", "all") if pooled else (row["profile"], row["edit_cache"])
        groups[profile, cache, row["variant"]].append(row)
    for (profile, cache, arm), group in sorted(groups.items()):
        duration = sum(row["total"] for row in group)
        for name in BANDS:
            selected = [row for row in group if row["latency_band"] == name]
            total = sum(row["total"] for row in selected)
            record = dict(profile=profile, edit_cache=cache, variant=arm, latency_band=name,
                          batch_peaks=len(selected), peak_count_pct=round(100 * len(selected) / len(group), 6),
                          peak_sum_ms=total / 1e6, peak_time_pct=round(100 * total / duration, 6))
            for part in PARTS:
                value = sum(row[part] for row in selected)
                record[part + "_pct"] = round(100 * value / total, 6) if total else ""
            yield record


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--experiment", choices=pairs.SCANS, default="scan")
    output = parser.add_mutually_exclusive_group()
    output.add_argument("--samples", action="store_true", help="show each batch peak with its trace and write index")
    output.add_argument("--pooled", action="store_true", help="combine workload and edit-cache profiles by variant")
    args = parser.parse_args()
    try:
        verified = collect(args.archive, args.experiment)
        rows = list(details(verified) if args.samples else summarize(verified, args.pooled))
    except (ValueError, OSError, OverflowError, csv.Error, zipfile.BadZipFile, RuntimeError) as exc:
        parser.error(str(exc))
    writer = csv.DictWriter(sys.stdout, fieldnames=list(rows[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(rows)
