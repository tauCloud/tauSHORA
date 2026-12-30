#!/usr/bin/env python3
"""Cold direct reads on four disposable RAID10 file members."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from importlib import import_module
import json
import os
import socket
from pathlib import Path
from struct import pack, unpack_from
import subprocess
import tempfile
from threading import Barrier
import time

from shorafs import bind_log, mounted, require

barriers = import_module("shorafs-barriers")
protocol = import_module("shorafs-kernel-cache")
PAGE, UNIT, MIB = 4096, 65536, 1 << 20


def trial(binary, members, point, dispatch, data, flags, depth, size, offsets):
    trace = bytearray()
    if dispatch:
        with protocol.dispatch(binary / "shorafs_dispatch", members, *flags, trace=trace) as send:
            protocol.initialize(send)
            ino = unpack_from("Q", send(1, 1, b"base\0"))[0]
            fh = unpack_from("Q", send(14, ino, bytes(8)))[0]
            pending = {}

            def receive():
                reply = send.receive()
                _, error, seq = unpack_from("IiQ", reply)
                at = pending.pop(seq)
                require(not error and reply[16:] == data[at:at + size], f"wrong reply at {at}")

            for at in offsets:
                packet = pack("QQIIQII", fh, at, size, 0, 0, 0, 0)
                pending[send(15, ino, packet, wait=False)] = at
                if len(pending) == depth:
                    receive()
            while pending:
                receive()
    else:
        report = point.parent / "reads.log"
        with (report.open("wb") as log, mounted(binary / "shorafs", members, point, *flags, stats=log),
              (point / "base").open("rb", buffering=0) as src, ThreadPoolExecutor(depth) as pool):
            start = Barrier(depth, timeout=60)

            def worker(i):
                start.wait()
                for at in offsets[i::depth]:
                    require(os.pread(src.fileno(), size, at) == data[at:at + size], f"wrong read at {at}")

            list(pool.map(worker, range(depth)))
        trace = report.read_bytes()
    stats, = [json.loads(line) for line in trace.splitlines() if line.startswith(b"{")]
    require(not stats["request_read_errors"], "read failed")
    return stats


def blocked_read(binary, members, logs, data):
    """An O_DSYNC overwrite must reply before we allow the member read to finish."""
    parent, child = socket.socketpair()
    parent.settimeout(10)
    link = members[0].with_name("held")
    options = [*logs, "--workers", "4"]
    after = b"W" * PAGE
    with (parent, child, protocol.dispatch(binary / "shorafs_dispatch", members, *options,
                                           read_barrier=(link, child), crash=True) as send):
        protocol.initialize(send)
        ino = unpack_from("Q", send(1, 1, b"base\0"))[0]
        flags = os.O_RDWR | os.O_DSYNC
        fh = unpack_from("Q", send(14, ino, pack("II", flags, 0)))[0]
        packet = pack("QQIIQII", fh, 0, PAGE, 0, 0, flags, 0)
        link.symlink_to(members[0])
        pending = send(15, ino, packet, wait=False)
        require(parent.recv(1) == b"B", "no cold member read")
        link.unlink()
        other = pack("QQIIQII", fh, UNIT, PAGE, 0, 0, flags, 0)
        require(send(15, ino, other) == data[UNIT:UNIT + PAGE], "independent reader stalled")
        require(unpack_from("I", send(16, ino, packet + after))[0] == PAGE, "short overwrite")
        require(send(15, ino, packet) == after, "missed pending log page")
        os.write(parent.fileno(), b"R")
        reply = send.receive()
        require(unpack_from("=iQ", reply, 4) == (0, pending) and reply[16:] == after, "stale completion")
    with protocol.dispatch(binary / "shorafs_dispatch", members, *logs, "--read-only") as send:
        protocol.initialize(send)
        ino = unpack_from("Q", send(1, 1, b"base\0"))[0]
        fh = unpack_from("Q", send(14, ino, bytes(8)))[0]
        require(send(15, ino, pack("QQIIQII", fh, 0, PAGE, 0, 0, 0, 0)) == after, "lost synced write")
    print("PASS held member read, O_DSYNC overwrite and daemon loss")


def mounted_races(fs, members, point, data, logs):
    path = point / "base"
    expected = bytearray(data)
    with (mounted(fs, members, point, *logs, "--workers", "4"), path.open("r+b", buffering=0) as src,
          ThreadPoolExecutor(4) as pool):
        fd = src.fileno()
        pin = json.loads(subprocess.check_output([fs, "cache", "pin", path, "0", str(PAGE)]))
        require(pin["pinned"] == PAGE, "missing pin")
        barrier = Barrier(4, timeout=60)

        def read(at):
            barrier.wait()
            return os.pread(fd, PAGE, at)

        # Race a single callback against three direct readers. Each
        # reader must observe one complete version of the changed page.
        # On a log mount cross the worker's 64-page threshold.
        writes = 96 if logs else 8
        for i in range(writes + 1):
            truncate = i == writes
            at = len(expected) - PAGE if truncate else i * (3 * UNIT if logs else MIB)
            before = bytes(expected[at:at + PAGE])
            after = b"" if truncate else bytes([i + 1]) * PAGE
            waiting = [pool.submit(read, at) for _ in range(3)]
            barrier.wait()
            if truncate:
                os.ftruncate(fd, at)
            else:
                require(os.pwrite(fd, after, at) == PAGE, "short overwrite")
            expected[at:at + PAGE] = after
            for task in waiting:
                require(task.result() in (before, after), "torn page")
            require(os.pread(fd, PAGE, at) == after, "stale read after mutation")
        os.fsync(fd)
        if logs:
            deadline = time.monotonic() + 60
            while not json.loads(subprocess.check_output([fs, "cache", "stats", path]))["log_background_batches"]:
                require(time.monotonic() < deadline, "no background installation")
                time.sleep(.05)
        subprocess.run([fs, "gc", path], check=True, stdout=subprocess.DEVNULL, timeout=120)
        require(path.read_bytes() == expected, "post-collection mismatch")
    with mounted(fs, members, point, *logs, "--read-only"):
        require(path.read_bytes() == expected, "recovered bytes differ")
    print("PASS pin, overwrite, truncate, collection and cold remount")


def exercise(binary, version, dispatch, logged):
    with tempfile.TemporaryDirectory(prefix="shorafs-reads-") as work:
        root = Path(work)
        members = barriers.fixture.prepare(binary, root, "raid10", version)
        point = root / "mnt"
        point.mkdir()
        fs = binary / "shorafs"
        data = b"".join(pack("I", i) * (PAGE // 4) for i in range(32 * MIB // PAGE))
        if dispatch:
            barriers.packets(binary / "shorafs_dispatch", members, "base", data, 0, True, False, ())
        else:
            with mounted(fs, members, point), (point / "base").open("xb", buffering=0) as dst:
                barriers.write_aligned(dst, data)
                os.fsync(dst.fileno())

        logs = bind_log(binary / "shora", members, version, logged)

        def cold(depth, size, offsets, options=()):
            flags = [*logs, "--workers", "4", "--path-stats", *options]
            if version == 3 and not logged:
                tier = root / "tier"
                subprocess.run([binary / "shora", "cache-file-create", tier, "64"],
                               check=True, stdout=subprocess.DEVNULL, timeout=60)
                flags.extend(barriers.stages(root))
                flags.extend(["--split-cache-bytes", str(64 * MIB), "--tier", tier])
            report = trial(binary, members, point, dispatch, data, flags, depth, size, offsets)
            if version == 3 and not logged:
                for name in ("file", "stripe", "tier"):
                    (root / name).unlink()
            return report

        scattered = [(i * 61 % 512) * UNIT + i % 16 * PAGE for i in range(32)]
        pairs = [(at // UNIT) * UNIT + j * PAGE for at in scattered[:16] for j in range(2)]
        for options, enabled in (([], True), (["--no-parallel-reads"], False),
                                 (["--parallel-reads", "--fair-requests"], True)):
            for depth, offsets, count in ((1, pairs, 16), (32, scattered, 32)):
                stats = cold(depth, PAGE, offsets, options)
                require(bool(stats.get("parallel_reads")) == enabled, f"wrong read policy {options}")
                hints = stats.get("request_read_hints", 0)
                require(stats["stripe_member_reads"] == count,
                        f"wrong member reads {stats['stripe_member_reads']} at depth {depth}")
                if not enabled or (depth == 1 and not options and not logged):
                    require(not hints, "unexpected hint")
                else:
                    require(hints, "no unlocked reads")
                print("PASS", version, options, "depth", depth, "commands", count, "hints", hints, flush=True)
        if logged:
            stats = cold(1, PAGE, [UNIT - 1])
            require(stats["stripe_member_reads"] == 2 and stats.get("request_read_hints") == 1,
                    "unaligned read missed a shard")
        # libfuse can split an application read into shorter callbacks.
        # The unit test bounds commands for actual 1 MiB callbacks.
        stats = cold(16, MIB, range(0, len(data), MIB))
        require(not stats.get("request_read_hints"), "large read took a point hint")
        print("PASS", version, "depth 16 scan, callbacks", stats["request_read_count"],
              "commands", stats["stripe_member_reads"])
        if not dispatch:
            mounted_races(fs, members, point, data, logs)
        elif logged:
            blocked_read(binary, members, logs, data)
        subprocess.run([fs, "check", "files", *logs, *members], check=True, timeout=120)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--dispatch", action="store_true", help="use libfuse over pipes")
    parser.add_argument("--logged", action="store_true", help="bind a mirrored Format 3 write log")
    args = parser.parse_args()
    for fmt in ((3,) if args.logged else (3, 4)):
        exercise(args.directory.resolve(), fmt, args.dispatch, args.logged)
