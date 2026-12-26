#!/usr/bin/env python3
"""Validate a complete raw + FUSE matrix and render one CSV row per phase."""
import argparse
import csv
import gzip
import io
import json
from pathlib import Path
import runpy
import sys

bench = runpy.run_path(str(Path(__file__).with_name("shorafs-sequential.py")))
MIB, IO, SYNC, TAIL = [bench[name] for name in ("MIB", "IO", "SYNC", "TAIL")]
require = bench["require"]


def summary(samples):
    ordered = sorted(samples)
    n = len(samples)
    return dict(count=n, p50_ns=ordered[(n - 1) // 2],
                p99_ns=ordered[(99 * n - 1) // 100], max_ns=ordered[-1],
                stalls=sum(ns >= 10**9 for ns in samples))


def validate(case):
    size, profile = case["size"], case["profile"]
    require(case.get("host_overlap", "unknown") in ("yes", "no", "unknown"), "invalid host overlap flag")
    zones = (size + SYNC - 1) // SYNC + 4
    require(case["layout"] in ("raid10", "raid6") and profile in bench["PROFILES"]
            and type(size) is int and size % MIB == 0 and TAIL <= size <= 4096 * MIB
            and case["io_bytes"] == IO and case["sync_bytes"] == SYNC
            and case["volume_bytes"] == zones * SYNC and case["member_zone_bytes"] == 32 * MIB
            and case["member_zones"] == zones + 4 and case["member_metadata_bytes"] == 128 * MIB, "geometry")
    require([p["phase"] for p in case["phases"]] == ["write", "cold", "warm", "tail"], "phase order")
    barriers = (size + SYNC - 1) // SYNC
    for phase in case["phases"]:
        writing = phase["phase"] == "write"
        length = TAIL if phase["phase"] == "tail" else size
        require(phase["bytes"] == length and phase["verified"] == (0 if writing else length), "byte count")
        calls, syncs = phase["calls"], phase["syncs"]
        require(len(calls) == length // IO and len(syncs) == (barriers if writing else 0), "sample count")
        require(all(type(t) is int and t > 0 for samples in (calls, syncs) for t in samples),
                "invalid latency")
        require(type(phase["elapsed_ns"]) is int and sum(calls) + sum(syncs) <= phase["elapsed_ns"],
                "invalid wall time")
    writer, reader = case["metrics"]["writer"], case["metrics"]["reader"]
    if profile == "raw":
        require(writer["flush_waits"] >= barriers and reader["member_reads"] > 0 and
                not (writer["degraded"] or reader["degraded"]), "native counters")
        return
    workers = 4 if profile in ("workers", "ahead") else 1
    window = MIB if profile in ("prefetch", "ahead") else 0
    for metrics in (writer, reader):
        require(all(metrics[k] == 0 for k in ("dirty", "failures", "tier_errors", "tier_corrupt", "staged")),
                "dirty, staged or failed I/O")
        require(metrics["workers"] == workers and metrics["read_ahead_bytes"] == window and
                0 <= metrics["read_ahead_peak"] <= window, "worker count or read-ahead budget")
    require(writer["append_bytes"] == size and writer["syncs"] >= barriers, "FUSE write counters")
    require(bool(window) == bool(reader["read_ahead_hits"]) == bool(reader["read_ahead_fills"])
            and 0 <= reader["read_ahead_served"] == reader["read_ahead_hits"] * IO <= size * 2 + TAIL,
            "read-ahead counters")


def render(cases):
    out = io.StringIO(newline="")
    csv_out = csv.writer(out, lineterminator="\n")
    csv_out.writerow(["layout", "profile", "host_overlap", "phase", "bytes", "verified", "elapsed_ns", "MiB_s",
                      "calls", "p50_us", "p99_us", "max_us", "io_1s", "syncs",
                      "sync_p50_us", "sync_p99_us", "sync_max_us", "sync_1s"])
    profiles = {}
    for case in cases:
        validate(case)
        layout, profile = case["layout"], case["profile"]
        group = profiles.setdefault(layout, {})
        require(profile not in group, "duplicate profile")
        group[profile] = (case["kernel"], case["size"])
        for phase in case["phases"]:
            fields = [layout, profile, case.get("host_overlap", "unknown"), phase["phase"],
                      phase["bytes"], phase["verified"], phase["elapsed_ns"],
                      round(phase["bytes"] * 1e9 / (MIB * phase["elapsed_ns"]), 3)]
            for samples in (phase["calls"], phase["syncs"]):
                if not samples:
                    fields.extend((0, "", "", "", 0))
                else:
                    stats = summary(samples)
                    fields.extend((stats["count"], stats["p50_ns"] / 1000, stats["p99_ns"] / 1000,
                                   stats["max_ns"] / 1000, stats["stalls"]))
            csv_out.writerow(fields)
    require(profiles and all(group.keys() == bench["PROFILES"].keys() and len(set(group.values())) == 1
                             for group in profiles.values()), "incomplete or unmatched matrix")
    return out.getvalue()


def read(path):
    with gzip.open(path, "rt") if path.suffix == ".gz" else path.open() as trace:
        return [json.loads(line) for line in trace]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jsonl", type=Path)
    args = parser.parse_args()
    sys.stdout.write(render(read(args.jsonl)))
