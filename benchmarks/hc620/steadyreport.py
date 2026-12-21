#!/usr/bin/env python3
"""Replay the HC620 record-cache and foreground GC experiment offline."""
import argparse
import csv
import hashlib
import json
import math
from pathlib import Path
import random
from statistics import median
import sys

from media import require
import steady

COUNTERS = "hits misses writes staged drains timed full fallback joined steps copies reclaimed deferrals".split()
HEADER = ("case mode phase op qd kib MiB_s iops mean_ms p50_ms p95_ms p99_ms p999_ms max_ms "
          "first_ms max_gap_ms runtime_ms app_ms fsync_ms slots touched_before touched_after touched_pct hit_pct "
          "between_hits between_fills hits misses writes staged drains timed full fallback joined steps copies reclaimed deferrals "
          "nv_read_512 nv_write_512 hdd_read_512 hdd_write_512 sync_write_512 hdd_amp rss_kib peak_kib "
          "stop_ms reopen_ms verify_ms").split()

SECONDS = "second op ios first_ms last_ms max_gap_ms p99_ns max_ns".split()


def timeline(lines, work):
    """Reduce fio total latency logs. Keep seconds with no completions."""
    ops = steady.directions(work)
    times = {op: {} for op in ops}
    previous = 0
    for line in lines:
        ms, ns, direction, length, _ = map(int, line.split(","))
        require(0 <= direction <= 1 and ms >= previous and ns > 0 and length == work.kib * 1024,
                "unexpected latency sample")
        op = ("read", "write")[direction]
        require(op in ops, "unexpected direction")
        times[op].setdefault(ms // 1000, []).append((ms, ns))
        previous = ms
    for op in ops:
        last = 0
        for second in range(previous // 1000 + 1):
            batch = times[op].get(second, [])
            if not batch:
                yield second, op, 0, 0, 0, 0, 0, 0
                continue
            stamp, latency = zip(*batch)
            gap = max(b - a for a, b in zip((last, *stamp), stamp))
            last = stamp[-1]
            ordered = sorted(latency)
            yield (second, op, len(batch), stamp[0], last, gap,
                   ordered[math.ceil(.99 * len(batch)) - 1], ordered[-1])


def completion_stats(samples, op, io):
    total = peak = longest = last = 0
    first = None
    for i, row in enumerate(s for s in samples if s[1] == op):
        second, _, count, start, end, gap, p99, high = row
        require(second == i and count >= 0, "missing or invalid second")
        if not count:
            require(not any(row[3:]), "unexpected latency in empty second")
            continue
        require(second * 1000 <= start <= end < (second + 1) * 1000 and
                start - last <= gap <= end - last and 0 < p99 <= high, "invalid completion interval")
        if first is None:
            first = start
        last = end
        total += count
        longest = max(longest, gap)
        peak = max(peak, high)
    require(total == io["total_ios"] and peak == io["lat_ns"]["max"], "incomplete latency log")
    return first, longest


def seconds(root, name, work):
    path = root / (name + ".seconds.csv")
    if not path.exists():
        with (root / "lat" / (name + "_lat.1.log")).open() as lines:
            return list(timeline(lines, work))
    with path.open() as stream:
        reader = csv.reader(stream)
        require(next(reader, None) == SECONDS, "invalid seconds header")
        return [(int(s), op, *map(int, rest)) for s, op, *rest in reader]


def read(root, key):
    return json.loads((root / (key + ".json")).read_text())


def fingerprint(mib, jobs):
    """Reconstruct the expected post-close samples, including unallocated pages."""
    rng = random.Random(47011)
    points = {0, mib * 256 - 1}
    for job in jobs:
        if job.pattern:
            first, last = job.offset * 256, (job.offset + job.length) * 256
            points.update([first, last - 1, *[rng.randrange(first, last) for _ in range(5)]])
    for _ in range(96):
        points.add(rng.randrange(mib * 256))
    digest = hashlib.sha256()
    for lba in sorted(points):
        pattern = next((w.pattern for w in reversed(jobs) if w.pattern and
                        w.offset * 256 <= lba < (w.offset + w.length) * 256), 0)
        digest.update(bytes([pattern]) * 4096)
    return len(points), digest.hexdigest()


def activity(s, slots, mode):
    before, after = s["before"], s["after"]
    for state in (before, after):
        require(state["slots"] == slots and 0 <= state["touched"] <= slots, "unexpected cache geometry")
        require(not state["errors"] and not state["corrupt"], "record cache failure")
        require(state["VmHWM"] >= state["VmRSS"] > 0, "invalid process memory")
    delta = {key: after[key] - before[key] for key in COUNTERS}
    require(min(delta.values()) >= 0 and 0 <= after["touched"] - before["touched"] <= delta["writes"],
            "inconsistent cache or GC counters")
    require(mode == "early" or not any(delta[k] for k in ("staged", "drains", "timed", "full", "fallback")),
            "unexpected volatile batching")
    require(delta["timed"] + delta["full"] <= delta["drains"] and delta["fallback"] <= delta["drains"],
            "inconsistent drains")
    require(len(s["nv"]) == 17 and len(s["members"]) == len(s["sync"]) == 4, "device count")
    require(all(len(d) == 17 and min(d[2], d[6]) >= 0 for d in s["members"] + s["sync"] + [s["nv"]]),
            "invalid sector counters")
    if not slots:
        require(not any(delta[k] for k in ("hits", "misses", "writes")), "uncached export used cache")
    return delta


def between(previous, start, slots):
    """Late read probes may fill cache slots after a job's final snapshot."""
    if previous is None:
        previous = dict.fromkeys(COUNTERS + ["touched"], 0)
    diff = {k: start[k] - previous[k] for k in COUNTERS + ["touched"]}
    hits, fills = diff.pop("hits"), diff.pop("misses")
    require(hits >= 0 and fills >= 0 and (slots or not (hits or fills)) and
            diff.pop("writes") == fills and 0 <= diff.pop("touched") <= fills and
            not any(diff.values()), "unexplained activity between jobs")
    return hits, fills


def stall_cases():
    cases = list(steady.cases())
    yield from cases[:3]
    yield "control-1", *cases[-1][1:]
    yield from cases[3:]


def checkpoint_samples(lines, before, after):
    """Select only the first observation of each new publication during this job."""
    previous = before["checkpoints"]
    samples = []
    for line in lines:
        if not line.startswith("block_sample "):
            continue
        state = dict(item.split("=", 1) for item in line.split()[1:])
        count = int(state["checkpoints"])
        if previous < count <= after["checkpoints"]:
            samples.append([count, int(state["checkpoint_ns"]), int(state["last_ns"]), int(state["last_runs"])])
            previous = count
    return samples


def checkpoint_stats(stat):
    """Count publications, distinguishing the sampled last duration from an exact maximum."""
    before, after = stat["before"], stat["after"]
    count, total = before["checkpoints"], before["checkpoint_ns"]
    peak, runs, longest = 0, 0, 0
    for current, elapsed, duration, extents in stat["checkpoints"]:
        require(current > count and elapsed - total >= duration > 0 and extents >= 0,
                "invalid checkpoint sample")
        if current == count + 1:
            require(elapsed - total == duration, "inconsistent checkpoint duration")
        count, total = current, elapsed
        peak = max(peak, duration)
        runs = max(runs, extents)
        longest += duration > 1_500_000_000
    require((count, total) == (after["checkpoints"], after["checkpoint_ns"]) and
            after["max_ns"] >= max(peak, before["max_ns"]) and
            after["max_runs"] >= max(runs, before["max_runs"]), "missing checkpoint samples")
    return dict(checkpoints=count - before["checkpoints"], samples=len(stat["checkpoints"]),
                checkpoint_ms=(total - before["checkpoint_ns"]) / 1e6,
                sampled_max_ms=peak / 1e6, sampled_max_runs=runs, sampled_over_1500ms=longest)


def rows(root, stalls=False, *, only_case=None, acceptance=False):
    baseline = read(root, "before")
    # A single verified case can be inspected while later cases are still running.
    # Full acceptance always requires the final counter snapshot.
    interim = acceptance and only_case is not None and not (root / "after.json").exists()
    require(len(baseline) == 4 and (interim or baseline == read(root, "after")) and
            all(min(d["ioerr_cnt"], d["iotmo_cnt"]) >= 0 for d in baseline), "member errors")
    builds = {}
    cases = steady.acceptance_cases() if acceptance else stall_cases() if stalls else steady.cases()
    for case, mode, slots, mib, jobs in cases:
        if only_case is not None and case != only_case:
            continue
        stop = read(root, case + ".stop")["elapsed_ns"]
        require(stop > 0 and read(root, case + "-verify.stop")["elapsed_ns"] > 0, "invalid close time")
        for suffix in ("", "-verify"):
            info = read(root, case + suffix + ".open")
            if stalls or acceptance:
                role = "control" if case == "control-1" else "fixed"
                build = info["sha256"]
                require(len(build) == 64 and builds.setdefault(role, build) == build,
                        "inconsistent benchmark binary")
            q = info["queue"]
            require(info["mib"] == mib and info["slots"] == (0 if suffix else slots)
                    and info["mode"] == ("off" if suffix else mode) and info["elapsed_ns"] > 0,
                    "unexpected attachment")
            require(q["zoned"] == "none" and q["logical_block_size"] == "4096" and
                    q["write_cache"] == "write back" and q["fua"] == "1", "unexpected queue")
        verified = read(root, case + ".verified")
        require(verified["ok"] is True and verified["elapsed_ns"] > 0 and
                (verified["blocks"], verified["sha256"]) == fingerprint(mib, jobs),
                "failed HDD-only verification")
        state = read(root, case + ".inspect")
        require(state["pool"] == "steadybench" and state["checkpoint_budget"]["fits"] and
                state["block_size"] == 4096 and state["rebuild"] is None and state["maintenance"] is None and
                not state["metadata_pending"] and state["volumes"] == [
                    dict(id="bench", zones=mib // 256 + 2, zone_blocks=131072, capacity_blocks=131072)],
                "unexpected translated backing geometry")
        previous = None
        for work in jobs:
            name = case + "-" + work.phase
            result = read(root, "results/" + name)
            require(result["fio version"] == "fio-3.39", "wrong fio version")
            require((root / (name + ".fio.in")).read_text() == work.template(name), "job template mismatch")
            steady.validate(result, name, work)
            stat = read(root, name + ".stats")
            require(stat["errors"] == baseline and stat["app_ns"] > 0, "drive errors or invalid job time")
            delta = activity(stat, slots, mode)
            start, end = stat["before"], stat["after"]
            inter_job = between(previous, start, slots)
            if work.phase == "saturated" and slots:
                require(start["touched"] >= .95 * slots and end["touched"] >= .99 * slots,
                        "insufficient slot coverage during overwrite")
            if work.kib >= 128:
                require(delta["writes"] == delta["misses"] and not delta["staged"], "unexpected bulk admission")
            previous = end
            sync = stat["sync_ns"]
            require((sync is not None and sync > 0) if work.pattern else sync is None, "wrong sync measurement")
            hits = delta["hits"] + delta["misses"]
            hit_pct = 100 * delta["hits"] / hits if hits else ""
            coverage = 100 * end["touched"] / slots if slots else ""
            rd, wr = [sum(d[i] for d in stat["members"]) for i in (2, 6)]
            sync_wr = sum(d[6] for d in stat["sync"])
            require(sync_wr <= wr, "sync traffic exceeds total writes")
            job, = result["jobs"]
            samples = seconds(root, name, work)
            checkpoints = checkpoint_stats(stat) if stalls or acceptance else {}
            require({s[1] for s in samples} == set(steady.directions(work)), "wrong latency directions")
            for op in steady.directions(work):
                io = job[op]
                lat = io["lat_ns"]
                ms = [lat["mean"], *(lat["percentile"][f"{p:.6f}"] for p in (50, 95, 99, 99.9)), lat["max"]]
                values = [case, mode, work.phase, op, work.depth, work.kib,
                          io["io_bytes"] * 1000 / io["runtime"] / steady.MIB, io["iops"],
                          *(n / 1e6 for n in ms), *completion_stats(samples, op, io), io["runtime"], stat["app_ns"] / 1e6,
                          sync / 1e6 if sync else "", slots, start["touched"], end["touched"], coverage, hit_pct,
                          *inter_job, *delta.values(), stat["nv"][2], stat["nv"][6], rd, wr, sync_wr,
                          wr * 512 / io["io_bytes"] if op == "write" else "", end["VmRSS"], end["VmHWM"],
                          stop / 1e6, info["elapsed_ns"] / 1e6, verified["elapsed_ns"] / 1e6]
                row = dict(zip(HEADER, values, strict=True))
                if stalls or acceptance:
                    # Two gaps this long cannot end within the same second.
                    row.update(checkpoints, gaps_over_1500ms=sum(s[1] == op and s[5] > 1500 for s in samples))
                if acceptance:
                    row["gaps_over_1s"] = sum(s[1] == op and s[5] > 1000 for s in samples)
                yield row
        if slots:
            require(previous["touched"] >= slots * .95, "insufficient cache pressure")
        if mib == 512:
            require(previous["reclaimed"] >= 2 and previous["copies"] == 4096, "missing GC evidence")
        if mode == "early":
            require(previous["staged"] and previous["drains"], "no active batching observed")
    if acceptance:
        require(len(set(builds.values())) == 1, "missing or different acceptance build")
    elif stalls:
        require(len(set(builds.values())) == (1 if only_case else 2), "missing distinct benchmark build")


def summary(records, *, acceptance=False):
    groups = {}
    for r in records:
        scale = r["case"].split("-")[0] if r["case"].startswith(("large-", "control-")) else "small"
        key = (scale, r["mode"], r["phase"], r["op"])
        groups.setdefault(key, []).append(r)
    for key, group in groups.items():
        row = dict(zip(("scale", "mode", "phase", "op"), key))
        row["runs"] = len(group)
        for field in ("MiB_s", "iops", "mean_ms", "p50_ms", "p95_ms", "p99_ms", "p999_ms", "fsync_ms",
                      "touched_pct", "hit_pct", "hdd_amp", "copies", "reclaimed", "staged", "drains"):
            values = [r[field] for r in group if r[field] != ""]
            row[field] = median(values) if values else ""
        if acceptance:
            row["reopen_ms"] = median(r["reopen_ms"] for r in group)
            row["peak_kib"] = max(r["peak_kib"] for r in group)
            row["gaps_over_1s"] = sum(r["gaps_over_1s"] for r in group)
        row["worst_max_ms"] = max(r["max_ms"] for r in group)
        row["worst_gap_ms"] = max(r["max_gap_ms"] for r in group)
        row["min_iops"] = min(r["iops"] for r in group)
        row["max_iops"] = max(r["iops"] for r in group)
        if "checkpoints" in group[0]:
            for field in ("checkpoints", "samples", "checkpoint_ms", "sampled_over_1500ms", "gaps_over_1500ms"):
                row[field] = sum(r[field] for r in group)
            for field in ("sampled_max_ms", "sampled_max_runs"):
                row[field] = max(r[field] for r in group)
        yield row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--summary", action="store_true")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--acceptance", action="store_true")
    mode.add_argument("--stalls", action="store_true", help="include the timed checkpoint control and retest")
    args = parser.parse_args()
    try:
        records = list(rows(args.directory, args.stalls, acceptance=args.acceptance))
        if args.summary:
            records = list(summary(records, acceptance=args.acceptance))
    except (OSError, ValueError, TypeError, KeyError, IndexError) as exc:
        parser.error(str(exc))
    writer = csv.DictWriter(sys.stdout, fieldnames=list(records[0]), lineterminator="\n")
    writer.writeheader()
    for r in records:
        writer.writerow({k: round(v, 6) if isinstance(v, float) else v for k, v in r.items()})


if __name__ == "__main__":
    main()
