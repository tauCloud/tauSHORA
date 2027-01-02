#!/usr/bin/env python3
"""Check installed images and compare logged packet writes with readback."""
import argparse
import json
import mmap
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
FLAGS = os.O_RDWR | os.O_DIRECT
OPTIONS = ("--kernel-cache", "--no-open", "--workers", "32", "--parallel-reads")


def page(i):
    return pack("Q", i + 1) * (PAGE // 8)


def lookup(send):
    return unpack_from("Q", send(1, 1, b"file\0"))[0], 0


def wait_installed(send, file):
    driver["sync"](send, file)
    until = time.monotonic() + 60
    while driver["log_stats"](send, file)[0]:
        require(time.monotonic() < until, "installation stalled")
        time.sleep(.02)


def counters(send, file):
    size = 32
    cmd = (2 << 30) | (size << 16) | (ord("S") << 8) | 0xb7
    reply = send(39, file[0], pack("QIIQII", 0, 0, cmd, 0, 0, size))
    return unpack_from("4Q", reply, 16)


def volume(binary, direct, block=512, large=False):
    return driver["volume"](binary, legs=1, size=(4 << 30 if large else 32 << 20),
                            large=True, dirty=large, log_block=block, direct=direct)


def installed(binary, direct):
    with volume(binary, direct) as (mount, _, detach):
        with mount("--drain-log") as send:
            driver["create"](send)
        trace = bytearray()
        with mount(*OPTIONS, "--drain-log", "--cache-bytes", str(64 * PAGE), trace=trace) as send:
            file = lookup(send)
            for i in range(64):
                driver["write"](send, file, i*PAGE, page(i), flags=FLAGS)
            wait_installed(send, file)

            def check(i, expected):
                require(driver["read"](send, file, i*PAGE, PAGE) == expected, f"stale page {i}")

            for i in range(64):
                check(i, page(i))
            # Partial overwrite, direct span, hole, shrink and regrowth.
            driver["write"](send, file, 1, b"a", flags=FLAGS)
            check(0, page(0)[:1] + b"a" + page(0)[2:])
            driver["write"](send, file, PAGE, page(80)*32, flags=FLAGS)
            check(16, page(80))
            send(43, file[0], pack("QQQII", 0, 40*PAGE, PAGE, 3, 0))
            check(40, bytes(PAGE))
            for size in (60*PAGE+100, 64*PAGE):
                send(4, file[0], pack("I12xQ64x", 8, size))
            check(60, page(60)[:100] + bytes(PAGE-100))
            check(63, bytes(PAGE))
            check(50, page(50))
            # Drop the inode's clean copies with fs_control v3.
            size = 800
            cmd = (3 << 30) | (size << 16) | (ord("S") << 8) | 0xb4
            control = pack("IIQQ", 3, 4, 0, 2**64 - 1).ljust(size, b"\0")
            send(39, file[0], pack("QIIQII", 0, 0, cmd, 0, size, size) + control)
            check(50, page(50))
            driver["sync"](send, file)
        stats = json.loads(trace.splitlines()[-1])
        require(stats.get("log_installed_hits", 0) == 65, "wrong installed hit count before or after drop")
        detach()
    # Start each budget at the same stripe boundary so a single
    # batch installs all 64 pages without waiting for an age limit.
    for slots, block in ((4, 512), (4, 4096), (0, 512)):
        with volume(binary, direct, block) as (mount, _, detach):
            with mount("--drain-log") as send:
                driver["create"](send)
            trace = bytearray()
            with mount(*OPTIONS, "--drain-log", "--cache-bytes", str(slots * PAGE), trace=trace) as send:
                file = lookup(send)
                for i in range(64):
                    driver["write"](send, file, i*PAGE, page(100+slots+i), flags=FLAGS)
                wait_installed(send, file)
                # Visit the four RAM survivors first. The remaining
                # reads can now promote log bytes into the same slots.
                for i in reversed(range(64)):
                    require(driver["read"](send, file, i*PAGE, PAGE) == page(100+slots+i), "collision")
                require(counters(send, file) == (slots, 64-slots if slots else 0, 0, 0), "wrong live counters")
                if slots:
                    require(driver["read"](send, file, 0, PAGE) == page(100+slots), "promotion")
                    large = b"".join(page(100+slots+i) for i in range(32))
                    require(driver["read"](send, file, 0, len(large)) == large, "bad scan")
                    require(counters(send, file) == (slots+1, 64-slots, 0, 0), "scan used log")
            stats = json.loads(trace.splitlines()[-1])
            require(stats["log_installed_hits"] == (slots+1 if slots else 0), "installed RAM budget")
            require(stats["log_installed_log_hits"] == (64-slots if slots else 0), "wrong log hits")
            detach()
    print("PASS installed RAM and log hits, promotion, scan bypass, cache drop and invalidation", flush=True)


def seed(mount, pages):
    with mount("--drain-log", timeout=180) as send:
        file = driver["create"](send)
        for i in range(0, pages+64, 64):
            driver["write"](send, file, i*PAGE, bytes(64*PAGE))


def mounted(binary, pages, log_direct):
    with volume(binary, log_direct, large=True) as (mount, member, detach):
        seed(mount, pages)
        path = member.parent / "mnt" / "file"

        def stats():
            return json.loads(subprocess.check_output([binary / "shorafs", "cache", "stats", path]))

        def direct():
            return open(path, "r+b", buffering=0, opener=lambda p, f: os.open(p, f | os.O_DIRECT))

        order = list(range(pages))
        Random(517).shuffle(order)
        with mount(*OPTIONS, "--drain-log", kernel=True, shutdown_timeout=180), mmap.mmap(-1, PAGE) as data:
            with direct() as file:
                for i in order:
                    data[:] = page(i)
                    require(os.pwrite(file.fileno(), data, i*PAGE) == PAGE, "short write")
                os.fdatasync(file.fileno())
            until = time.monotonic() + 180
            while stats()["log_dirty_bytes"]:
                require(time.monotonic() < until, "installation stalled")
                time.sleep(.1)
            with direct() as file:
                for i in order:
                    require(os.preadv(file.fileno(), [data], i*PAGE) == PAGE and data[:] == page(i), f"bad page {i}")
                require(os.preadv(file.fileno(), [data], order[-1]*PAGE) == PAGE and data[:] == page(order[-1]),
                        "bad repeat")
            report = stats()
            ram, log = report["log_installed_hits"], report["log_installed_log_hits"]
            require(ram and log and ram + log == pages + 1 and not report["log_installed_rejected"], report)
            print(f"PASS mounted installed readback, {ram} RAM and {log} log hits", flush=True)
        detach(timeout=180)


def benchmark(args):
    client = args.binary.resolve() / "shorafs_stress"
    pages = args.mib * 256
    print("trial build depth op iops p50_us p99_us daemon_us ram log misses rejected member_reads", flush=True)
    builds = [("after", args.binary)]
    if args.before:
        builds.insert(0, ("before", args.before))
    for trial in range(args.runs):
        for label, binary in builds[::(-1 if trial % 2 else 1)]:
            with volume(binary.resolve(), args.direct, large=True) as (mount, _, _):
                seed(mount, pages)
                for depth in (1, 32):
                    trace = bytearray()
                    with mount(*OPTIONS, "--drain-log", "--path-stats", trace=trace, timeout=180) as send:
                        file = lookup(send)
                        source, target = send.pipes
                        cpu = driver["daemon_clock"](send.pid)
                        for op, mode in (("write", 0), ("rewrite", 0), ("read", 2)):
                            # Repeat after installation to time invalidation
                            # of a populated index. Exclude the sync and wait.
                            params = (file[0], depth, 1, pages, 0, mode, pages)
                            start = cpu()
                            result = subprocess.run([client, *map(str, params)], stdin=source, stdout=target,
                                                    stderr=subprocess.PIPE, text=True, timeout=180)
                            cost = (cpu() - start) / pages / 1000
                            require(not result.returncode, result.stderr)
                            row = trial+1, label, depth, op, result.stderr.strip(), round(cost, 2)
                            if op != "read":
                                print(*row, "-", "-", "-", "-", "-", flush=True)
                                wait_installed(send, file)
                    stats = json.loads(trace.splitlines()[-1])
                    keys = ("log_installed_hits", "log_installed_log_hits", "log_installed_misses",
                            "log_installed_rejected", "stripe_member_reads")
                    print(*row, *(stats.get(key, "-") for key in keys), flush=True)
                    require(not stats["log_retries"] and not stats["log_pacing_waits"], "paced writes")
                    if label == "after":
                        require(stats["log_installed_hits"] + stats["log_installed_log_hits"] == pages,
                                "installed read missed the log")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--bench", action="store_true")
    mode.add_argument("--mounted", action="store_true")
    parser.add_argument("--before", type=Path)
    parser.add_argument("--direct", action="store_true", help="preallocate the log file and use direct log I/O")
    parser.add_argument("--runs", type=int, default=1)
    parser.add_argument("--mib", type=int, choices=(32, 64, 128, 256, 512), default=64)
    args = parser.parse_args()
    if args.bench:
        benchmark(args)
    elif args.mounted:
        mounted(args.binary.resolve(), args.mib * 256, args.direct)
    else:
        installed(args.binary.resolve(), args.direct)
