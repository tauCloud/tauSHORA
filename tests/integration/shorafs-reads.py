#!/usr/bin/env python3
"""Cold direct reads on four disposable RAID10 file members."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from importlib import import_module
import json
import os
from pathlib import Path
from struct import pack, unpack_from
import subprocess
import tempfile
from threading import Barrier

from shorafs import mounted, require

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


def mounted_races(fs, members, point, data):
    path = point / "base"
    expected = bytearray(data)
    with (mounted(fs, members, point, "--workers", "4"), path.open("r+b", buffering=0) as src,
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
        for i in range(9):
            truncate = i == 8
            at = len(expected) - PAGE if truncate else i * MIB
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
        subprocess.run([fs, "gc", path], check=True, stdout=subprocess.DEVNULL, timeout=120)
        require(path.read_bytes() == expected, "post-collection mismatch")
    with mounted(fs, members, point, "--read-only"):
        require(path.read_bytes() == expected, "recovered bytes differ")
    print("PASS pin, overwrite, truncate, collection and cold remount")


def exercise(binary, version, dispatch):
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

        def cold(depth, size, offsets, options=()):
            flags = ["--workers", "4", "--path-stats", *options]
            if version == 3:
                tier = root / "tier"
                subprocess.run([binary / "shora", "cache-file-create", tier, "64"],
                               check=True, stdout=subprocess.DEVNULL, timeout=60)
                flags.extend(barriers.stages(root))
                flags.extend(["--split-cache-bytes", str(64 * MIB), "--tier", tier])
            report = trial(binary, members, point, dispatch, data, flags, depth, size, offsets)
            if version == 3:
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
                if not enabled or (depth == 1 and not options):
                    require(not hints, "unexpected hint")
                else:
                    require(hints, "no unlocked reads")
                print("PASS", version, options, "depth", depth, "commands", count, "hints", hints, flush=True)
        # libfuse can split an application read into shorter callbacks.
        # The unit test bounds commands for actual 1 MiB callbacks.
        stats = cold(16, MIB, range(0, len(data), MIB))
        require(not stats.get("request_read_hints"), "large read took a point hint")
        print("PASS", version, "depth 16 scan, callbacks", stats["request_read_count"],
              "commands", stats["stripe_member_reads"])
        if not dispatch:
            mounted_races(fs, members, point, data)
        subprocess.run([fs, "check", "files", *members], check=True, timeout=120)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--dispatch", action="store_true", help="use libfuse over pipes")
    args = parser.parse_args()
    for fmt in (3, 4):
        exercise(args.directory.resolve(), fmt, args.dispatch)
