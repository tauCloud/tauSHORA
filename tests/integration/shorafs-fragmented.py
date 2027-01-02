#!/usr/bin/env python3
"""Paired cold scans after logged random overwrites on disposable regular files."""
import argparse
from collections import deque
from concurrent.futures import ThreadPoolExecutor
from importlib import import_module
import json
from mmap import mmap
import os
from pathlib import Path
from random import Random
import select
import socket
from struct import pack, unpack_from
import subprocess
import tempfile
from time import monotonic
from unittest.mock import patch

from shorafs import bind_log, mounted, require

reads = import_module("shorafs-reads")
protocol = reads.protocol
PAGE, MIB = reads.PAGE, reads.MIB
FLAGS = ["--kernel-cache", "--no-open", "--workers", "32", "--parallel-reads", "--path-stats"]


def packet(at, n):
    return pack("QQIIQII", 0, at, n, 0, 0, os.O_RDWR | os.O_DIRECT, 0)


def lookup(send):
    protocol.initialize(send, protocol.NO_OPEN | (1 << 22))
    return unpack_from("Q", send(1, 1, b"base\0"))[0]


def rewrite(binary, members, point, logs, data, pages, dispatch):
    options = [*logs, *FLAGS, "--drain-log"]
    if dispatch:
        with protocol.dispatch(binary / "shorafs_dispatch", members, *options, timeout=300) as send:
            ino = lookup(send)
            for at in pages:
                reply = send(16, ino, packet(at, PAGE) + data[at:at + PAGE])
                require(unpack_from("I", reply)[0] == PAGE, "short overwrite")
            send(20, ino, pack("QII", 0, 0, 0))
    else:
        with (mounted(binary / "shorafs", members, point, *options, stats=subprocess.DEVNULL,
                      shutdown_timeout=180), mmap(-1, PAGE) as buf):
            fd = os.open(point / "base", os.O_RDWR | os.O_DIRECT)
            try:
                for at in pages:
                    buf[:] = data[at:at + PAGE]
                    require(os.pwrite(fd, buf, at) == PAGE, "short overwrite")
                os.fsync(fd)
            finally:
                os.close(fd)


def requests(job, size, rewritten):
    rng = Random(47)
    half = size // 2
    if job == "random":
        for _ in range(4096):
            yield rng.randrange(size * MIB // PAGE) * PAGE, PAGE, False
        return
    if job.startswith("writes"):
        targets = [at for at in rewritten if at >= half * MIB]
    if job == "two":
        for i in range(half):
            yield i * MIB, MIB, False
            yield (i + half) * MIB, MIB, False
        return
    for i in range(half if job == "writes" else size):
        yield i * MIB, MIB, False
        if job == "points":
            yield rng.randrange(size * MIB // PAGE) * PAGE, PAGE, False
        if job.startswith("writes"):
            # The short scan stops before the writes. The long one
            # crosses them. Identical bytes keep the oracle valid.
            yield rng.choice(targets), PAGE, True


def trial(binary, members, point, logs, data, dispatch, job, rewritten, control=False, cold=False):
    work = list(requests(job, len(data) // MIB, rewritten))
    options = [*logs, *FLAGS]
    if logs:
        options.append("--drain-log")
    if cold:
        options.extend(["--index-cache-pages", "16"])
    if control:
        options[options.index("--parallel-reads")] = "--no-parallel-reads"
    trace = bytearray()
    depth = 16 if job == "one" else 32
    latencies = []
    if dispatch:
        with protocol.dispatch(binary / "shorafs_dispatch", members, *options, trace=trace, timeout=300) as send:
            ino = lookup(send)
            pending = {}
            replies = deque()

            def receive():
                reply, finished = replies.popleft().result()
                _, error, seq = unpack_from("IiQ", reply)
                at, n, write, start = pending.pop(seq)
                if n == PAGE:
                    latencies.append(finished - start)
                require(not error, f"request failed at {at}")
                if write:
                    require(unpack_from("I", reply, 16)[0] == n, "short side write")
                else:
                    require(reply[16:] == data[at:at + n], f"bad reply at {at}")

            # Drain replies while sending. The next write packet may
            # otherwise block behind a full pipe of read replies.
            with ThreadPoolExecutor(1) as receiver:
                begin = monotonic()
                for at, n, write in work:
                    buf = packet(at, n)
                    if write:
                        buf += data[at:at + n]
                    start = monotonic()
                    seq = send(16 if write else 15, ino, buf, wait=False)
                    replies.append(receiver.submit(lambda: (send.receive(), monotonic())))
                    pending[seq] = at, n, write, start
                    if len(pending) == depth:
                        receive()
                while pending:
                    receive()
            if cold:
                size = 112
                cmd = (2 << 30) | (size << 16) | (ord("S") << 8) | 0xb8
                reply = send(39, ino, pack("QIIQII", 0, 0, cmd, 0, 0, size))
                counts = unpack_from("14Q", reply, 16)
                require(counts[0] == counts[9] > 0, "incomplete windows in live status")
            elapsed = monotonic() - begin
            if job.startswith("writes"):
                send(20, ino, pack("QII", 0, 0, 0))
    else:
        report = point.parent / "reads.log"
        with (report.open("wb") as output,
              mounted(binary / "shorafs", members, point, *options, stats=output, shutdown_timeout=180),
              ThreadPoolExecutor(depth) as pool):
            fd = os.open(point / "base", os.O_RDWR | os.O_DIRECT)

            def issue(request):
                at, n, write = request
                with mmap(-1, n) as buf:
                    start = monotonic()
                    if write:
                        buf[:] = data[at:at + n]
                        require(os.pwrite(fd, buf, at) == n, "short side write")
                    else:
                        require(os.preadv(fd, [buf], at) == n, "short direct read")
                        require(buf[:] == data[at:at + n], f"bad direct read at {at}")
                    if n == PAGE:
                        latencies.append(monotonic() - start)

            try:
                begin = monotonic()
                list(pool.map(issue, work))
                elapsed = monotonic() - begin
                if job.startswith("writes"):
                    os.fsync(fd)
            finally:
                os.close(fd)
        trace = report.read_bytes()
    stats, = [json.loads(line) for line in trace.splitlines() if line.startswith(b"{")]
    require(not stats["request_read_errors"], "read errors")
    if cold:
        require(counts[10] == stats["fragment_metadata_pages"], "wrong live metadata count")
    side = sorted(latencies)[(99 * len(latencies) - 1) // 100] * 1000 if latencies else 0
    amount = len(work) if job == "random" else sum(n == MIB for _, n, _ in work)
    events = [line.decode() for line in trace.splitlines() if line.startswith(b"scan bytes=")
              or (job.startswith("writes") and line.startswith(b"log turn reason="))]
    return stats, amount / elapsed, side, events


def unmount_during_scan(binary, members, logs, data):
    # EOF stops the receiver while a callback has dropped the sequencer
    # and is blocked in a merged member command. The pool must join it.
    link = members[0].with_name("held")
    parent, child = socket.socketpair()
    parent.settimeout(30)
    trace = bytearray()
    with (parent, child, protocol.dispatch(binary / "shorafs_dispatch", members, *logs, *FLAGS,
                                           scan_barrier=(link, child), trace=trace) as send):
        ino = lookup(send)
        for at in range(0, 3 * MIB, MIB):
            require(send(15, ino, packet(at, MIB)) == data[at:at + MIB], "bad warm-up read")
        link.symlink_to(members[0])
        pending = send(15, ino, packet(3 * MIB, MIB), wait=False)
        require(parent.recv(1) == b"B", "no merged member read")
        link.unlink()
        send.pipes[1].close()
        require(not select.select([send.pipes[0]], [], [], 0.1)[0], "unmount abandoned a live scan")
        os.write(parent.fileno(), b"R")
        reply = send.receive()
        require(unpack_from("=iQ", reply, 4) == (0, pending) and reply[16:] == data[3 * MIB:4 * MIB],
                "lost read during unmount")
    stats, = [json.loads(line) for line in trace.splitlines() if line.startswith(b"{")]
    require(stats["fragment_started"] == stats["fragment_windows"] == stats["fragment_filled"] == 1,
            "unmount missed the scan")
    print("PASS unmount during member scan", flush=True)


def exercise(args, root):
    binary = args.bin
    members = [root / name for name in "abcd"]
    point = root / "mnt"
    point.mkdir()

    def call(*cmd):
        subprocess.run(list(map(str, cmd)), check=True, stdout=subprocess.DEVNULL, timeout=240)

    for path in members:
        call(binary / "shora", "native-member-create", path, 256, 12, 1024, PAGE)
    call(binary / "shora", "native-array-create", "raid10", "test", 8, "--format", 9,
         "--stripe-unit-kib", 64, *members)
    call(binary / "shora", "native-volume-create", "files", 8, *members)
    call(binary / "shorafs", "mkfs", "files", "--format", 3, "--metadata-pages", 65536, *members)
    logs = bind_log(binary / "shora", members, 3, True, size=4 << 30, legs=1)
    data = bytearray(args.mib * MIB)
    order = list(range(0, len(data), PAGE))
    for at in order:
        data[at:at + PAGE] = pack("Q", at) * (PAGE // 8)
    Random(620).shuffle(order)
    writes = ((at, data[at:at + MIB]) for at in range(0, len(data), MIB))
    reads.seed_files(binary, members, point, args.dispatch, [("base", writes)], [*logs, "--drain-log"])
    previous = 0
    for percent in ((35,) if args.offline else (0, 5, 35, 70)):
        end = len(order) * percent // 100
        if end:
            positions = order[previous:end]
            for at in positions:
                data[at:at + PAGE] = pack("Q", ~at & ((1 << 64) - 1)) * (PAGE // 8)
            rewrite(binary, members, point, logs, data, positions, args.dispatch)
        previous = end
        if args.offline:
            cli = binary / "shora"
            call(binary / "shorafs", "check", "files", *logs, *members)
            call(cli, "fs", "log-detach", "files", "--profile", "--single", logs[1], *members)
            report = json.loads(subprocess.check_output([cli, "fs", "fsck", "files", *members], timeout=240))
            require(report["clean"] and report["data_bytes"] == len(data) and report["extents"] > 1, report)
            trial(binary, members, point, [], data, args.dispatch, "one", [])
            fresh = root / "fresh"
            call(cli, "fs", "log-create", fresh, 4 << 30)
            call(cli, "fs", "log-bind", "files", "--log-block", 512, "--single", fresh, *members)
            call(cli, "fs", "log-detach", "files", "--single", fresh, *members)
            call(binary / "shorafs", "check", "files", *members)
            print(f"PASS detach, fsck, readback and rebind, {report['extents']} extents", flush=True)
            return
        if percent == 35 and args.dispatch:
            unmount_during_scan(binary, members, logs, data)
        jobs = ["one", "two", "random", "points", "writes", "writes-end"] if percent == 35 else ["one"]
        for job in jobs:
            builds = [("before", args.before), ("after", binary)]
            if job.startswith("writes") and args.control:
                builds.insert(0, ("control", binary))
            for label, build in builds:
                if build is None:
                    continue
                stats, rate, side, trace = trial(build, members, point, logs, data, args.dispatch, job,
                                                 order[:end], label == "control")
                unit = "IOPS" if job == "random" else "MiB/s"
                peak = stats.get("fragment_peak_bytes", 0)
                windows = stats.get("fragment_windows", 0)
                print(f"{percent}% {job} {label} {rate:.2f} {unit}, {stats['stripe_member_reads']} commands,"
                      f" {stats['stripe_member_read_bytes']/MIB:.2f} MiB, {windows} windows, peak {peak/MIB:.2f} MiB,"
                      f" side p99 {side:.2f} ms, {stats['log_background_batches']} background,"
                      f" {stats['log_retries']} retries, max hint {stats.get('request_read_hint_max_ns', 0)/1e6:.2f} ms",
                      flush=True)
                for line in trace:
                    print(f"{percent}% {job} {label} {line}", flush=True)
                if label == "after" and job == "random":
                    require(not windows, "point reads trained a scan")
                if label == "after" and job == "one":
                    require(bool(windows) == bool(percent), "wrong scan admission")
                    require(peak <= 512 * MIB, "scan budget exceeded")
                    if percent:
                        require(stats["stripe_member_reads"] < 12 * args.mib, "lost physical merging")
    if args.dispatch:
        # Retire the in-memory slot table before forcing a cold scan.
        with patch.dict(os.environ, SHORAFS_TEST_FOLD="1"):
            rewrite(binary, members, point, logs, data, order[:1], True)
        stats, rate, _, _ = trial(binary, members, point, logs, data, True, "one", [], cold=True)
        pages = stats["fragment_metadata_pages"]
        require(pages > 1024 or args.mib == 128, "cold scan did not exercise metadata pressure")
        require(stats["fragment_started"] == stats["fragment_filled"] > 0, "cold window abandoned")
        require(stats["fragment_peak_bytes"] <= 512 * MIB, "cold scan exceeded its budget")
        print(f"PASS cold scan, {pages} metadata pages, {stats['fragment_filled']} windows, {rate:.2f} MiB/s",
              flush=True)
    call(binary / "shorafs", "check", "files", *logs, *members)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("--control", action="store_true", help="also run writes with --no-parallel-reads")
    parser.add_argument("--before", type=Path, help="original release binaries")
    parser.add_argument("--mib", type=int, default=256, choices=(128, 256, 512, 1024))
    parser.add_argument("--offline", action="store_true", help="detach and check the 35% rewrite fixture")
    parser.add_argument("--dispatch", action="store_true", help="use libfuse packets instead of a mount")
    with tempfile.TemporaryDirectory(prefix="fragmented-") as tmp:
        exercise(parser.parse_args(), Path(tmp))
