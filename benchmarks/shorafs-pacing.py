#!/usr/bin/env python3
"""Two counterbalanced 95% occupancy trials with measured reset/write overlap."""
import argparse
from pathlib import Path
import runpy
from statistics import median

WB = runpy.run_path(str(Path(__file__).with_name("shorafs-writeback.py")))
PRESSURE = WB["PRESSURE"]
RESET = WB["RESET"]
PHASES = ("wp_lock", "pointer", "payload", "write_overlap")
COLUMNS = ["reset_overlap_ns", "overlap_groups"]
for i in range(4):
    COLUMNS.extend([f"writes{i}", *(f"{name}{i}_ns" for name in PHASES)])


def jobs():
    for trial in (1, 2):
        for work in PRESSURE["ROUNDS"]:
            for rate in (0, 32):
                for paced in ((1, 0) if bool(rate) == (trial == 1) else (0, 1)):
                    yield trial, work, rate, paced


def key(row):
    return int(row["trial"]), row["workload"], int(row["competing_target"]), int(row["paced"])


def member_total(row, phase):
    return sum(int(row[f"{phase}{slot}_ns"]) for slot in range(4))


def has_overlap(row):
    return any(int(row[f"write_overlap{slot}_ns"]) for slot in range(4))


def validate(row, window=False):
    overlap = int(row["reset_overlap_ns"])
    groups = int(row["overlap_groups"])
    bound = float(row["seconds"]) * 1.00001e9 if window else float(row["us"]) * 1000 + 1
    if not 0 <= overlap <= bound or bool(overlap) != bool(groups):
        raise ValueError("invalid reset intersection")
    if not window:
        start = int(row["overlap_ticket"])
        if bool(groups) != bool(start) or start + groups > int(row["first_ticket"]) + int(row["queued"]):
            raise ValueError("invalid reset ticket")
    for slot in range(4):
        writes = int(row[f"writes{slot}"])
        lock, pointer, payload, shared = (int(row[f"{k}{slot}_ns"]) for k in PHASES)
        elapsed = lock + pointer + payload
        if (elapsed > bound or shared > min(overlap, elapsed) or bool(writes) != bool(elapsed)
                or writes > min(pointer, payload)):
            raise ValueError("write time outside request or reset interval")


def collect(root, job, binary=None, scratch=None):
    trial, work, rate, paced = job

    def extend(summary, batch, slow):
        summary["trial"] = trial
        if key(summary) != job:
            raise ValueError("wrong reset policy")
        for r in batch:
            WB["validate"](r, 0, 0)
            validate(r)
        for k in WB["COLUMNS"] + COLUMNS:
            values = [int(r[k]) for r in batch]
            summary[k] = sum(values)
            summary[f"max_{k}"] = max(values)
        summary["overlapping_writes"] = sum(r["kind"] == "write" and int(r["reset_overlap_ns"]) > 0 for r in batch)
        for label, gc in (("ordinary", False), ("collecting", True)):
            writes = [r for r in batch if r["kind"] == "write" and bool(int(r["gc"])) == gc]
            summary[f"{label}_shared"] = sum(has_overlap(r) for r in writes)
            for phase in PHASES:
                summary[f"{label}_{phase}_ns"] = sum(member_total(r, phase) for r in writes)
        # Retain the worst measured member interval of each phase, even
        # when that request is fast overall.
        seen = {PRESSURE["call"](r) for r in slow}
        for phase in PHASES:
            r = max(batch, key=lambda item: max(int(item[f"{phase}{i}_ns"]) for i in range(4)))
            if PRESSURE["call"](r) not in seen:
                slow.append(dict(r, zones=320, depth=8))
                seen.add(PRESSURE["call"](r))

    policy = "paced" if paced else "base"
    return PRESSURE["collect"](root, (work, rate, 1), binary, scratch, stem=f"{trial}-{work}-{rate}-{policy}",
                               extra=["demand", policy], labels=dict(early_writeback=0, probe=0, trial=trial, paced=paced),
                               extend=extend)


def check_job(job, windows, tails, members):
    trial, work, rate, paced = job
    if any(key(r) != job for table in (windows, tails, members) for r in table):
        raise ValueError("misplaced trial")
    WB["check_job"]((work, rate, 0, 0), windows, tails, members)
    for r in tails:
        validate(r)
    for row in windows:
        validate(row, True)
        graces, urgent, delay, groups = (int(row[k]) for k in ("graces", "urgent", "delay_ns", "reset_groups"))
        if (graces > groups or urgent > groups or bool(graces) != bool(delay)
                or (not paced and (graces or urgent)) or delay > int(row["queue_ns"])
                or int(row["reset_overlap_ns"]) > int(row["service_ns"])):
            raise ValueError("inconsistent dispatch counters")
        slow = [r for r in tails if int(r["window"]) == int(row["window"])]
        shared = sum(r["kind"] == "write" and int(r["reset_overlap_ns"]) > 0 for r in slow)
        if not shared <= int(row["overlapping_writes"]) <= 1024:
            raise ValueError("impossible overlap count")
        gc_calls = int(row["gc_calls"])
        for label, gc, count in (("ordinary", False, 1024 - gc_calls), ("collecting", True, gc_calls)):
            writes = [r for r in slow if r["kind"] == "write" and bool(int(r["gc"])) == gc]
            actual = int(row[f"{label}_shared"])
            if not sum(has_overlap(r) for r in writes) <= actual <= count:
                raise ValueError("impossible physical overlap count")
            if bool(actual) != bool(int(row[f"{label}_write_overlap_ns"])):
                raise ValueError("missing write intersection")
            for phase in PHASES:
                if sum(member_total(r, phase) for r in writes) > int(row[f"{label}_{phase}_ns"]):
                    raise ValueError("tail exceeds class duration")
        if int(row["ordinary_shared"]) + int(row["collecting_shared"]) > int(row["overlapping_writes"]):
            raise ValueError("write overlaps exceed request overlaps")
        for phase in PHASES:
            if int(row[f"ordinary_{phase}_ns"]) + int(row[f"collecting_{phase}_ns"]) > member_total(row, phase):
                raise ValueError("write classes exceed member totals")
        for k in COLUMNS:
            total, peak = int(row[k]), int(row[f"max_{k}"])
            values = [int(r[k]) for r in slow]
            if not max(values) <= peak <= total <= 1041 * peak or sum(values) > total:
                raise ValueError(f"inconsistent {k} totals")
        for phase in PHASES:
            fields = [f"{phase}{i}_ns" for i in range(4)]
            if max(int(row[f"max_{k}"]) for k in fields) != max(int(r[k]) for k in fields for r in slow):
                raise ValueError(f"missing worst {phase} sample")


def check(*tables):
    expected = set(jobs())
    if any(key(r) not in expected for table in tables for r in table):
        raise ValueError("unexpected pacing job")
    for job in jobs():
        check_job(job, *([r for r in table if key(r) == job] for table in tables))


def report(windows, tails, members):
    for work in PRESSURE["ROUNDS"]:
        for rate in (0, 32):
            for paced in (0, 1):
                rows = [r for r in windows if key(r)[1:] == (work, rate, paced)]
                measured = [r for r in rows if int(r["window"]) > 1]
                seconds = sum(float(r["seconds"]) for r in measured)
                print(work, rate, "paced" if paced else "base", f"{64 * len(measured)/seconds:.3f} MiB/s,",
                      f"competing {sum(int(r['competing_mib']) for r in measured)/seconds:.2f} MiB/s,",
                      *(f"{name} {median(float(r[k]) for r in measured)/1000:.3f} ms,"
                        for name, k in (("p99", "p99_us"), ("p99.9", "p999_us"))),
                      f"max {max(float(r['max_us']) for r in measured)/1000:.3f} ms,",
                      f"sync max {max(float(r['sync_max_us']) for r in measured)/1000:.3f} ms,",
                      sum(int(r["stalls"]) for r in rows), "writes and",
                      sum(int(r["sync_stalls"]) for r in rows), "syncs >= 1 s including warm-up")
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
    paths = [root / f"s4-pacing-{suffix}.csv" for suffix in ("windows", "tails", "members")]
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
