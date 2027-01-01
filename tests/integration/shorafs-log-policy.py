#!/usr/bin/env python3
"""Threaded write-log workloads on disposable regular files, through libfuse or a mount."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import json
import os
from pathlib import Path
from random import Random
from runpy import run_path
from struct import pack, unpack_from
import subprocess
import time

from shorafs import require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
PAGE = 4096
MIB = 1 << 20
BLOCK = b"w" * PAGE
CHUNK = b"r" * MIB
REPLACEMENT = b"s" * MIB


def timed(operation, *args):
    result = operation(*args)
    return result, time.monotonic_ns()



class Client:
    def __init__(self, stack, mount, binary, point, *options):
        self.point = point
        self.binary = binary
        self.stack = stack
        limits = dict(startup_timeout=180, shutdown_timeout=300) if point else {}
        self.send = stack.enter_context(mount("--workers", "32", "--parallel-reads", "--cache-bytes", "0",
                                              *options, kernel=bool(point), **limits))
        if point:
            self.pool = stack.enter_context(ThreadPoolExecutor(32))

    def file(self, name, create=False):
        if self.point:
            return self.stack.enter_context((self.point / name).open("x+b" if create else "r+b", buffering=0)).fileno()
        if create:
            return driver["create"](self.send, name.encode())
        return driver["opened"](self.send, name.encode(), os.O_RDWR)

    def verify(self, file, offset, data):
        if self.point:
            actual = os.pread(file, len(data), offset)
        else:
            actual = driver["read"](self.send, file, offset, len(data))
        require(actual == data, ("wrong bytes after reopen", offset))

    def sync(self, file):
        if self.point:
            os.fsync(file)
        else:
            driver["sync"](self.send, file)

    def stats(self, file):
        if self.point:
            s = json.loads(subprocess.check_output([self.binary / "shorafs", "cache", "stats", self.point / "file"]))
            return tuple(s["log_" + key] for key in ("dirty_bytes", "retained_bytes", "batches", "pages",
                                                     "pacing_waits", "refused_waits"))
        s = driver["log_stats"](self.send, file)
        p = driver["log_stats"](self.send, file, profile=True)
        return s[0], s[1], s[5], s[6], p[4], p[6]

    def batch(self, requests, samples):
        # At most 32 packets before receiving the replies. One large
        # request goes last so blocked pipe writers cannot starve readers.
        pending = {}
        for key, file, offset, data in requests:
            start = time.monotonic_ns()
            if self.point:
                if isinstance(data, int):
                    token = self.pool.submit(timed, os.pread, file, data, offset)
                else:
                    token = self.pool.submit(timed, os.pwrite, file, data, offset)
            elif isinstance(data, int):
                token = self.send(15, file[0], pack("QQIIQII", file[1], offset, data, 0, 0, 0, 0), wait=False)
            else:
                token = driver["write"](self.send, file, offset, data, wait=False)
            pending[token] = start, key, data
        while pending:
            if self.point:
                token = next(iter(pending))
                reply, done = token.result()
            else:
                buf = self.send.receive()
                size, code, token = unpack_from("IiQ", buf)
                require(size == len(buf) and not code, ("reply", size, code))
                reply = buf[16:]
                done = time.monotonic_ns()
            start, key, data = pending.pop(token)
            samples[key].append((done - start) / 1e6)
            if isinstance(data, int):
                require(reply == CHUNK[:data], "wrong stream data")
            else:
                count = reply if self.point else unpack_from("I", reply)[0]
                require(count == len(data), "short write")


def report(label, data, elapsed, size):
    if data:
        data.sort()
        p = [round(data[(len(data) - 1) * i // 100], 3) for i in (50, 95, 99, 100)]
        print(label, len(data), round(len(data) * size / elapsed, 1), "p50/95/99/max_ms", p, flush=True)


def workload(client, args, kind, rate):
    file = client.file("file")
    stream = client.file("stream") if kind in ("read", "write", "random") else None
    samples = [[], []]
    transition = None
    next_probe = 0
    phases = [[], [], []]
    rng = Random(4753)
    start = time.monotonic()
    while time.monotonic() - start < args.seconds:
        elapsed = time.monotonic() - start
        batch = []
        if kind == "random":
            batch = [(1, stream, rng.randrange(65536) * PAGE, PAGE) for _ in range(rate)]
        else:
            active = kind in ("read", "write") and (not rate or len(samples[1]) <= elapsed * rate)
            if not args.iops or len(samples[0]) <= elapsed * args.iops:
                for _ in range(32 - active):
                    batch.append((0, file, rng.randrange(65536) * PAGE, BLOCK))
            if active:
                batch.append((1, stream, len(samples[1]) % 256 * MIB, MIB if kind == "read" else REPLACEMENT))
        if batch:
            client.batch(batch, samples)
            if kind == "overload":
                if transition is None and elapsed >= next_probe:
                    if any(client.stats(file)[-2:]):
                        transition = elapsed
                    # The mounted probe launches a separate stats client.
                    next_probe = elapsed + .1 if client.point else elapsed
                phase = 0 if transition is None else 1 if elapsed - transition < 1 else 2
                phases[phase].extend(samples[0][-len(batch):])
        else:
            time.sleep(.0002)
    elapsed = time.monotonic() - start
    report("random_IOPS", samples[0], elapsed, 1)
    report(kind + ("_IOPS" if kind == "random" else "_MiB/s"), samples[1], elapsed, 1)
    for label, data in zip(("before", "first gated second", "after"), phases):
        if data:
            data.sort()
            print(label, len(data), "p50/95/99/max_ms",
                  [round(data[(len(data) - 1) * i // 100], 3) for i in (50, 95, 99, 100)], flush=True)
    client.sync(file)
    stats = client.stats(file)
    print("dirty hot batches pages paced refused", *stats, flush=True)
    if kind == "burst" and args.log_mib >= 1024 and len(samples[0]) <= 40000:
        require(stats[-2:] == (0, 0), "paced or refused a short burst")
    require(samples[1 if kind == "random" else 0], "no foreground samples")


def sustained(client, args, kind):
    """One outstanding foreground request, with up to 31 scatter writes per batch."""
    file, stream = client.file("file"), client.file("stream")
    samples = [[], []]
    rng = Random(47)
    start = time.monotonic()

    def scatter(i):
        return 0, file, i * 7919 % 131072 * PAGE, BLOCK

    while time.monotonic() - start < args.seconds:
        elapsed = time.monotonic() - start
        first = len(samples[0])
        count = min(31, int(elapsed * args.iops) + 1 - first)
        batch = [scatter(first + i) for i in range(count)]
        if kind == "random":
            batch.append((1, stream, rng.randrange(131072) * PAGE, PAGE))
        elif len(samples[1]) <= elapsed * 40:
            data = MIB if kind == "read" else REPLACEMENT
            batch.append((1, stream, len(samples[1]) % 512 * MIB, data))
        if batch:
            client.batch(batch, samples)
        else:
            time.sleep(.0002)
    elapsed = time.monotonic() - start
    require(all(samples), "no sustained foreground or scatter traffic")
    report("scatter_IOPS", samples[0], elapsed, 1)
    report(kind + ("_IOPS" if kind == "random" else "_MiB/s"), samples[1], elapsed, 1)
    prior = client.stats(file)
    print("dirty hot batches pages paced refused", *prior, flush=True)

    # Bracket the first pacing wait or refusal. Allow two rings of
    # offers on hosts where the installer can keep up with the client.
    burst = [[]]
    lower = 0
    while lower < args.log_mib * 512:
        for _ in range(32 if client.point else 8):
            first = len(samples[0]) + len(burst[0])
            client.batch([scatter(first + i) for i in range(32)], burst)
        if client.stats(file)[-2:] != prior[-2:]:
            break
        lower = len(burst[0])
    upper = len(burst[0]) - 1 if lower < len(burst[0]) else "limit"
    print("writes before pacing or retry", lower, "to", upper, flush=True)
    client.sync(file)


def small_files(mount, binary, point, count):
    with ExitStack() as stack:
        client = Client(stack, mount, binary, point)
        start = time.monotonic()
        for i in range(count):
            name = f"small-{i}"
            page = bytes([1 + i % 251]) * PAGE
            if point:
                with (point / name).open("xb", buffering=0) as f:
                    require(f.write(page) == PAGE, "short create")
            else:
                handle = driver["create"](client.send, name.encode())
                driver["write"](client.send, handle, 0, page)
                client.send(18, handle[0], pack("QIIQ", handle[1], os.O_RDWR, 0, 0))
            if (i + 1) % 10000 == 0:
                print(i + 1, "files", round(time.monotonic() - start, 2), "s", flush=True)
        client.sync(client.file("small-0"))
    with ExitStack() as stack:
        cold = Client(stack, mount, binary, point)
        for i in [*range(0, count, 997), count - 1]:
            cold.verify(cold.file(f"small-{i}"), 0, bytes([1 + i % 251]) * PAGE)
    print("PASS", count, "creates and sampled replay", flush=True)


def exercise(args, kind, rate):
    binary = args.bindir.resolve()
    with driver["volume"](binary, legs=1, size=args.log_mib * MIB, large=True, dirty=True) as (mount, member, _):
        point = member.with_name("mnt") if args.mounted else None
        if kind == "files":
            return small_files(mount, binary, point, args.files)
        with ExitStack() as stack:
            seed = Client(stack, mount, binary, point, "--drain-log")
            if kind in ("burst", "overload"):
                seed.batch([(0, seed.file("file", True), 256 * MIB - PAGE, CHUNK[:PAGE])], [[]])
            else:
                for name in ("file", "stream"):
                    file = seed.file(name, True)
                    for i in range(512 if args.sustained else 256):
                        seed.batch([(0, file, i * MIB, CHUNK)], [[]])
        print(kind, rate, flush=True)
        with ExitStack() as stack:
            client = Client(stack, mount, binary, point)
            if kind == "random" and not args.sustained:
                file = client.file("file")
                for i in range(128):
                    client.batch([(0, file, (32 * i + j) * 7919 % 65536 * PAGE, BLOCK) for j in range(32)], [[]])
            if args.sustained:
                sustained(client, args, kind)
            else:
                workload(client, args, kind, rate)
            if kind == "burst":
                time.sleep(args.idle)
                print("after idle", *client.stats(client.file("file")), flush=True)
                workload(client, args, kind, rate)
        with ExitStack() as stack:
            restart = Client(stack, mount, binary, point)
            if kind in ("read", "write", "random"):
                restart.verify(restart.file("stream"), 0, REPLACEMENT if kind == "write" else CHUNK)
            first = 0 if kind == "random" or args.sustained else Random(4753).randrange(65536)
            restart.verify(restart.file("file"), first * PAGE, BLOCK)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--mounted", action="store_true")
    parser.add_argument("--sustained", action="store_true", help="follow foreground traffic with a scatter burst")
    parser.add_argument("--seconds", type=float, default=5)
    parser.add_argument("--idle", type=float, default=30)
    parser.add_argument("--log-mib", type=int, default=4096)
    parser.add_argument("--iops", type=int, default=10000)
    parser.add_argument("--files", type=int, default=100000)
    parser.add_argument("--case", choices=("mix", "read", "write", "random", "burst", "overload", "files"),
                        default="mix")
    args = parser.parse_args()
    if args.sustained:
        if args.case not in ("random", "read", "write"):
            parser.error("--sustained requires --case random, read or write")
        work = [(args.case, 1 if args.case == "random" else 40)]
    elif args.case in ("mix", "read", "write"):
        modes = ("read", "write") if args.case == "mix" else (args.case,)
        work = [(mode, rate) for mode in modes for rate in (50, 200, 0)]
    elif args.case == "random":
        work = [("random", d) for d in (1, 32)]
    else:
        work = [(args.case, args.iops)]
    # A fresh fixture per rate removes inherited backlog, fragmentation
    # and cache state. Reopen each dirty log before disposing of it.
    for kind, rate in work:
        exercise(args, kind, rate)
