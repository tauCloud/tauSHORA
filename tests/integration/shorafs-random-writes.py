#!/usr/bin/env python3
"""Scatter direct writes over a dense base, then verify both changed and untouched bytes."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import mmap
import os
import subprocess
from pathlib import Path
from random import Random
from runpy import run_path
from statistics import median
from struct import pack, unpack_from
import tempfile
import time

from shorafs import require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
PAGE = 4096
PAGES = 131072
DEPTH = 32
FLAGS = os.O_RDWR | os.O_DIRECT


def image(pos):
    return pack("<Q", pos + 1) * (PAGE // 8)


def packets(send, positions):
    handle = driver["opened"](send, flags=FLAGS)
    pending = {}
    times = []

    def complete():
        size, error, seq, count = unpack_from("IiQI", send.receive())
        require((size, error, count) == (24, 0, PAGE), "bad WRITE reply")
        times.append(time.monotonic_ns() - pending.pop(seq))

    for pos in positions:
        if len(pending) == DEPTH:
            complete()
        start = time.monotonic_ns()
        seq = driver["write"](send, handle, pos * PAGE, image(pos), flags=FLAGS, wait=False)
        pending[seq] = start
    while pending:
        complete()
    driver["sync"](send, handle)
    return times


def mounted(path, positions):
    fd = os.open(path, FLAGS)

    def writer(lane):
        times = []
        with mmap.mmap(-1, PAGE) as data:
            for pos in positions[lane::DEPTH]:
                data[:] = image(pos)
                start = time.monotonic_ns()
                require(os.pwrite(fd, data, pos * PAGE) == PAGE, "short direct write")
                times.append(time.monotonic_ns() - start)
        return times

    try:
        with ThreadPoolExecutor(DEPTH) as pool:
            times = [ns for lane in pool.map(writer, range(DEPTH)) for ns in lane]
        os.fsync(fd)
        return times
    finally:
        os.close(fd)


def check_profile(stats):
    turns = stats["log_turns"]
    wall = stats["log_turn_ns"]
    stages = stats["log_stages"]
    require(turns >= stats["log_background_batches"] and stats["log_worker_cpu_ns"] > 0, stats)
    require(sum(stats["log_turn_sizes"].values()) == turns and stats["log_gaps"] == turns - 1, stats)
    require(wall > 0 and abs(sum(t["ns"] for t in stages.values()) - wall) < .02 * wall, stats)
    for name in ("select", "commit_before", "freeze", "replay", "pack", "tree", "seal", "append",
                 "index_build", "index_write", "flush", "index_compare", "certificate", "paths",
                 "pack_check", "refresh", "retire", "commit_after", "floor", "cleanup"):
        require(stages[name]["count"] and stages[name]["ns"], (name, stats))
    for kind in ("ring_bytes", "frames", "append_pages", "slots"):
        require(0 <= stats["log_min_free_" + kind] < 2**63, stats)
    require(stats["log_min_free_slots"] < 24 * 131072 and stats["log_min_free_frames"] < 927690, stats)
    require(stats["log_peak_slots_percent"] >= stats["log_peak_frames_percent"], stats)


def exercise(binary, kernel):
    positions = Random(12345).sample(range(PAGES), PAGES // 2)
    with driver["volume"](binary, legs=1, size=4 << 30, large=True, dirty=True) as (mount, member, detach):
        chunk = bytes(1 << 20)
        with mount("--drain-log") as send:
            handle = driver["create"](send)
            for offset in range(0, PAGES * PAGE, len(chunk)):
                driver["write"](send, handle, offset, chunk)
        options = ("--workers", str(DEPTH), "--drain-log")
        trace = bytearray()
        path = member.with_name("mnt") / "file"
        with tempfile.TemporaryFile() as log:
            kwargs = dict(stats=log, shutdown_timeout=180) if kernel else dict(trace=trace)
            with mount(*options, kernel=kernel, **kwargs) as send:
                start = time.monotonic()
                times = mounted(path, positions) if kernel else packets(send, positions)
                synced = time.monotonic()
                # Exercise the shared worker before the final exclusive drain.
                # An idle suffix below the cold trigger can wait for close.
                handle = None if kernel else driver["opened"](send)
                while True:
                    if kernel:
                        stats = subprocess.check_output([binary / "shorafs", "cache", "stats", path], timeout=60)
                        live = json.loads(stats)
                        dirty = live["log_dirty_bytes"]
                    else:
                        dirty = driver["log_stats"](send, handle)[0]
                    if dirty < 64 * PAGE:
                        if kernel:
                            check_profile(live)
                            snapshot = live["log_turn_ns"]
                        else:
                            snapshot = driver["log_stats"](send, handle, profile=True)[1]
                        break
                    require(time.monotonic() - synced < 300, "worker did not retire the backlog")
                    time.sleep(.1)
            elapsed = time.monotonic() - start
            if kernel:
                log.seek(0)
                trace.extend(log.read())
        stats = json.loads(trace.splitlines()[-1])
        check_profile(stats)
        require(0 < snapshot <= stats["log_turn_ns"], "lost live turn counters at unmount")
        require(stats["log_pages"] == len(positions) and not stats["log_dirty_bytes"]
                and stats["log_background_batches"] >= 4, stats)
        print(f'{len(times)} writes, p50 {median(times)/1e6:.3f} ms p99 {sorted(times)[len(times)*99//100]/1e6:.3f} ms, '
              f'through sync {synced-start:.3f} s, through drain {elapsed:.3f} s, {stats["log_batches"]} batches')
        changed = set(positions)
        with mount("--read-only") as send:
            handle = driver["opened"](send)
            for first in range(0, PAGES, 256):
                expected = b"".join(image(i) if i in changed else bytes(PAGE) for i in range(first, first + 256))
                require(driver["read"](send, handle, first * PAGE, len(chunk)) == expected, ("wrong data", first))
        # Detach audits the entire fragmented file on all four members.
        detach(timeout=300, profile=True)
        print("PASS random overwrites, drain, reopen and detach")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--mounted", action="store_true")
    args = parser.parse_args()
    exercise(args.bindir.resolve(), args.mounted)
