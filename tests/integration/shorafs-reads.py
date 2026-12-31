#!/usr/bin/env python3
"""Cold direct reads on four disposable file members."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from importlib import import_module
import json
from mmap import mmap
import os
import socket
from pathlib import Path
import stat
from struct import pack, unpack_from
import subprocess
import tempfile
from threading import Barrier
import time

from shorafs import bind_log, mounted, require

barriers = import_module("shorafs-barriers")
protocol = import_module("shorafs-kernel-cache")
PAGE, UNIT, MIB = 4096, 65536, 1 << 20


def trial(binary, members, point, dispatch, data, flags, depth, size, offsets, name="base", direct=False):
    trace = bytearray()
    if dispatch:
        with protocol.dispatch(binary / "shorafs_dispatch", members, *flags, trace=trace) as send:
            protocol.initialize(send)
            ino = unpack_from("Q", send(1, 1, name.encode() + b"\0"))[0]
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

        def opener(path, mode):
            return os.open(path, mode | (os.O_DIRECT if direct else 0))

        with (report.open("wb") as log, mounted(binary / "shorafs", members, point, *flags, stats=log),
              open(point / name, "rb", buffering=0, opener=opener) as src, ThreadPoolExecutor(depth) as pool):
            start = Barrier(depth, timeout=60)

            def worker(i):
                start.wait()
                for at in offsets[i::depth]:
                    require(os.pread(src.fileno(), size, at) == data[at:at + size], f"wrong read at {at}")

            def aligned(at):
                with mmap(-1, size) as buffer:
                    require(os.preadv(src.fileno(), [buffer], at) == size, f"short read at {at}")
                    require(buffer[:] == data[at:at + size], f"wrong read at {at}")

            if direct:
                list(pool.map(aligned, offsets))
            else:
                list(pool.map(worker, range(depth)))
        trace = report.read_bytes()
    stats, = [json.loads(line) for line in trace.splitlines() if line.startswith(b"{")]
    require(not stats["request_read_errors"], "read failed")
    return stats


def seed_shifted(binary, members, point, dispatch, data, options):
    # Start one page into the second shard. After 8 MiB the next zone
    # has the same shift. Holes prevent the short runs from merging.
    def pieces():
        yield "prefix", [(0, data[:UNIT + PAGE])]
        yield "shifted", [(i, data[i:i + UNIT]) for i in range(0, 8 * MIB, UNIT)]
        yield "crossing", [(i, data[i:i + UNIT]) for i in range(0, 12 * MIB, 2 * UNIT)]

    seed_files(binary, members, point, dispatch, pieces(), options)


def seed_files(binary, members, point, dispatch, files, options):
    if dispatch:
        with protocol.dispatch(binary / "shorafs_dispatch", members, *options) as send:
            protocol.initialize(send, protocol.NO_OPEN | protocol.NO_OPENDIR | (1 << 22))  # FUSE_MAX_PAGES
            for name, ranges in files:
                create = pack("IIII", os.O_RDWR, stat.S_IFREG | 0o600, 0, 0)
                entry = send(35, 1, create + name.encode() + b"\0")
                ino = unpack_from("Q", entry)[0]
                fh = unpack_from("Q", entry, 128)[0]
                for at, part in ranges:
                    request = pack("QQIIQII", fh, at, len(part), 0, 0, os.O_RDWR, 0)
                    require(unpack_from("I", send(16, ino, request + part))[0] == len(part), "short seed")
                send(20, ino, pack("QII", fh, 0, 0))
    else:
        with mounted(binary / "shorafs", members, point, *options):
            for name, ranges in files:
                with (point / name).open("xb", buffering=0) as dst:
                    for at, part in ranges:
                        dst.seek(at)
                        barriers.write_aligned(dst, part)
                    os.fsync(dst.fileno())


def blocked_read(binary, members, logs, data, metadata=False):
    """An O_DSYNC overwrite must reply before we allow the member read to finish."""
    parent, child = socket.socketpair()
    parent.settimeout(10)
    link = members[0].with_name("held")
    options = [*logs, "--workers", "4"]
    after = b"W" * PAGE
    barrier = {"metadata_barrier" if metadata else "read_barrier": (link, child)}
    if metadata:
        options.extend(["--index-cache-pages", "16"])
    with (parent, child, protocol.dispatch(binary / "shorafs_dispatch", members, *options,
                                           **barrier, crash=True) as send):
        protocol.initialize(send)
        ino = unpack_from("Q", send(1, 1, b"base\0"))[0]
        flags = os.O_RDWR | os.O_DSYNC
        fh = unpack_from("Q", send(14, ino, pack("II", flags, 0)))[0]
        packet = pack("QQIIQII", fh, 0, PAGE, 0, 0, flags, 0)
        if metadata:
            for at in range(8 * MIB, 256 * MIB, 8 * MIB):
                warm = pack("QQIIQII", fh, at, PAGE, 0, 0, flags, 0)
                require(send(15, ino, warm) == data[at:at + PAGE], "bad eviction read")
        link.symlink_to(members[0])
        pending = send(15, ino, packet, wait=False)
        require(parent.recv(1) == b"B", "no cold member read")
        link.unlink()
        offset = 512 * MIB if metadata else UNIT
        other = pack("QQIIQII", fh, offset, PAGE, 0, 0, flags, 0)
        require(send(15, ino, other) == data[offset:offset + PAGE], "independent reader stalled")
        if metadata:
            require(unpack_from("I", send(16, ino, other + after))[0] == PAGE, "short unrelated overwrite")
            send(20, ino, pack("QII", fh, 0, 0))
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
    print("PASS held", "metadata" if metadata else "data", "read, O_DSYNC overwrite and daemon loss")


def shifted_scan(binary, members, point, dispatch, logged, data):
    # Whole-MiB writes cannot clear this partial stripe. Each interior
    # read needs one more shard for the file checksum.
    files = [("prefix", [(0, data[:3 * UNIT + PAGE])]),
             ("base", ((at, data[at:at + MIB]) for at in range(0, len(data), MIB)))]
    pipeline = ["--pipeline-writes", "--append-window-mib", "8", "--align-append-window"]
    seed_files(binary, members, point, dispatch, files, pipeline)
    logs = bind_log(binary / "shora", members, 3, logged)
    offsets = range(0, len(data), MIB)
    for depth in (1, 16):
        flags = [*logs, "--workers", "32", "--parallel-reads", "--fair-requests", "--path-stats"]
        if not logged:
            root = point.parent / str(depth)
            root.mkdir()
            tier = root / "tier"
            subprocess.run([binary / "shora", "cache-file-create", tier, "64"],
                           check=True, stdout=subprocess.DEVNULL, timeout=60)
            flags.extend([*pipeline, "--pace-resets", "--split-cache-bytes", str(64 * MIB),
                          "--index-cache-pages", "65536", "--tier", tier, "--tier-direct", "--tier-random",
                          *barriers.stages(root)])
        stats = trial(binary, members, point, dispatch, data, flags, depth, MIB, offsets, direct=True)
        calls, reads = stats["request_read_count"], stats["stripe_member_reads"]
        hits = stats["stripe_cache_hits"]
        print("shifted RAID10 depth", depth, "callbacks", calls, "commands", reads, "hits", hits, flush=True)
        require(calls >= len(offsets) and reads > 0, "missing cold reads")
        if calls == len(offsets):
            require(reads < len(offsets) and hits >= 224 * MIB // UNIT, "lost shifted mirror refills")
        else:
            print("SKIP refill counts, kernel split the 1 MiB reads")
    subprocess.run([binary / "shorafs", "check", "files", *logs, *members], check=True, timeout=120)


def refill_scan(binary, members, point, dispatch, logged, data):
    # Bind before writing, so the logged case installs direct references.
    logs = bind_log(binary / "shora", members, 3, logged, size=64 * MIB)
    options = [*logs, "--drain-log"] if logged else []
    writes = ((at, data[at:at + MIB]) for at in range(0, len(data), MIB))
    seed_files(binary, members, point, dispatch, [("base", writes)], options)
    flags = [*logs, "--workers", "16", "--fair-requests", "--path-stats"]
    offsets = range(0, len(data), MIB)
    # The short mount stops with lookahead unconsumed.
    for depth, positions in ((1, offsets[:9]), (1, offsets), (16, offsets)):
        stats = trial(binary, members, point, dispatch, data, flags, depth, MIB, positions, direct=True)
        calls = stats["request_read_count"]
        reads = stats["stripe_member_reads"]
        if calls != len(positions):
            require(calls > len(positions), "missing callbacks")
            print("SKIP refill counts, kernel split the 1 MiB reads")
            continue
        queued = stats.get("scan_refills", 0)
        require(queued, "no asynchronous mirror refills")
        issued = stats["stripe_member_read_bytes"]
        if len(positions) == len(offsets):
            require(reads < len(offsets) and issued >= len(data), "lost mirror runs")
            if depth == 1:
                require(issued == len(data), "ordered scan repeated a shard")
        print("PASS refill depth", depth, "callbacks", calls, "commands", reads, "data bytes", issued,
              "refills", queued, "overlap", stats["overlapping_refills"], flush=True)
    if not logged:
        limited = [*flags, "--read-inflight-bytes", str(8 * MIB)]
        stats = trial(binary, members, point, dispatch, data, limited, 1, MIB, offsets, direct=True)
        if stats["request_read_count"] == len(offsets):
            require(not stats["scan_refills"], "two batches admitted on a one-batch budget")
            require(stats["stripe_member_read_bytes"] == len(data), "limited scan repeated a shard")
            print("PASS refill with 8 MiB in flight", flush=True)
    subprocess.run([binary / "shorafs", "check", "files", *logs, *members], check=True, timeout=120)


def scans(binary, layout, dispatch, logged):
    shifted = layout == "shifted"
    refill = layout == "refill"
    if shifted or refill:
        layout = "raid10"
    with tempfile.TemporaryDirectory(prefix="shorafs-scan-") as work:
        root = Path(work)
        point = root / "mnt"
        point.mkdir()
        members = [root / f"disk-{i}" for i in range(4)]
        cli, fs = binary / "shora", binary / "shorafs"
        quiet = dict(check=True, stdout=subprocess.DEVNULL, timeout=120)
        for disk in members:
            subprocess.run([cli, "native-member-create", disk, "128", "12", "64", "4096"], **quiet)
        subprocess.run([cli, "native-array-create", layout, "scan", "8", "--format", "9",
                        "--stripe-unit-kib", "64", *members], **quiet)
        subprocess.run([cli, "native-volume-create", "files", "8", *members], **quiet)
        subprocess.run([fs, "mkfs", "files", "--format", "3", "--metadata-pages", "1024", *members], **quiet)
        length = (640 if logged and not (shifted or refill) else 256) * MIB
        data = b"".join(pack("I", i) * (UNIT // 4) for i in range(length // UNIT))
        if refill:
            refill_scan(binary, members, point, dispatch, logged, data)
            return
        if shifted:
            shifted_scan(binary, members, point, dispatch, logged, data)
            return
        if dispatch:
            barriers.packets(binary / "shorafs_dispatch", members, "base", data, 0, True, False,
                             ["--pipeline-writes"])
        else:
            with mounted(fs, members, point, "--pipeline-writes"), (point / "base").open("xb", buffering=0) as dst:
                barriers.write_aligned(dst, data)
                os.fsync(dst.fileno())
        offsets = range(0, len(data), MIB)
        if logged:
            logs = bind_log(cli, members, 3, True)
            flags = [*logs, "--parallel-reads", "--path-stats", "--index-cache-pages", "16"]
            # Visit a different checksum leaf each time on RAID10.
            # Return for a second page of each still-resident shard.
            count = length // (8 * MIB)
            points = [(i * 37 % count) * 8 * MIB + i % 4 * UNIT for i in range(count)]
            for depth in (1, 32):
                pairs = points + [at + PAGE for at in points]
                stats = trial(binary, members, point, dispatch, data, flags, depth, PAGE, pairs, direct=True)
                require(stats["workers"] == 32 and stats["stripe_member_reads"] == count,
                        "logged point amplification")
                print("PASS logged", layout, "depth", depth, "pages", len(pairs), "commands", count, flush=True)
            stats = trial(binary, members, point, dispatch, data, flags, 16, MIB, offsets, direct=True)
            calls = stats["request_read_count"]
            if calls == len(offsets):
                require(stats["request_read_queue_ns"] > 0, "large reads bypassed the queue")
            print("PASS logged", layout, "scan callbacks", calls, "commands", stats["stripe_member_reads"],
                  "max ns", stats["request_read_total_max_ns"], flush=True)
            if dispatch and layout == "raid10":
                blocked_read(binary, members, logs, data, metadata=True)
            subprocess.run([fs, "check", "files", *logs, "--index-cache-pages", "16", *members], **quiet)
            return
        budgets = [(64, 8), (64, 32), (128, 64), (256, 64)] if layout == "raid10" else [(64, 8)]
        for cache, window in budgets:
            flags = ["--workers", "4", "--path-stats", "--stripe-cache-bytes", str(cache * MIB),
                     "--readahead-window", str(window * MIB), "--read-inflight-bytes", str(64 * MIB)]
            if cache == 256:
                # Some kernels split the application read. Only bound command
                # counts for the large aligned callbacks the detector sees.
                short = trial(binary, members, point, dispatch, data, flags, 1, MIB, offsets[:4], direct=True)
                if short["request_read_count"] == 4:
                    require(short["stripe_member_reads"] <= 12, "short scan trained a large refill")
                scattered = [offsets[i * 37 % len(offsets)] for i in range(64)]
                cold = trial(binary, members, point, dispatch, data, flags, 1, MIB, scattered, direct=True)
                if cold["request_read_count"] == len(scattered):
                    require(not cold["stripe_cache_hits"] and cold["stripe_member_reads"] == 2 * len(scattered),
                            "unrelated demands trained a scan")
                print("PASS short and scattered reads, callbacks", short["request_read_count"],
                      cold["request_read_count"], flush=True)
            for depth in (1, 16):
                stats = trial(binary, members, point, dispatch, data, flags, depth, MIB, offsets, direct=True)
                calls = stats["request_read_count"]
                reads = stats["stripe_member_reads"]
                hits = stats["stripe_cache_hits"]
                require(stats["stripe_cache_bytes"] == cache * MIB and stats["readahead_window"] == window * MIB
                        and stats["read_inflight_bytes"] == 64 * MIB, "wrong read budgets")
                require(calls >= len(offsets) and reads > 0, "missing cold reads")
                if depth == 1 and calls == len(offsets) and layout == "raid10":
                    require(reads < len(offsets) and hits >= 240 * MIB // UNIT, "lost paired refills")
                print("PASS", layout, cache, window, "depth", depth, "callbacks", calls,
                      "commands", reads, "hits", hits, flush=True)
        subprocess.run([fs, "check", "files", *members], **quiet)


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

        stage = ["--stage", root / "seed-stage", str(MIB)] if version == 3 else []
        seed_shifted(binary, members, point, dispatch, data, stage)
        logs = bind_log(binary / "shora", members, version, logged)

        def cold(depth, size, offsets, options=(), name="base", workers=4):
            flags = [*logs, "--path-stats", *options]
            if workers:
                flags.extend(["--workers", str(workers)])
            if version == 3 and not logged:
                tier = root / "tier"
                subprocess.run([binary / "shora", "cache-file-create", tier, "64"],
                               check=True, stdout=subprocess.DEVNULL, timeout=60)
                flags.extend(barriers.stages(root))
                flags.extend(["--split-cache-bytes", str(64 * MIB), "--tier", tier])
            report = trial(binary, members, point, dispatch, data, flags, depth, size, offsets, name)
            if version == 3 and not logged:
                for scratch in ("file", "stripe", "tier"):
                    (root / scratch).unlink()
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
        # Format 3 also cuts the proof of a short run at the shard edge.
        for name, stride, cost in (("shifted", 3, 1), ("crossing", 6, 1 if version == 3 else 2)):
            # Keep requests disjoint even when two shards are required.
            points = [(i * 13 % 32) * stride * UNIT + i % 8 * PAGE for i in range(32)]
            for depth, offsets in ((1, points), (32, points), (1, [a + j * PAGE for a in points for j in range(2)])):
                stats = cold(depth, PAGE, offsets, ["--parallel-reads"], name, workers=None)
                commands = stats["stripe_member_reads"]
                hints = stats.get("request_read_hints", 0)
                print("READ", version, name, "depth", depth, "pages", len(offsets),
                      "commands", commands, "hints", hints, flush=True)
                require(stats["workers"] == 32, "missing parallel worker default")
                require(commands == cost * len(points), f"{name} repeated or amplified member reads")
                require(hints == len(points), f"{name} missed a cold interval or refilled its neighbour")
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
    parser.add_argument("--scans", choices=("raid10", "refill", "shifted", "raid5", "raid6"),
                        help="run only the large-read checks")
    args = parser.parse_args()
    if args.scans:
        scans(args.directory.resolve(), args.scans, args.dispatch, args.logged)
    else:
        for fmt in ((3,) if args.logged else (3, 4)):
            exercise(args.directory.resolve(), fmt, args.dispatch, args.logged)
