#!/usr/bin/env python3
"""Validate matched S6 guest records and print trial or three-run CSV."""

import argparse
import csv
import io
from pathlib import Path
import re
from statistics import median
import sys

import s6archive as archive
import s6candidate as driver
import s6dispatch as dispatch
import s6dispatch_report as prior
from s6guest import MIB, STACKS, require
import s6matrix as matrix

HINT = ("hints", "hint_ns", "hint_max_ns", "hint_1s", "worst_hint_ns")
PATH = tuple(f"path_{p}_ns" for p in
             ("publish", "read", "submit", "progress", "install", "close", "durable", "checkpoint"))
PROFILE = (*PATH, "intervening")
COUNTS = (*prior.COUNTS, "hints", "hint_1s")
PAIRED = (*prior.PAIRED, "worst_hint_ns")
KEYS = ("stack", "suite", "mode", "operation")
METRICS = ("MiB_s", "iops", "p99_ms", "max_ms", "wall_ms", "qd_pct", "final_sync_ms",
           "overwrite_ms", "write_sync_ms", "first_hits", "first_iops", "first_p99_ms",
           "repeat_hits", "repeat_iops", "repeat_p99_ms")


def timing(stats, op, count, fair, hints, ring=False):
    prefix = f"request_{op}_"
    t = {k[len(prefix):]: v for k, v in stats.items() if k.startswith(prefix)}
    fields = set(prior.FIELDS) | (set(HINT) if hints else set())
    if ring:
        fields.update(("uring", "worst_uring"))
    profiled = "intervening" in t
    if profiled:
        fields.update(PROFILE)
        fields.update("worst_" + k for k in PROFILE)
    require(t.keys() == fields and all(type(v) is int and v >= 0 for v in t.values()),
            "unexpected request fields")
    for key in HINT:
        t.setdefault(key, 0)
    require(t["count"] == count and not any(t[k] for k in prior.OUTCOMES), "callback count or failure")
    if not count:
        require(not any(t.values()), "activity on unused operation")
        return t
    require(t["worst_entered_ns"] and t["total_max_ns"], "no worst callback")
    require(not hints or 0 < t["hints"] <= count, "missing or excessive hints")
    require(fair or t["queue_ns"] == 0, "unexpected FIFO wait")
    require(op != "read" or t["enroll_ns"] == 0, "unexpected reader enrollment")
    for p in ("", "worst_"):
        require(t[p + "wait_ns"] == sum(t[p + k + "_ns"] for k in ("queue", "lock", "enroll")),
                "unbalanced admission")
    for field in prior.TIMES:
        require(t["worst_" + field + "_ns"] <= t[field + "_ns"], "impossible worst callback")
    if profiled:
        for k in PROFILE:
            require(t["worst_" + k] <= t[k] and (count > 1 or t["worst_" + k] == t[k]),
                    "impossible paired path counter")
        # Each callback owns disjoint phase intervals strictly inside hold.
        # The callbacks other than the slowest must balance independently.
        paired = sum(t["worst_" + k] for k in PATH)
        other = sum(t[k] for k in PATH) - paired
        require(paired <= t["worst_hold_ns"] and other <= t["hold_ns"] - t["worst_hold_ns"],
                "path components exceed hold")
    stages = ("wait", "hold", "hint")
    maximum = t["total_max_ns"]
    require(maximum == sum(t["worst_" + k + "_ns"] for k in stages), "unpaired callback maximum")
    for phase in (*stages, "total"):
        n = t["hints"] if phase == "hint" else count
        peak, slow = t[phase + "_max_ns"], t[phase + "_1s"]
        elapsed = sum(t[k + "_ns"] for k in stages) if phase == "total" else t[phase + "_ns"]
        require(peak <= maximum and slow <= min(n, t["total_1s"])
                and (peak >= prior.SECOND) == bool(slow), "impossible callback peak")
        require(peak <= elapsed <= n * peak and slow * prior.SECOND <= elapsed
                and elapsed <= slow * peak + (n - slow) * (prior.SECOND - 1), "impossible accumulated time")
        if phase != "total":
            paired = t["worst_" + phase + "_ns"]
            require(paired <= peak and (count > 1 or paired == peak), "invalid paired duration")
    return t


def probe(test, stats, recent):
    require(test["offset_pages"] == list(driver.PAGES), "different overwrite offsets")
    size = len(driver.PAGES)
    require(stats["staged"] == stats["drained"] == size * driver.PAGE and stats["replaced"] == 0,
            "wrong staged payload")
    snaps = test["snapshots"]
    require(len(snaps) == 4 and len(test["passes_ns"]) == 2, "incomplete probe")
    fields = {"slots", "hits", "misses", "writes", "errors", "corrupt", "eligible", "eligible_hits"}
    for i, snap in enumerate(snaps):
        require(snap.keys() == fields | {"enabled"} and snap["enabled"] is True
                and all(type(snap[k]) is int and snap[k] >= 0 for k in fields), "malformed tier status")
        written = size if i >= 2 or (i == 1 and recent) else 0
        eligible = max(0, i - 1) * size
        hits = max(0, i - (1 if recent else 2)) * size
        require(snap["slots"] == driver.SLOTS and not (snap["errors"] or snap["corrupt"] or snap["misses"])
                and snap["eligible"] == eligible and snap["writes"] == written
                and snap["hits"] == snap["eligible_hits"] == hits, "unexpected tier counters")
    for k in ("writes", "hits", "misses"):
        require(stats["tier_" + k] == snaps[-1][k], "tier counter drift")
    result = {}
    for i, name in enumerate(("first", "repeat")):
        times = test["passes_ns"][i]
        require(len(times) == size and all(type(t) is int and t > 0 for t in times), "invalid read duration")
        result[name + "_hits"] = snaps[i + 2]["eligible_hits"] - snaps[i + 1]["eligible_hits"]
        result[name + "_iops"] = size * prior.SECOND / sum(times)
        result[name + "_p99_ms"] = sorted(times)[(99 * size - 1) // 100] / 1e6
    return result


def duration(test, field):
    value = test[field]
    require(type(value) is int and value > 0, "invalid stage time")
    return value / 1e6


def mode_check(stats, fair, depth, cpus):
    if not (fair and depth):
        prior.validate_mode(stats, "fair" if fair else "default")
        return
    # io_uring callbacks arrive in addition to the classic workers. Check
    # the FIFO separately without changing classic dispatch validation.
    plain = stats.copy()
    enabled, peak = plain.pop("fair_requests", None), plain.pop("request_queue_peak", None)
    prior.validate_mode(plain, "default")
    require(type(enabled) is int and enabled == 1 and type(peak) is int
            and 1 <= peak <= plain["workers"] + depth * cpus, "invalid ring worker queue")


def one(case, depth=None, *, report_split_windows=False):
    stack, suite, mode, rep = (case[k] for k in ("stack", "suite", "mode", "rep"))
    if depth is None:
        require("transport" not in case and "configured_cpus" not in case, "unexpected paired record")
    else:
        require(case.get("transport") == driver.transport_name(depth), "wrong transport order")
    require(case["options"] == driver.options(stack, suite, mode, depth), "changed arguments")
    require(case["volume"] == driver.VOLUME and case["layout"] == dispatch.LAYOUT, "wrong volume")
    require(re.fullmatch("[0-9a-f]{64}", case["image"]) and case["after"] == driver.expected(suite)
            and case["seed"] == (None if suite == "write" else driver.expected("cold")), "image or digest mismatch")
    stats, test = case["stats"], case["test"]
    fair, parallel = mode in ("fair", "both"), mode in ("parallel", "both")
    driver.check_transport(stats, suite, depth)
    mode_check(stats, fair, depth, case.get("configured_cpus"))
    dispatch.clean(stats)
    for key, enabled, value in (("parallel_reads", parallel, 1), ("tier_recent_writes", mode == "recent", 1),
                                ("defer_band_close", mode in ("defer", "defer4"), 1),
                                ("append_window_bytes", mode == "defer4", 4 * MIB)):
        require((stats.get(key) == value) if enabled else key not in stats, "wrong enabled options")
    budget = MIB if stack == driver.T1 else 0
    require(stats["capacity"] == stats["stripe_capacity"] == budget
            and stats["staged"] == stats["drained"] + stats["replaced"], "invalid cache state")
    if not budget:
        require(not any(stats[k] for k in ("tier_hits", "tier_misses", "tier_writes", "stripe_staged_bytes")),
                "unexpected external cache")
    if suite != "recent":
        require(stats["staged"] == 0, "unexpected file staging")
    # An idle maintenance turn can publish a short prefix. Still require
    # all 32 writes to have used the append window, with no overwrites.
    window = mode == "defer4"
    batches = stats["append_batches"]
    calls = 32 if window else 0
    require(stats["append_calls"] == calls and stats["append_bytes"] == calls * MIB
            and not any(stats["overwrite_" + k] for k in ("calls", "bytes", "batches"))
            and calls // 4 <= batches <= calls, "unexpected append window")
    split = batches != calls // 4
    require(not split or report_split_windows, "split append window")
    metrics = {op: {} for op in driver.OPS}
    if suite == "recent":
        metrics["read"] = probe(test, stats, mode == "recent")
        metrics["write"]["overwrite_ms"] = duration(test, "write_ns")
        metrics["sync"]["write_sync_ms"] = duration(test, "flush_ns")
    else:
        job = driver.fio_job(stack, rep, suite)
        parsed = driver.parse(job, test["raw"], test["wall_ms"])
        require(parsed["fio_version"] == case["fio_version"] and test["raw"] == archive.retain(test["raw"], job),
                "invalid or unredacted fio measurement")
        metrics[job["op"].removeprefix("rand")] = {k: parsed[k] for k in METRICS[:6]}
    if suite == "write":
        require(test["final_ns"] is None, "unexpected extra sync")
    else:
        metrics["sync"]["final_sync_ms"] = duration(test, "final_ns")
    rows = []
    for op, count in zip(metrics, driver.CALLBACKS[suite], strict=True):
        measured = timing(stats, op, count, fair, parallel and op == "read", bool(depth))
        if count:
            row = {k: case[k] for k in KEYS[:-1]}
            row.update(operation=op, rep=rep, queue_peak=stats.get("request_queue_peak", 0),
                       append_batches=stats["append_batches"], append_bytes=stats["append_bytes"])
            if report_split_windows:
                row["split_window"] = int(split) if window else None
            row.update({k: metrics[op].get(k) for k in METRICS})
            row.update({k: measured[k] for k in (*prior.FIELDS, *HINT)})
            if depth is not None:
                row.update(transport=case["transport"], fuse_uring_depth=depth,
                           uring=measured.get("uring"), worst_uring=measured.get("worst_uring"))
            rows.append(row)
    return rows


def audit(cases, stacks=STACKS, reps=matrix.ROUNDS, suites=driver.MODES, compare_transport=None,
          *, report_split_windows=False):
    for requested, allowed in ((stacks, STACKS), (reps, matrix.ROUNDS), (suites, driver.MODES)):
        require(requested and len(set(requested)) == len(requested) and set(requested) <= set(allowed),
                "invalid selection")
    expected = {(stack, rep, suite): [
                    (mode, depth) for mode in driver.order(rep, suite)
                    for depth in driver.transports(stack, rep, suite, mode, compare_transport)]
                for stack in stacks for rep in reps for suite in suites
                if suite != "recent" or stack == driver.T1}
    require(expected and len(cases) == sum(map(len, expected.values())), "incomplete or extra records")
    images, rows = {}, []
    for index, case in enumerate(cases):
        require(("cold_order" in case) == ("cold_order" in cases[0]), "mixed cold member orders")
        if "cold_order" in case:
            require(case["cold_order"] == [3, 2, 1, 0] and all(type(i) is int for i in case["cold_order"]),
                    "invalid cold member order")
        if compare_transport is not None:
            driver.check_budget(compare_transport, case.get("configured_cpus"))
            require(case["configured_cpus"] == cases[0]["configured_cpus"], "different configured CPU counts")
            if index % 2:
                require(all(case[k] == cases[index-1][k] for k in KEYS[:-1] + ("rep",)),
                        "nonadjacent transport pair")
        for field in ("kernel", "builds", "fio_version"):
            require(case[field] == cases[0][field], "different experimental builds")
        require(case["builds"].keys() == {"shorafs", "shora", "fio"}
                and all(re.fullmatch("[0-9a-f]{64}", x) for x in case["builds"].values())
                and case["kernel"] and re.fullmatch(r"fio-3\.\d+", case["fio_version"]), "invalid build record")
        key = case["stack"], case["rep"], case["suite"]
        require(type(case["rep"]) is int and expected.get(key), "duplicate or unexpected record")
        mode, depth = expected[key].pop(0)
        require(case["mode"] == mode, "unordered record")
        # The two stacks clone the same source in each round. Comparing
        # only within each stack could hide a different input on T1.
        image_key = case["rep"], case["suite"] == "write"
        require(images.setdefault(image_key, case["image"]) == case["image"], "different initial images")
        require(images.get((image_key[0], not image_key[1])) != case["image"], "reused empty image")
        rows.extend(one(case, depth, report_split_windows=report_split_windows))
    require(not any(expected.values()), "missing trials")
    return rows


def summarize(rows):
    groups = {}
    for row in rows:
        keys = KEYS + (("transport", "fuse_uring_depth") if "transport" in row else ())
        groups.setdefault(tuple(row[k] for k in keys), []).append(row)
    for group in groups.values():
        require(sorted(r["rep"] for r in group) == list(matrix.ROUNDS), "summary needs all three rounds")
        worst = max(group, key=lambda r: r["total_max_ns"])
        row = {k: worst[k] for k in KEYS}
        if "split_window" in worst:
            counts = [r["append_batches"] for r in group if r["split_window"] is not None]
            row.update(min_append_batches=min(counts, default=None), max_append_batches=max(counts, default=None),
                       split_trials=sum(r["split_window"] for r in group) if counts else None)
        if "transport" in worst:
            row.update(transport=worst["transport"], fuse_uring_depth=worst["fuse_uring_depth"],
                       uring=sum(r["uring"] for r in group) if worst["uring"] is not None else None,
                       worst_uring=worst["worst_uring"])
        for k in METRICS:
            row["median_" + k] = median(r[k] for r in group) if group[0][k] is not None else None
        row.update({k: sum(r[k] for r in group) for k in COUNTS})
        row["worst_rep"] = worst["rep"]
        row.update({k: worst[k] for k in ("total_max_ns", "worst_entered_ns", *PAIRED)})
        yield row


def render(cases, *, stacks=STACKS, reps=matrix.ROUNDS, suites=driver.MODES, summary=False,
           compare_transport=None, report_split_windows=False):
    rows = audit(cases, stacks, reps, suites, compare_transport, report_split_windows=report_split_windows)
    if summary:
        rows = list(summarize(rows))
    buf = io.StringIO(newline="")
    writer = csv.DictWriter(buf, fieldnames=list(rows[0]), lineterminator="\n")
    writer.writeheader()
    writer.writerows(rows)
    return buf.getvalue()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", nargs="+", type=Path, help="one JSONL or JSONL.gz row per mount")
    parser.add_argument("--stack", choices=STACKS)
    parser.add_argument("--suite", choices=driver.MODES)
    parser.add_argument("--rep", type=int, choices=matrix.ROUNDS)
    parser.add_argument("--summary", action="store_true")
    parser.add_argument("--report-split-windows", action="store_true",
                        help="show trials with more than eight append batches and label their counts")
    driver.add_transport_arg(parser)
    args = parser.parse_args()
    try:
        cases = [case for path in args.archive for case in archive.records(path)]
        result = render(cases, stacks=[args.stack] if args.stack else STACKS,
                        reps=[args.rep] if args.rep else matrix.ROUNDS,
                        suites=[args.suite] if args.suite else driver.MODES, summary=args.summary,
                        compare_transport=args.compare_transport, report_split_windows=args.report_split_windows)
    except (ValueError, RuntimeError, OSError, EOFError, KeyError, TypeError, IndexError, AttributeError, OverflowError) as exc:
        parser.error(f"invalid candidate evidence ({type(exc).__name__})")
    sys.stdout.write(result)


if __name__ == "__main__":
    main()
