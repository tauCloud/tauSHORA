#!/usr/bin/env python3
"""Check resident log images after installation, edits and cache drop."""
import argparse
import json
import os
from pathlib import Path
from runpy import run_path
from struct import pack, unpack_from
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


def installed(binary):
    with driver["volume"](binary, legs=1, size=32 << 20, large=True) as (mount, _, detach):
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
    for slots in (4, 0):
        with driver["volume"](binary, legs=1, size=32 << 20, large=True) as (mount, _, detach):
            with mount("--drain-log") as send:
                driver["create"](send)
            trace = bytearray()
            with mount(*OPTIONS, "--drain-log", "--cache-bytes", str(slots * PAGE), trace=trace) as send:
                file = lookup(send)
                for i in range(64):
                    driver["write"](send, file, i*PAGE, page(100+slots+i), flags=FLAGS)
                wait_installed(send, file)
                for i in range(64):
                    require(driver["read"](send, file, i*PAGE, PAGE) == page(100+slots+i), "collision")
            stats = json.loads(trace.splitlines()[-1])
            require(stats["log_installed_hits"] == slots, "installed index exceeded budget")
            detach()
    print("PASS installed RAM hits, budget, collisions and range invalidation", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    installed(parser.parse_args().binary.resolve())
