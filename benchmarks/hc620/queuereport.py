#!/usr/bin/env python3
"""Replay the HC620 completion-queue experiment without opening a device."""
import argparse
import csv
from itertools import groupby
from pathlib import Path
import sys

import checkpointreport as cp
from media import require
import stallwindows as sw
import steady
import steadyreport as sr


def events(lines):
    last = 0
    for line in lines:
        if not line.startswith("block_queue "):
            continue
        fields = dict(pair.split("=") for pair in line.split()[1:])
        end, elapsed, held, ready, done, batch = (
            int(fields[k]) for k in ("end_unix_ns", "elapsed_ns", "held_ns", "ready", "completed", "batch"))
        require(end >= last and elapsed > 0 and 0 <= held <= elapsed and 0 < done <= ready <= 32
                and batch in (0, 1) and (not batch or not held), "invalid completion trace")
        yield dict(end_ns=end, elapsed_ns=elapsed, held_ns=held, ready=ready, completed=done, batch=batch)
        last = end


def waits(detail):
    result = {}
    for phase in ("write", "flush", "verify"):
        submit, wait = (detail[f"{phase}_{part}_ns"] for part in ("submit", "wait"))
        require(min(submit, wait) >= 0 and submit+wait <= detail[phase+"_ns"], "invalid batch timing")
        result[phase+"_submit_ms"] = submit/1e6
        result[phase+"_wait_ms"] = wait/1e6
    peak = detail["max_window_ns"]
    require(0 <= peak <= max(detail["write_ns"], detail["verify_ns"]), "invalid window timing")
    result["max_window_ms"] = peak/1e6
    return result


def overlap(a, b, c, d):
    return max(0, min(b, d) - max(a, c))


def tail(root, name, second):
    """Retain every completion group in the last second, even across a gap."""
    log = root / "lat" / (name + "_lat.1.log")
    if log.exists():
        with log.open() as stream:
            stamps = (int(line.partition(",")[0]) for line in stream)
            return [(ms, sum(1 for _ in group)) for ms, group in groupby(stamps) if ms // 1000 == second]
    with (root / (name + ".tail.csv")).open() as stream:
        return [(int(ms), int(n)) for ms, n in csv.reader(stream)]


def split_tail(seconds, groups, depth):
    """Split only a final co-timestamped depth-1 group. Keep ambiguous gaps in stream."""
    second, _, count, first, end, peak, *_ = seconds[-1]
    require(groups and groups[0][0] == first and groups[-1][0] == end and
            sum(n for _, n in groups) == count, "missing final completions")
    last = next((s[4] for s in reversed(seconds[:-1]) if s[2]), 0)
    gaps = []
    for ms, n in groups:
        require(n > 0 and ms // 1000 == second and (ms > last or (not gaps and ms == last == 0)),
                "invalid final completion group")
        gaps.append(ms-last)
        last = ms
    require(max(gaps) == peak, "final gap mismatch")
    terminal = gaps.pop() if groups[-1][1] == depth-1 else None
    return max([0, *gaps, *(s[5] for s in seconds[:-1])]), terminal


def records(root, role, case):
    """Use wall time only to intersect intervals. Queue holds can overlap publication."""
    rows = list(sr.rows(root, acceptance=True, only_case=case))
    require(not any(r["steps"] or r["reclaimed"] or r["copies"] for r in rows), "unexpected GC")
    index = {(case, r["phase"], r["op"]): r for r in rows}
    with (root/(case+".log")).open() as stream:
        queue = list(events(stream))
    require(queue, "missing completion trace")
    jobs = sw.window(steady.large())
    window = sw.measure(root, root/"hist", case, jobs, index)
    window = dict(role=role, **window)
    details, gaps, stalls, stream_peaks, tails = [], [], [], [], []
    for work in jobs:
        phase = work.phase
        name = case+"-"+phase
        stat = sr.read(root, name+".stats")
        info, = sr.read(root, "results/"+name)["jobs"]
        start = info["job_start"]
        ends = start + info["write"]["runtime"]
        times = cp.write_gaps(root, name, work)
        stages = list(cp.stages(stat, start, times))
        require(len(stages) == index[case, phase, "write"]["checkpoints"], "missed publication")
        group = [q for q in queue if start <= q["end_ns"]/1e6 <= ends+2]
        stalls.extend(group)
        for stage, detail in zip(stages, stat["stages"], strict=True):
            details.append(dict(role=role, case=case, phase=phase, **stage, **waits(detail)))
        seconds = sr.seconds(root, name, work)
        peak, terminal = split_tail(seconds, tail(root, name, seconds[-1][0]), work.depth)
        stream_peaks.append(peak)
        if terminal is not None:
            tails.append(terminal)
        for a, b in times:
            # A >1 s gap ends with the first completion in that second.
            completed = sum(r[2] for r in seconds[:b//1000])
            before_boundary = -(completed+work.offset*1024//work.kib) % (512*1024//work.kib)
            pubs = [(overlap(a, b, s["start_ms"], s["end_ms"]), s["checkpoint"]) for s in stages]
            pub_ms, pub = max(pubs, default=(0, 0))
            matches = []
            for q in group:
                end = q["end_ns"]/1e6-start
                shared = overlap(a, b, end-q["elapsed_ns"]/1e6, end)
                if shared:
                    matches.append((shared, q))
            shared, q = max(matches, key=lambda m: m[0], default=(0, {}))
            gaps.append(dict(role=role, case=case, phase=phase, start_ms=a, gap_ms=b-a, ios_before=completed,
                             ios_to_boundary=before_boundary, terminal=terminal is not None and b == seconds[-1][4],
                             checkpoint=pub if pub_ms else "", overlap_ms=pub_ms,
                             dispatch_overlap_ms=shared, ready=q.get("ready", ""), completed=q.get("completed", ""),
                             held_ms=q.get("held_ns", 0)/1e6))
    require(len(gaps) == window["gaps_over_1000ms"], "incomplete gap count")
    require(stalls, "missing fill trace")
    window.update(stream_max_ms=max(stream_peaks), stream_over_1s=sum(not g["terminal"] for g in gaps),
                  terminal_groups=len(tails), terminal_max_ms=max(tails, default=0),
                  checkpoints=len(details), max_runs=max(s["runs"] for s in details),
                  max_checkpoint_ms=max(s["total_ms"] for s in details),
                  max_dispatch_ms=max(q["elapsed_ns"] for q in stalls)/1e6,
                  max_hold_ms=max(q["held_ns"] for q in stalls)/1e6,
                  unjoined_multi=sum(not q["batch"] and q["completed"] > 1 for q in stalls))
    for k in ("write_submit_ms", "write_wait_ms", "flush_submit_ms", "flush_wait_ms",
              "verify_submit_ms", "verify_wait_ms"):
        window[k] = sum(s[k] for s in details)
    return window, gaps, details, [dict(role=role, **r) for r in rows]


def report(root):
    data = dict(windows=[], gaps=[], stages=[], jobs=[])
    baseline = sr.read(root/"probe", "before")
    require(sr.read(root, "after") == baseline and (root/"status.log").read_text().strip().endswith(" COMPLETE"),
            "missing final confirmation")
    builds = {}
    for role in ("probe", "fixed"):
        path = root/role
        require(sr.read(path, "before") == sr.read(path, "after") == baseline, "changed member counters")
        for case, _, _, mib, _ in steady.acceptance_cases():
            if mib != 16384 or (role == "probe" and case != "large-off-1"):
                continue
            digest = sr.read(path, case+".open")["sha256"]
            require(builds.setdefault(role, digest) == digest, "changed binary")
            window, gaps, stages, jobs = records(path, role, case)
            data["windows"].append(window)
            data["gaps"].extend(gaps)
            data["stages"].extend(stages)
            data["jobs"].extend(jobs)
    require(len(set(builds.values())) == 2, "same binary for both runs")
    return data


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("view", choices=("windows", "gaps", "stages", "jobs"))
    args = parser.parse_args()
    output = report(args.directory)[args.view]
    if output:
        writer = csv.DictWriter(sys.stdout, fieldnames=list(output[0]), lineterminator="\n")
        writer.writeheader()
        for row in output:
            writer.writerow({k: round(v, 6) if isinstance(v, float) else v for k, v in row.items()})
