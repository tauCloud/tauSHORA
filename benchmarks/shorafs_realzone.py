"""Verify the paired 19 GiB traces and their cache-free recovery logs."""

import argparse
import csv
import hashlib
import math
import re
from pathlib import Path

MIB = 1 << 20
LIVE = 19 << 30
ZONE = 512 * MIB
BATCHES = 34
FIELDS = """hot batch calls total_ms MiB_s write_p99_us write_max_us step_ms step_max_ms sync_ms
drain_ns barrier_ns staged replaced drained proactive_bytes ranges packed_runs stripe_staged
written reserve resets relocated reclaimed slices blocking_gc sync_blocking move_us gc_reads
gc_extents gc_read_us gc_publish_us gc_barrier_us reset_us checks check_ns check_flush_ns
hdd_reads hdd_read_bytes hdd_write_bytes meta_reads meta_read_bytes meta_write_bytes split_hits
split_misses slot_loads fs_used_pages payload_read_bytes peak_kib step_resets sync_resets
inline_resets async_done reset_service_ns reset_wait_ns stage_peak raid_peak live capacity loans
borrowed_bytes proactive_resets gc_plan_us gc_audit_us""".split()
HINTS = ["gc_resumed_slices", "gc_stale_hints"]


def check(condition, reason):
    if not condition:
        raise ValueError(reason)


def parse(reader, hot, batches=BATCHES):
    check(BATCHES <= batches <= 256, "invalid batch count")
    fields = next(reader, [])
    check(fields in (FIELDS, FIELDS + HINTS), "unexpected trace columns")
    rows = []
    written = LIVE
    for i, raw in zip(range(1, batches + 1), reader, strict=True):
        row = {}
        for field, value in zip(fields, raw, strict=True):
            number = (float if field in FIELDS[3:10] else int)(value)
            check(number >= 0 and math.isfinite(number), "bad " + field)
            row[field] = number
        check(row["hot"] == hot and row["batch"] == i and row["calls"] == 4096, "wrong workload")
        check(row["live"] == LIVE and row["capacity"] == 20 << 30, "lost occupancy")
        check(row["staged"] == row["drained"] + row["replaced"] == 16 * MIB, "unbalanced stage")
        check(row["total_ms"] > 0 and math.isclose(row["MiB_s"], 16000 / row["total_ms"], rel_tol=1e-8),
              "bad throughput")
        check(0 < row["write_p99_us"] <= row["write_max_us"] <= 1000 * row["total_ms"]
              and 0 <= row["step_max_ms"] <= row["step_ms"]
              and row["step_ms"] + row["sync_ms"] <= row["total_ms"] + 0.001, "bad latency")
        check(row["gc_plan_us"] <= row["move_us"] and row["gc_audit_us"] <= row["reset_us"]
              and row.get("gc_resumed_slices", 0) <= row["slices"]
              and row["sync_blocking"] <= row["blocking_gc"]
              and row["step_resets"] + row["sync_resets"] <= row["resets"], "bad GC counters")
        # In these traces the collector releases full sources. A later
        # policy resetting partial zones needs their actual write pointers.
        written += row["drained"] + row["relocated"] - row["resets"] * ZONE
        check(LIVE <= written == row["written"] <= row["capacity"], "incorrect net recovery of space")
        rows.append(row)
    check(0 < sum(r["relocated"] for r in rows) < ZONE * sum(r["resets"] for r in rows), "no gain")
    return rows


def verify(manifest, batches=BATCHES):
    lines = manifest.read_text(encoding="utf8").splitlines()
    check(len(lines) >= 14, "short proof")
    results = []
    for name, start in (("hot", -14), ("uniform", -7)):
        path = manifest.with_name(f"{manifest.stem}-{name}.csv")
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        check(lines[start] == f"{digest}  benchmarks/results/{path.name}", "trace digest mismatch")
        with path.open(newline="", encoding="utf8") as stream:
            rows = parse(csv.reader(stream, strict=True), name == "hot", batches)
        totals = " ".join(f"{k}={sum(r[k] for r in rows)}" for k in ("resets", "relocated", "reclaimed"))
        check(lines[start + 1] == name + " run" and lines[start + 2].startswith(f"prefilled {LIVE} bytes ")
              and lines[start + 3] == "GC " + totals, "inconsistent recovery log")
        check(lines[start + 4].startswith(f"PASS {batches * 4096} updates, all {LIVE} bytes after cache loss, ")
              and re.fullmatch(r"Maximum resident set size \(kbytes\): [1-9][0-9]*", lines[start + 5])
              and lines[start + 6] == "Exit status: 0", "cache-free verification missing")
        results.append(rows)
    check(results[0][0].keys() == results[1][0].keys(), "mixed trace versions")
    return results


def summarize(rows):
    def total(field):
        return sum(r[field] for r in rows)

    def peak(field):
        return max(r[field] for r in rows)

    mode = "hot" if rows[0]["hot"] else "uniform"
    print(f"{mode} {16000 * len(rows) / total('total_ms'):.2f} MiB/s, "
          f"max ms write {peak('write_max_us') / 1000:.3f}, step {peak('step_max_ms'):.3f}, "
          f"sync {peak('sync_ms'):.3f}, batch {peak('total_ms'):.3f}")
    print(f"GC plan {total('gc_plan_us') / 1000:.3f} ms, audit {total('gc_audit_us') / 1000:.3f} ms, "
          f"{total('slot_loads')} slot loads, {total('relocated') / MIB:.2f} MiB moved, "
          f"{(total('resets') * ZONE - total('relocated')) / MIB:.2f} MiB gained")
    if HINTS[0] in rows[0]:
        print(f"{total('gc_resumed_slices')}/{total('slices')} resumed, {total('gc_stale_hints')} stale")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--batches", type=int, default=BATCHES, help="require exactly this many batches (34..256)")
    parser.add_argument("logs", type=Path, nargs="+")
    args = parser.parse_args()
    for log in args.logs:
        try:
            results = verify(log, args.batches)
        except (ValueError, OverflowError, OSError, csv.Error) as exc:
            parser.error(f"{log.name} {exc}")
        print(log.name)
        for rows in results:
            summarize(rows)


if __name__ == "__main__":
    main()
