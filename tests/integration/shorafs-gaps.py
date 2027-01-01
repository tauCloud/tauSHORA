#!/usr/bin/env python3
"""Trace a depth-32 write stream while the logged installer is running."""
import argparse
from bisect import bisect_right
import json
import os
from pathlib import Path
from runpy import run_path
from statistics import median
from struct import iter_unpack, unpack_from
import subprocess
import tempfile
from unittest.mock import patch

from shorafs import require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
PAGE = 4096
FIRST = 1000000
PAGES = 49152


def measure(binary, count, directory, workers):
    with driver["volume"](binary, legs=1, size=2 << 30, large=True, dirty=True) as (mount, member, _):
        with mount("--drain-log") as send:
            file = driver["create"](send)
            for pos in range(0, PAGES + 64, 64):
                driver["write"](send, file, pos * PAGE, bytes(64 * PAGE))
        trace = bytearray()
        env = {"SHORAFS_TEST_TIMELINE": str(directory),
               "SHORAFS_TEST_TIMED_LEG": str(member.with_name("write-log-0"))} if directory else {}
        with patch.dict(os.environ, env), mount("--workers", str(workers), "--kernel-cache", "--no-open",
                                               trace=trace) as send:
            ino = unpack_from("Q", send(1, 1, b"file\0"))[0]
            source, target = send.pipes
            params = (ino, 32, 1, count, 0, 0, PAGES)
            result = subprocess.run([binary / "shorafs_stress", *map(str, params)], stdin=source, stdout=target,
                                    stderr=subprocess.PIPE, timeout=90, text=True)
            require(not result.returncode, result.stderr)
            driver["sync"](send, (ino, 0))
        stats = json.loads(trace.splitlines()[-1])
        print("writes/s p50_us p99_us", result.stderr.strip(), "turns", stats["log_turns"],
              "pacing", stats["log_pacing_waits"], "retries", stats["log_retries"], flush=True)
        require(stats["log_turns"] and not stats["log_pacing_waits"] and not stats["log_retries"], stats)


def report(directory):
    spans = []
    events = []
    for file in directory.iterdir():
        held = None
        for wall, seq, cpu, io, size, voluntary, preempt, event, calls in iter_unpack("=QQQQQIIII", file.read_bytes()):
            code = chr(event)
            if code == "L":
                require(held is None, "nested installer lock")
                held = wall, cpu, voluntary, preempt, io, size
            elif code == "U":
                start, used, sleep, lost, old_io, old_size = held
                spans.append((start, wall, (cpu - used)/1000, voluntary - sleep, preempt - lost, io-old_io, size-old_size))
                held = None
            else:
                events.append((wall, code, seq, cpu, voluntary, preempt, io, size, calls, file.name))
    events.sort()
    spans.sort()
    replies = [e[0] for e in events if e[1] == "R" and e[2] >= FIRST]
    require(replies, "no logged receiver replies")
    start = replies[0] + 100_000_000
    end = start + 1_000_000_000
    require(replies[-1] >= end, "increase --count to cover one second")
    holds = [(b-a, cpu, v, p) for a, b, cpu, v, p, *_ in spans if a < end and b > start]
    require(holds, "no installer overlap")
    holds.sort()
    print("window replies", sum(start <= t < end for t in replies), "holds", len(holds),
          "median_us", round(median(h[0] for h in holds)/1000, 1), "max_us", round(holds[-1][0]/1000, 1),
          "max_cpu_us", holds[-1][1], "notifications", sum(e[1] == "s" and start <= e[0] < end for e in events))
    # Count distinct installer acquisitions overlapping one acquisition
    # attempt. Include the one in progress when the foreground arrives.
    starts = [a for a, *_ in spans]
    guards = {}
    waits = []
    for wall, code, seq, *_ in events:
        if seq < FIRST:
            continue
        if code == "g":
            guards[seq] = wall
        if code == "l":
            lo = guards.pop(seq)
            if start <= lo < end:
                first = max(0, bisect_right(starts, lo) - 1)
                overlap = [min(b, wall)-max(a, lo) for a, b, *_ in spans[first:bisect_right(starts, wall)] if b > lo]
                waits.append((len(overlap), (wall-lo)/1000, sum(overlap)/1000))
    most, delay, busy = max(waits)
    print("guard p99_us", round(sorted(w[1] for w in waits)[len(waits)*99//100], 1),
          "max_holds", most, "wait_us", round(delay, 1), "installer_us", round(busy, 1))
    labels = {"R": "return", "F": "receive", "P": "prepare", "g": "guard", "l": "edit", "B": "reply"}
    # Include instrumentation in both endpoints. The pipe receive has
    # separate length and payload reads, unlike the classic device.
    samples = {code: [] for code in labels}
    prev = None
    for event in events:
        if event[1] not in labels:
            continue
        if prev and start <= event[0] < end and prev[-1] == event[-1]:
            samples[prev[1]].append((event[0]-prev[0], event[3]-prev[3]))
        prev = event
    for code, values in samples.items():
        print(labels[code], "median_us wall cpu", *(round(median(v)/1000, 2) for v in zip(*values)))
    last = None
    gaps = []
    for i, e in enumerate(events):
        if e[1] != "R" or e[2] < FIRST:
            continue
        if last is not None and start <= e[0] < end:
            gaps.append((e[0] - events[last][0], last, i))
        last = i
    print("at_ms gap_us installer_us installer_cpu_us max_phase phase_us cpu_us sleeps preemptions body_us body_KiB")
    for gap, a, b in sorted(gaps, reverse=True)[:20]:
        lo, hi = events[a][0], events[b][0]
        overlap = [(min(y, hi)-max(x, lo), cpu, io, size) for x, y, cpu, _, _, io, size in spans if x < hi and y > lo]
        phases = [r for r in events[a:b+1] if r[1] in labels]
        require(len({r[-1] for r in phases}) == 1, "receiver changed during gap")
        elapsed, phase, cpu, sleeps, preempt = max(
            (y[0]-x[0], labels[x[1]], y[3]-x[3], y[4]-x[4], y[5]-x[5]) for x, y in zip(phases, phases[1:]))
        print(f"{(hi-start)/1e6:.3f} {gap/1000:.1f} {sum(n for n, *_ in overlap)/1000:.1f}",
              round(sum(h[1] for h in overlap)), phase, round(elapsed/1000, 1), round(cpu/1000), sleeps, preempt,
              round((phases[-1][6]-phases[0][6]+sum(h[2] for h in overlap))/1000),
              (phases[-1][7]-phases[0][7]+sum(h[3] for h in overlap))//1024)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--workers", type=int, default=32)
    parser.add_argument("--count", type=int, default=61440)
    parser.add_argument("--no-trace", action="store_true")
    parser.add_argument("--save", type=Path)
    args = parser.parse_args()
    require(args.workers > 1 and args.count >= 32, "use multiple workers and at least one full queue")
    with tempfile.TemporaryDirectory() as tmp:
        directory = args.save or Path(tmp)
        if args.save:
            directory.mkdir()
        measure(args.binary.resolve(), args.count, None if args.no_trace else directory, args.workers)
        if not args.no_trace:
            report(directory)
