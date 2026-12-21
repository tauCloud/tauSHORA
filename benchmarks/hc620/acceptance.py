#!/usr/bin/env python3
"""Prepare S1-20 sequential fio templates or score a complete set of fio JSON files.

This program never runs fio, prepares media, or binds a job to a device.
"""
import argparse
import csv
import json
import math
from pathlib import Path
from statistics import median
import sys

MIB = 1 << 20
SIZE = 32 << 30
# Data shards, absolute raw sequential write target (MiB/s).
LAYOUTS = {"raid0": (4, 800), "raid10": (2, 400), "raid5": (3, 550), "raid6": (2, 400)}
STACKS = ("raw", "xfs", "btrfs", "dm-ext4", "dm-xfs")
FIRST_SEQUENTIAL = 524
ZONE_COUNT = 52156
ZONE_MIB = 256
MEDIA_SPAN = SIZE // (ZONE_MIB * MIB)
ROUNDS = range(1, 4)


def cases():
    for stack in ("single", "parallel"):
        yield "media", stack
    for layout in LAYOUTS:
        for stack in STACKS:
            yield layout, stack


def job(layout, stack, op, *, size=SIZE):
    """Return fio options and unbound targets. Size bounds the LBA range, io_size the payload."""
    if size <= 0 or size % (1 << 30):
        raise ValueError("expected a whole number of GiB")
    payload = f"{size >> 30}G"
    opts = dict(ioengine="libaio", direct="1", iodepth="16", numjobs="1", bs="1M",
                rw=op, size=payload, io_size=payload, randrepeat="1", randseed="47011",
                lat_percentiles="1", percentile_list="50:95:99:99.9",
                allow_file_create="0", fallocate="none")
    if op == "write":
        opts["end_fsync"] = "1"
    targets = ["FILE"]
    if layout == "media" or stack == "raw":
        opts.update(zonemode="zbd", max_open_zones="8", offset="0")
        if layout == "media":
            opts["offset"] = f"{FIRST_SEQUENTIAL * ZONE_MIB}M"
            targets = [f"HDD{i}" for i in range(4 if stack == "parallel" else 1)]
        else:
            targets = ["EXPORT"]
            width = LAYOUTS[layout][0]
            capacity = width * ZONE_MIB
            length = (1 << (width - 1).bit_length()) * ZONE_MIB
            count = math.ceil(size / (capacity * MIB))
            opts["size"] = f"{count * length}M"
    return opts, targets


def matrix():
    for layout, stack in cases():
        for rep in ROUNDS:
            for op in ("write", "read"):
                name = f"{layout}-{stack}-{rep}-{op}"
                yield name, layout, stack, rep, op


def template(name, opts, targets):
    lines = ["[global]", *(f"{key}={val}" for key, val in opts.items())]
    for target in targets:
        lines.extend(["", f"[{name}-{target}]", f"filename=@{target}@"])
    return "\n".join(lines) + "\n"


def plan(directory):
    directory.mkdir(parents=True, exist_ok=False)
    (directory / "jobs").mkdir()
    (directory / "results").mkdir()
    with (directory / "measurements.csv").open("x", newline="") as f:
        out = csv.writer(f)
        out.writerow(["job", "layout", "stack", "rep", "operation", "buffer_generation",
                      "queue_backend", "cache", "zone_range", "app_ms", "final_sync_ms",
                      "drain_ms", "member_write_bytes", "peak_rss_kib", "recovery_ms", "digest_ok"])
        for name, layout, stack, rep, op in matrix():
            opts, targets = job(layout, stack, op)
            (directory / "jobs" / f"{name}.fio.in").write_text(template(name, opts, targets))
            out.writerow([name, layout, stack, rep, op] + [""] * 11)


def number(value, label):
    if type(value) not in (int, float) or not math.isfinite(value) or value <= 0:
        raise ValueError(f"invalid {label}")
    return value


def sample(raw, name, layout, stack, op, *, first_zone=FIRST_SEQUENTIAL, size=SIZE):
    opts, targets = job(layout, stack, op, size=size)
    if layout == "media":
        opts["offset"] = f"{first_zone * ZONE_MIB}M"
    jobs = raw["jobs"]
    if len(jobs) != len(targets):
        raise ValueError("wrong number of jobs")
    starts, ends, p99 = [], [], []
    for row, target in zip(jobs, targets):
        if row["jobname"] != f"{name}-{target}" or row["error"] != 0:
            raise ValueError("wrong job or fio error")
        actual = {**raw.get("global options", {}), **row["job options"]}
        actual.pop("filename", None)  # May have been redacted.
        if actual != opts:
            raise ValueError("unexpected fio options")
        stat = row[op]
        if stat["io_bytes"] != size or stat["total_ios"] != size // MIB:
            raise ValueError("incomplete payload")
        starts.append(number(row["job_start"], "job_start"))
        ends.append(starts[-1] + number(stat["runtime"], "runtime"))
        p99.append(number(stat["lat_ns"]["percentile"]["99.000000"], "latency p99"))
    if max(starts) >= min(ends):
        raise ValueError("member jobs did not overlap")
    # Use the elapsed window across the four jobs, including the slowest member.
    rate = len(jobs) * (size / MIB) * 1000 / (max(ends) - min(starts))
    return rate, max(p99) / 1e6


def media_offsets(directory):
    path = directory / "windows.json"
    if not path.exists():
        return {}  # Fixed-offset templates for freshly prepared disks.
    windows = json.loads(path.read_text())
    expected = {f"{stack}-{rep}" for stack in ("single", "parallel") for rep in ROUNDS}
    if not isinstance(windows, dict) or set(windows) != expected:
        raise ValueError("incomplete media window manifest")
    if any(type(n) is not int or not FIRST_SEQUENTIAL <= n <= ZONE_COUNT - MEDIA_SPAN
           for n in windows.values()):
        raise ValueError("media window outside sequential area")
    starts = sorted(windows.values())
    if any(right - left < MEDIA_SPAN for left, right in zip(starts, starts[1:])):
        raise ValueError("overlapping media windows")
    return windows


def report(directory, stream, *, media_only=False, raw_only=False):
    windows = media_offsets(directory)
    if windows:
        checks = json.loads((directory / "completed.json").read_text())
        if checks.get("outside_unchanged") is not True or checks.get("jobs") != 12:
            raise ValueError("missing final media verification")
    data = {}
    versions = set()
    for name, layout, stack, rep, op in matrix():
        if media_only and layout != "media":
            continue
        if raw_only and layout != "media" and stack != "raw":
            continue
        path = directory / "results" / f"{name}.json"
        try:
            raw = json.loads(path.read_text())
            versions.add(raw["fio version"])
            first = windows.get(f"{stack}-{rep}", FIRST_SEQUENTIAL)
            data.setdefault((layout, stack, op), []).append(sample(raw, name, layout, stack, op, first_zone=first))
        except (KeyError, ValueError, TypeError, OSError) as exc:
            raise ValueError(f"{path.name}: {exc}") from exc
    if len(versions) != 1:
        raise ValueError("mixed fio versions")

    def rates(layout, stack, op):
        return [row[0] for row in data[layout, stack, op]]

    out = csv.writer(stream, lineterminator="\n")
    out.writerow(["layout", "stack", "op", "min_MiB_s", "median_MiB_s", "max_MiB_s",
                  "worst_p99_ms", "media_pct", "reference_MiB_s", "short_rate"])
    passed = True
    for (layout, stack, op), rows in data.items():
        values = rates(layout, stack, op)
        mid = median(values)
        ref = fraction = status = ""
        if layout in LAYOUTS and stack in ("raw", "xfs", "btrfs"):
            width, threshold = LAYOUTS[layout]
            ceiling = rates("media", "parallel", op)
            fraction = round(median(400 * v / (width * c) for v, c in zip(values, ceiling)), 2)
            if stack == "raw" and op == "write":
                ref = threshold
                status = "PASS" if mid >= ref else "MISS"
            elif stack != "raw":
                ref = max(median(rates(layout, base, op)) for base in ("dm-ext4", "dm-xfs"))
                status = "PASS" if mid > ref else "MISS"
                ref = round(ref, 3)
            passed &= status != "MISS"
        out.writerow([layout, stack, op, round(min(values), 3), round(mid, 3), round(max(values), 3),
                      round(max(row[1] for row in rows), 3), fraction, ref, status])
    return passed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=["plan", "media", "raw", "report"])
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "plan":
            plan(args.directory)
        elif not report(args.directory, sys.stdout, media_only=args.command == "media",
                        raw_only=args.command == "raw"):
            return 1
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    return 0


if __name__ == "__main__":
    sys.exit(main())
