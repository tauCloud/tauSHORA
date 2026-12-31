#!/usr/bin/env python3
"""Logged maintenance through the real 32-worker libfuse loop on disposable file members."""
import argparse
from contextlib import contextmanager, ExitStack
import json
import os
import socket
from pathlib import Path
from random import Random
from runpy import run_path
from statistics import median
from struct import pack
import subprocess
import tempfile
import time
from unittest.mock import patch

from shorafs import bind_log, mounted, require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
create, write, sync = (driver[k] for k in ("create", "write", "sync"))
entries = run_path(str(Path(__file__).with_name("shorafs-log-overlay.py")))["entries"]
PAGE = 4096
BATCH_MS = 30000


@contextmanager
def volume(binary, channel=None, kernel=False):
    with tempfile.TemporaryDirectory(prefix="log-service-") as tmp:
        members = [Path(tmp) / name for name in "abcd"]

        def call(*cmd):
            subprocess.run(list(map(str, cmd)), check=True, stdout=subprocess.DEVNULL, timeout=120)

        for path in members:
            call(binary / "shora", "native-member-create", path, 256, 134, 134144, PAGE)
        call(binary / "shora", "native-array-create", "raid10", "test", 130,
             "--format", 9, "--stripe-unit-kib", 64, *members)
        call(binary / "shora", "native-volume-create", "files", 130, *members)
        call(binary / "shorafs", "mkfs", "files", "--format", 3, "--metadata-pages", 65536, *members)
        logs = bind_log(binary / "shora", members, 3, True, size=4 << 30, legs=1)
        options = [*logs, "--workers", "32", "--parallel-reads"]
        if kernel:
            point = Path(tmp) / "mnt"
            point.mkdir()
            with mounted(binary / "shorafs", members, point, *options) as daemon:
                yield daemon, None, point
            return
        trace = bytearray()
        link = members[0].with_name("barrier")
        barrier = (link, channel) if channel else None
        env = {"SHORAFS_TRACE_LEG": logs[-1]} if channel else {}
        with patch.dict(os.environ, env), driver["dispatch"](
                binary / "shorafs_dispatch", members, *options, trace=trace, barrier=barrier) as send:
            driver["initialize"](send, 1 << 22)
            yield send, trace, link


def idle_commit(binary, kind):
    # No close, lookup, control or sync between admission and SIGKILL.
    # Start with the data file installed so a create cannot wake the worker.
    with driver["volume"](binary, legs=1) as (mount, member, _):
        if kind != "name":
            with mount("--drain-log") as send:
                create(send)
        expected = b""
        with driver["trace_leg"](member) as trace, mount(
                "--workers", "32", crash=True, trace=trace) as send:
            if kind == "name":
                start = time.monotonic_ns()
                create(send)
            else:
                file = driver["opened"](send, flags=os.O_RDWR)
                start = time.monotonic_ns()
                if kind == "hot":
                    write(send, file, 0, bytes(PAGE))
                expected = bytes([47]) * PAGE
                write(send, file, 0, expected)
            # Kill at the batch deadline even when placement (hot
            # data) is still a full idle interval away.
            time.sleep(BATCH_MS / 1000)
        with mount("--read-only") as send:
            driver["compare"](send, driver["opened"](send), expected)
        commits = [ns for ns, _, packet, event in driver["wait_events"](trace)
                   if ns >= start and not packet and event == "log"]
        require(commits and commits[0] - start <= BATCH_MS * 1_000_000, ("late worker commit", kind, commits))
        print(f"PASS idle {kind}, log barrier {(commits[0] - start) / 1e6:.1f} ms, SIGKILL and replay", flush=True)


def service(binary):
    # The first short stripe precedes 17 retained pages. Installing
    # the suffix early would require more than 16 funded copies.
    parent, child = socket.socketpair()
    parent.settimeout(90)
    windows = []
    with parent, child, volume(binary, child) as (send, trace, link):
        file = create(send, b"source")
        write(send, file, 0, bytes(PAGE))
        for i in range(1, 18):
            write(send, file, i * PAGE, bytes(PAGE))
            write(send, file, i * PAGE, bytes(PAGE))
        cold = 1
        for count in (100, 10000, 100000):
            while cold < count:
                length = min(count - cold, 16)
                write(send, file, (17 + cold) * PAGE, bytes(length * PAGE))
                cold += length
            dirty, hot, *_ = driver["log_stats"](send, file)
            require(dirty - hot == count * PAGE, ("wrong cold backlog", count, dirty, hot))
            start = time.monotonic_ns()
            for _ in range(1000):
                send(1, 1, b"source\0")
            windows.append((count, start, time.monotonic_ns()))

        # No more packets. A member barrier proves the worker woke
        # autonomously, committed the log and started installation.
        link.symlink_to(link.with_name("a"))
        try:
            require(parent.recv(1) == b"B", "missing deadline installation")
        finally:
            link.unlink()
            os.write(parent.fileno(), b"R")

    events = driver["wait_events"](trace)
    for count, begin, end in windows:
        turns = sum(begin <= ns <= end and event == "turn" for ns, _, _, event in events)
        require(turns <= 2, ("worker woke for lookups", count, turns))
        print(f"PASS {count} cold pages, 1000 lookups, worker turns {turns}")
    stats = json.loads(trace.splitlines()[-1])
    require(stats["log_background_batches"] and stats["log_selection_records"], "no timed installation")
    print("PASS idle deadline, scans", stats["log_selection_scans"], "records", stats["log_selection_records"])


def probe(send, point=None):
    rng = Random(4701)
    clock = driver["daemon_clock"](send.pid)

    def measure(label, count, operation):
        samples = []
        cpu = clock()
        for i in range(count):
            start = time.perf_counter_ns()
            operation(i)
            samples.append((time.perf_counter_ns() - start) / 1000)
        cpu = (clock() - cpu) / count / 1000
        print(f"{label} n={count} cpu_us={cpu:.2f} median_us={median(samples):.2f} "
              f"p99_us={sorted(samples)[int(.99 * count)]:.2f}", flush=True)

    with ExitStack() as source, ExitStack() as files:
        created = []

        def new(stack, name):
            if point:
                return stack.enter_context((point / name).open("x+b", buffering=0)).fileno()
            handle = create(send, name.encode())
            if stack is files:
                created.append(handle)
            return handle

        file = new(source, "source")

        def listing(_):
            return os.listdir(point) if point else list(entries(send))

        def put(offset, data):
            if point:
                require(os.pwrite(file, data, offset) == len(data), "short pwrite")
            else:
                write(send, file, offset, data)

        def flush(handle):
            if point:
                os.fsync(handle)
            else:
                sync(send, handle)

        measure("list-before", 50, listing)
        for i in range(32):
            put(65536 * i, bytes([i]) * 65536)
        flush(file)

        def overwrite(_):
            put(rng.randrange(512) * PAGE, rng.randbytes(PAGE))

        def synced(_):
            overwrite(_)
            if point:
                os.fdatasync(file)
            else:
                send(20, file[0], pack("QII", file[1], 1, 0))

        def append(i):
            put((2 << 20) + 512 * i, rng.randbytes(512))
            flush(file)

        def remove(i):
            name = f"f{i:04}"
            if point:
                (point / name).unlink()
            else:
                send(10, 1, name.encode() + b"\0")

        measure("overwrite-fdatasync", 600, synced)
        measure("append-sync", 600, append)
        measure("create-fsync", 300, lambda i: flush(new(files, f"f{i:04}")))
        if not point:
            print("after probe", driver["log_stats"](send, file), flush=True)
        measure("stat", 1000, lambda _: os.fstat(file) if point else send(3, file[0], bytes(16)))
        measure("list-after", 50, listing)
        measure("overwrite", 600, overwrite)
        files.close()
        for ino, fh in created:
            send(18, ino, pack("QIIQ", fh, os.O_RDWR, 0, 0))
            send(2, ino, pack("Q", 1))
        measure("unlink", 300, remove)
        require(listing(None) == ["source"], "unexpected names after probe")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--bench", action="store_true")
    parser.add_argument("--mounted", action="store_true", help="repeat the probe on a real mount")
    args = parser.parse_args()
    binary = args.bindir.resolve()
    if args.mounted:
        with volume(binary, kernel=True) as (daemon, _, point):
            probe(daemon, point)
    elif args.bench:
        with volume(binary) as (send, trace, _):
            probe(send)
        print(json.loads(trace.splitlines()[-1]))
    else:
        for kind in ("name", "cold", "hot"):
            idle_commit(binary, kind)
        service(binary)


if __name__ == "__main__":
    main()
