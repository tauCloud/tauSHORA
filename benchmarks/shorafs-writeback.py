#!/usr/bin/env python3
"""Compare demand and early file writeback, with separate active diagnostic runs."""
import argparse
from collections import Counter
from pathlib import Path
import runpy
from statistics import median

PRESSURE = runpy.run_path(str(Path(__file__).with_name("shorafs-pressure.py")))
RESET = PRESSURE["RESET"]
PHASES = ("lock", "worker", "prior", "wb_submit", "wb_wait", "fsync")


def jobs():
    for work, probe in (("uniform", 0), ("hot", 0), ("uniform", 1)):
        for rate in (0, 32):
            for early in ((1, 0) if rate else (0, 1)):
                yield work, rate, early, probe


def key(row):
    return row["workload"], int(row["competing_target"]), int(row["early_writeback"]), int(row["probe"])


def fields(slot):
    return (*(f"{phase}{slot}_ns" for phase in ("data_queue", "data_service", *PHASES)),
            f"merged{slot}", f"issued{slot}")


COLUMNS = [field for slot in range(4) for field in fields(slot)]


def validate(row, early, probe):
    for slot in range(4):
        values = [int(row[k]) for k in fields(slot)]
        queued, service, lock, worker, prior, submit, wait, fsync, merged, issued = values
        if (min(values) < 0 or sum(values[2:8]) > service
                or bool(queued or service) != bool(issued + merged)
                or bool(lock) != bool(issued + merged)
                or bool(worker) != bool(early and issued)
                or any(bool(t) != bool(probe and issued) for t in (prior, submit, wait))
                or bool(fsync) != bool(issued)):
            raise ValueError(f"inconsistent writeback phase on slot {slot}")


def collect(root, job, binary=None, scratch=None):
    work, rate, early, probe = job
    policy = ("early-probe" if early else "probe") if probe else ("early" if early else "demand")

    def extend(summary, batch, slow):
        if key(summary) != job:
            raise ValueError("wrong writeback policy")
        for r in batch:
            validate(r, early, probe)
        for k in COLUMNS:
            times = [int(r[k]) for r in batch]
            summary[k] = sum(times)
            summary[f"max_{k}"] = max(times)

    return PRESSURE["collect"](root, (work, rate, 1), binary, scratch, policy=policy,
                               rounds=12 if probe else None, labels=dict(early_writeback=early, probe=probe),
                               extend=extend)


def check_job(job, windows, tails, members):
    work, rate, early, probe = job
    if any(key(r) != job for table in (windows, tails, members) for r in table):
        raise ValueError("misplaced writeback record")
    PRESSURE["check_job"]((work, rate, 1), windows, tails, members, rounds=12 if probe else None)
    for r in tails:
        validate(r, early, probe)
    for row in windows:
        validate(row, early, probe)
        PRESSURE["validate_data"](row)
        calls, volume, dropped, cost = (int(row[k]) for k in ("wb_calls", "wb_bytes", "wb_dropped", "wb_submit_ns"))
        if (bool(calls) != bool(early) or bool(cost) != bool(early) or (not early and dropped)
                or not 4096 * calls <= volume <= (1 << 20) * calls or volume % 4096
                or sum(int(row[f"issued{i}"]) for i in range(4)) > int(row["fsyncs"])
                or sum(int(row[f"merged{i}"]) for i in range(4)) > int(row["merged_flushes"])):
            raise ValueError("inconsistent writeback counters")
        slow = [r for r in tails if int(r["window"]) == int(row["window"])]
        for k in COLUMNS:
            total, peak = int(row[k]), int(row[f"max_{k}"])
            values = [int(r[k]) for r in slow]
            if not max(values) <= peak <= total <= 1041 * peak or sum(values) > total:
                raise ValueError(f"inconsistent {k} totals")


def check(*tables):
    expected = set(jobs())
    if any(key(r) not in expected for table in tables for r in table):
        raise ValueError("unexpected writeback job")
    for job in jobs():
        check_job(job, *([r for r in table if key(r) == job] for table in tables))


def dominant(row):
    # Member intervals overlap. Consider only the slot with the most
    # service time in this request and compare with other caller phases.
    slot = max(range(4), key=lambda i: int(row[f"data_service{i}_ns"]))
    phases = {name: int(row[f"{name}{slot}_ns"]) for name in PHASES}
    phases.update({k: int(row[k]) for k in ("wait_ns", "checkpoint_ns", "prepare_ns", "fua_ns")})
    name = max(phases, key=phases.get)
    return name if phases[name] >= float(row["us"]) * 500 else "other"


def report(windows, tails, members):
    for job in jobs():
        rows = [r for r in windows if key(r) == job]
        measured = rows[1:]
        seconds = sum(float(r["seconds"]) for r in measured)
        print(*job, f"{64 * len(measured)/seconds:.3f} MiB/s,",
              f"competing {sum(int(r['competing_mib']) for r in measured)/seconds:.2f} MiB/s,",
              *(f"{name} {median(float(r[k]) for r in measured)/1000:.3f} ms,"
                for name, k in (("p99", "p99_us"), ("p99.9", "p999_us"))),
              f"max {max(float(r['max_us']) for r in measured)/1000:.3f} ms,",
              f"sync max {max(float(r['sync_max_us']) for r in measured)/1000:.3f} ms,",
              sum(int(r["stalls"]) for r in rows), "writes and",
              sum(int(r["sync_stalls"]) for r in rows), "syncs >= 1 s including warm-up")
        stalls = [r for r in tails if key(r) == job and r["kind"] != "drain" and float(r["us"]) >= 1e6]
        print("  dominant intervals", dict(Counter(map(dominant, stalls))),
              "with GC", sum(bool(int(r["gc"])) for r in stalls),
              "dropped hints", sum(int(r["wb_dropped"]) for r in rows))
    print(len(windows), "windows,", len(tails), "tail requests,", len(members), "member records")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--run", type=Path)
    mode.add_argument("--verify", action="store_true")
    parser.add_argument("--scratch", type=Path, default=Path("/tmp"))
    args = parser.parse_args()
    root = args.directory
    if args.run:
        root.mkdir(parents=True)
    paths = [root / f"s4-writeback-{suffix}.csv" for suffix in ("windows", "tails", "members")]
    if args.verify:
        tables = [RESET["read"](p) for p in paths]
    else:
        tables = [[], [], []]
        for job in jobs():
            for target, rows in zip(tables, collect(root, job, args.run, args.scratch)):
                target.extend(rows)
    check(*tables)
    if not args.verify:
        for path, rows in zip(paths, tables):
            RESET["save"](path, rows)
    report(*tables)


if __name__ == "__main__":
    main()
