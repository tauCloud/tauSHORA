"""Verify complete disposable S6 sequences and emit per-phase application and callback results."""

import argparse
import csv
import math
from pathlib import Path
import re
from statistics import median
import sys

import s6archive as archive
import s6candidate as candidate
import s6dispatch as dispatch
from s6guest import MIB, require
import s6matrix as matrix
import s6sequence as sequence
import s6windows as windows

IDENTITY = ("stack", "mode", "phase", "operation")
TIMES = ("total_max_ns", "worst_queue_ns", "worst_lock_ns", "worst_enroll_ns",
         "worst_hint_ns", "worst_hold_ns")
APPLICATION = ("MiB_s", "iops", "mean_ms", "p99_ms", "p999_ms", "max_ms", "wall_ms", "post_sync_ms")
TIER = ("hits", "eligible", "eligible_hits", "misses", "writes")
RECORD = set("layout stack mode rep volume options image before after cold_order warm empty jobs windows stats "
             "builds kernel fio_version".split())


def digest(text):
    return isinstance(text, str) and re.fullmatch("[0-9a-f]{64}", text)


def configuration(stats, flags, stack, counts):
    dispatch.clean(stats)
    t1 = stack == candidate.T1
    require(stats["workers"] == 4 and not any(k in stats for k in
            ("fuse_uring_depth", "adaptive_requests")) and not stats.get("read_ahead_bytes"),
            "unexpected frontend")
    for option in ("fair-requests", "parallel-reads", "nearby-mirror-reads", "defer-band-close",
                   "tier-recent-writes"):
        k = option.replace("-", "_")
        require(stats.get(k) == 1 if "--" + option in flags else k not in stats, "incorrect " + option)
    require(0 < stats["split_cache_bytes"] <= sequence.SPLIT and not stats["split_cache_rejects"],
            "split cache did not fit")
    require(stats["capacity"] == stats["stripe_capacity"] == (sequence.STAGE if t1 else 0)
            and stats["staged"] == stats["drained"] + stats["replaced"], "invalid staging balance")
    writes = sum(c["write"]["count"] for name, c in counts.items() if name.startswith("randwrite"))
    require(writes > 0 and stats["staged"] == (writes * 4096 if t1 else 0), "unexpected write routing")
    if not t1:
        require(not any(stats[k] for k in ("tier_hits", "tier_misses", "tier_writes", "stripe_staged_bytes")),
                "unexpected cache traffic")
    if "--append-window-mib" in flags:
        size = int(flags[flags.index("--append-window-mib") + 1])
        require(stats["append_window_bytes"] == size * MIB and stats["append_calls"] == 64
                and stats["append_bytes"] == 64 * MIB
                and 2 * math.ceil(32 / size) <= stats["append_batches"] <= 64, "append grouping mismatch")
    else:
        require(not any(stats.get(k, 0) for k in ("append_window_bytes", "append_batches", "append_bytes",
                                                 "append_calls")), "unexpected append window")


def tier_delta(snapshots, stack, previous, callbacks):
    require(isinstance(snapshots, list) and len(snapshots) == 2, "missing tier interval")
    t1 = stack == candidate.T1
    fields = set(TIER) | {"slots", "errors", "corrupt"}
    for r in snapshots:
        require(r.keys() == fields | {"enabled"} and r["enabled"] is t1
                and all(type(r[k]) is int and 0 <= r[k] < 2**64 for k in fields)
                and r["slots"] == (sequence.SLOTS if t1 else 0) and not (r["errors"] or r["corrupt"])
                and r["eligible_hits"] <= min(r["hits"], r["eligible"])
                and (t1 or not any(r[k] for k in fields)), "bad tier state")
        require(all(previous.get(k, 0) <= r[k] for k in TIER), "tier counter regressed")
        previous = r
    a, b = snapshots
    delta = {k: b[k] - a[k] for k in TIER}
    require(delta["eligible_hits"] <= min(delta["hits"], delta["eligible"])
            and delta["eligible"] <= callbacks, "tier traffic exceeds reads")
    return delta, b


def measure(sample, job, phase, record, calls):
    require(sample.keys() == {"raw", "name", "post_sync_ms", "wall_ms", "tier"} and sample["name"] == job["name"],
            "wrong workload order")
    require(sample["wall_ms"] is not None and (sample["post_sync_ms"] is not None) == (job["op"] == "randwrite"),
            "missing wall clock or misplaced post sync")
    raw = sample["raw"]
    row = matrix.parse(job, raw, wall_ms=sample["wall_ms"], post_sync_ms=sample["post_sync_ms"])
    require(row["fio_version"] == record["fio_version"] and raw == archive.retain(raw, job), "fio record drift")
    op = job["op"].removeprefix("rand")
    require((sample["tier"] is not None) == (job["op"] == "randread"), "unexpected tier interval")
    require(calls["sync"]["count"] == int(op == "write") and not calls["read" if op == "write" else "write"]["count"],
            "unexpected direction or sync count")
    n = calls[op]["count"]
    require(n >= row["io_bytes"] // 4096 if job["op"].startswith("rand") else n == 32,
            f"{phase} callback count mismatch")
    return row


def trial(record):
    stack, mode, rep = (record[k] for k in ("stack", "mode", "rep"))
    require(record.keys() == RECORD and record["layout"] == dispatch.LAYOUT and record["volume"] == candidate.VOLUME,
            "wrong fixture")
    flags = sequence.options(stack, mode)
    require(record["options"] == flags and digest(record["image"]), "unexpected options or image")
    return phase_rows(record, flags)


def phase_rows(record, flags):
    """Validate the complete file workload after the caller checks the member fixture."""
    stack, mode, rep = (record[k] for k in ("stack", "mode", "rep"))
    require(record["cold_order"] == [3, 2, 1, 0] and all(type(i) is int for i in record["cold_order"])
            and digest(record["before"]) and record["before"] == record["after"], "cold verification mismatch")
    require(record["empty"] == {"live": 0, "written": 0} and all(type(v) is int for v in record["empty"].values()),
            "old data remains")
    stats = record["stats"]
    counts = windows.audit(record["windows"], stats, sequence.NAMES)
    configuration(stats, flags, stack, counts)
    require([counts["reclaim"][op]["count"] for op in windows.OPS] == [0, 0, 1]
            and counts["digest"]["read"]["count"] and not counts["digest"]["write"]["count"]
            and not counts["digest"]["sync"]["count"], "missing recovery or reclamation callbacks")
    jobs = matrix.jobs(record["layout"], stack, rep, smoke=True)
    require(len(record["jobs"]) == len(jobs), "incomplete sequence")
    samples = dict(zip(matrix.WORKLOADS, zip(jobs, record["jobs"], strict=True), strict=True))
    samples["warm"] = jobs[0], record["warm"]
    rows, previous = [], {}
    for (name, calls), segment in zip(counts.items(), record["windows"], strict=True):
        data, changes = {}, {}
        if name in samples:
            job, sample = samples[name]
            data = measure(sample, job, name, record, calls)
            duration = segment["end"]["sampled_ns"] - segment["begin"]["started_ns"]
            require((data["wall_ms"] + (data["post_sync_ms"] or 0)) * 1e6 <= duration,
                    "timing exceeds measurement window")
            if job["op"] == "randread":
                changes, previous = tier_delta(sample["tier"], stack, previous, calls["read"]["count"])
        for op, part in calls.items():
            if not part["count"]:
                continue
            app = data if op != "sync" else {}
            result = dict(stack=stack, mode=mode, rep=rep, phase=name, operation=op,
                          callbacks=part["count"], hints=part["hints"], callback_ge_s=part["total_1s"])
            result.update({k: app.get(k) for k in APPLICATION})
            result.update({k[:-2] + "ms": part[k] / 1e6 for k in TIMES})
            result.update({"tier_" + k: changes.get(k) for k in TIER})
            rows.append(result)
    require(all(stats["tier_" + k] >= previous[k] for k in ("hits", "misses", "writes")),
            "tier counts exceed lifetime")
    return rows


def audit(cases, expected):
    require(expected and len(cases) == len(expected), "incorrect trial count")
    rows, images = [], {}
    for rec, item in zip(cases, expected, strict=True):
        require(type(rec["rep"]) is int and (rec["rep"], rec["stack"], rec["mode"]) == item,
                "unexpected trial order")
        require(rec["builds"].keys() == {"shora", "shorafs", "fio"} and all(map(digest, rec["builds"].values()))
                and rec["kernel"] and all(rec[k] == cases[0][k] for k in ("builds", "kernel", "fio_version")),
                "different builds")
        require(images.setdefault(rec["rep"], rec["image"]) == rec["image"], "unmatched clone")
        rows.extend(trial(rec))
    return rows


def summary(rows):
    groups = {}
    for row in rows:
        groups.setdefault(tuple(row[k] for k in IDENTITY), []).append(row)
    result = []
    for key, runs in groups.items():
        require([r["rep"] for r in runs] == list(matrix.ROUNDS), "need all three repetitions")
        worst = max(runs, key=lambda r: r["total_max_ms"])
        rec = dict(zip(IDENTITY, key, strict=True))
        for field in APPLICATION:
            values = [r[field] for r in runs if r[field] is not None]
            require(len(values) in (0, 3), "inconsistent application metrics")
            rec["median_" + field] = median(values) if values else None
        for field in ("callbacks", "hints", "callback_ge_s", *("tier_" + k for k in TIER)):
            rec[field] = sum(r[field] for r in runs) if worst[field] is not None else None
        rec["worst_rep"] = worst["rep"]
        for field in TIMES:
            k = field[:-2] + "ms"
            rec[k] = worst[k]
        result.append(rec)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    sequence.selections(parser)
    parser.add_argument("--summary", action="store_true")
    args = parser.parse_args()
    try:
        rows = audit(list(archive.records(args.input)), sequence.selected(args))
        if args.summary:
            rows = summary(rows)
    except (OSError, KeyError, IndexError, TypeError, ValueError, RuntimeError, OverflowError, AttributeError) as exc:
        parser.error(f"invalid sequence evidence ({type(exc).__name__})")
    writer = csv.DictWriter(sys.stdout, fieldnames=list(rows[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(rows)


if __name__ == "__main__":
    main()
