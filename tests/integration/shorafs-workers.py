#!/usr/bin/env python3
"""C++ clients against a logged daemon over the libfuse dispatch pipes."""
import argparse
import errno
import json
import os
from pathlib import Path
from runpy import run_path
import select
import socket
from struct import pack, unpack_from
import subprocess
import time
from unittest.mock import patch

from shorafs import require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
PAGE = 4096
PAGES = 2048
FLAGS = os.O_RDWR | os.O_DIRECT


def checks(binary, receivers):
    """Force a known backlog. Count individual durable publications on one leg."""
    workers = ["--kernel-cache", "--workers", "32"]
    if receivers:
        workers.extend(["--log-receivers", str(receivers)])
    packets = bool(receivers)
    with driver["volume"](binary, legs=1) as (mount, member, _):
        with mount("--drain-log") as send:
            file = driver["create"](send)
            driver["write"](send, file, 0, bytes(PAGE))
        conflict = subprocess.run([binary / "shorafs_dispatch", "mount", "files", "-", *workers,
                                   "--no-open", "--parallel-direct-writes", "--write-log",
                                   member.with_name("write-log-0"), member],
                                  input=b"", capture_output=True, timeout=10)
        require(conflict.returncode and b"--parallel-direct-writes needs" in conflict.stderr,
                "accepted parallel mode without OPEN")
        with mount(*workers, packets=packets) as send:
            ino = unpack_from("Q", send(1, 1, b"file\0"))[0]
            flags = unpack_from("I", send(14, ino, pack("II", FLAGS, 0)), 8)[0]
            require(flags & 67 == 2, "changed default cached OPEN")
        with mount(*workers, "--parallel-direct-writes", packets=packets) as send:
            require(send.background == (64, 48), send.background)
            ino = unpack_from("Q", send(1, 1, b"file\0"))[0]

            def opened(flags, expected):
                out = send(14, ino, pack("II", flags, 0))
                fh, bits = unpack_from("QI", out)
                require(bits & 67 == expected, (flags, bits))
                return fh

            def close(fh):
                send(18, ino, pack("QIIQ", fh, 0, 0, 0))

            a, b = opened(FLAGS, 65), opened(FLAGS, 65)
            close(a)
            send(14, ino, pack("II", os.O_RDWR | os.O_TRUNC, 0), error=errno.EBUSY)
            require(driver["read"](send, (ino, b), 0, PAGE) == bytes(PAGE), "conflicting truncate")
            close(b)
            c = opened(os.O_RDONLY, 2)
            send(14, ino, pack("II", FLAGS, 0), error=errno.EBUSY)
            close(c)
            close(opened(FLAGS, 65))
        print("PASS negotiated background queue and direct/cached handle exclusion", flush=True)

        link = member.with_name("hold")
        leg = member.with_name("write-log-0")
        parent, child = socket.socketpair()
        parent.settimeout(15)
        expected = bytes(range(1, 18)) + bytes(PAGE - 17)
        with parent, child, driver["trace_leg"](member) as trace, mount(
                *workers, packets=packets, crash=True, trace=trace, barrier=(link, child)) as send:
            file = driver["opened"](send, flags=FLAGS)
            ino, fh = file

            def barrier():
                return send(20, ino, pack("QII", fh, 1, 0), wait=False)

            link.symlink_to(leg)
            driver["write"](send, file, 0, expected[:1], flags=FLAGS)
            first = barrier()
            require(parent.recv(1) == b"B", "lone sync did not commit")
            pending = {}
            for n in range(1, 17):
                pending[driver["write"](send, file, n, expected[n:n+1], flags=FLAGS, wait=False)] = 24
                pending[barrier()] = 16
            # No kernel inode lock here. Even with the first body
            # held all later WRITEs must finish. No sync may finish.
            for _ in range(16):
                require(select.select([send.pipes[0]], [], [], 5)[0], "log I/O blocked WRITE admission")
                reply = send.receive()
                length, code, seq, size = unpack_from("IiQI", reply)
                require(length == pending.pop(seq) == 24 and not code and size == 1, "wrong grouped write")
            require(not send.reply_ready(), "premature sync")
            os.write(parent.fileno(), b"R")
            require(parent.recv(1) == b"B" and not send.reply_ready(), "sync before first pair")
            os.write(parent.fileno(), b"R")
            require(send.receive() == pack("IiQ", 16, 0, first), "wrong initial reply")
            require(parent.recv(1) == b"B" and not send.reply_ready(), "missing second body")
            os.write(parent.fileno(), b"R")
            require(parent.recv(1) == b"B" and not send.reply_ready(), "sync before second pair")
            # Retirement can publish a floor before all waiters run.
            link.unlink()
            os.write(parent.fileno(), b"R")
            while pending:
                reply = send.receive()
                length, code, seq = unpack_from("IiQ", reply)
                require(length == pending.pop(seq) and not code, "lost, duplicate or failed completion")
        commits = [packet for _, _, packet, event in driver["wait_events"](trace) if packet and event == "log"]
        require(len(commits) == 4, ("unexpected foreground barriers", commits))
        tids = {tid for _, tid, packet, event in driver["wait_events"](trace) if packet and event == "guard"}
        require(len(tids) > 1, ("no receiver handoff at held commit", tids))
        with mount("--read-only") as send:
            driver["compare"](send, driver["opened"](send), expected)
        print("PASS 16 WRITEs during a held commit, one further cut, restart after reply", flush=True)

        # A run of fast commits can keep reception on their thread. One
        # held commit must end that, so that reads pass the next one.
        parent, child = socket.socketpair()
        parent.settimeout(15)
        fast = expected
        with parent, child, mount(*workers, packets=packets, crash=True, barrier=(link, child)) as send:
            file = driver["opened"](send, flags=FLAGS)
            ino, fh = file

            def release():
                os.write(parent.fileno(), b"R")
                require(parent.recv(1) == b"B", "missing head")
                link.unlink()
                os.write(parent.fileno(), b"R")

            for n in range(64):
                fast = bytes([n + 1]) * PAGE
                driver["write"](send, file, 0, fast, flags=FLAGS)
                send(20, ino, pack("QII", fh, 1, 0))
            for n in range(2):
                fast = bytes([n + 101]) * PAGE
                link.symlink_to(leg)
                driver["write"](send, file, 0, fast, flags=FLAGS)
                sync = send(20, ino, pack("QII", fh, 1, 0), wait=False)
                require(parent.recv(1) == b"B", "missing body")
                if n:
                    require(driver["read"](send, file, 0, PAGE) == fast, "held commit stopped a read")
                else:
                    time.sleep(0.01)  # far above the limit of a fast commit
                release()
                require(send.receive() == pack("IiQ", 16, 0, sync), "wrong sync reply")
        expected = fast
        with mount("--read-only") as send:
            driver["compare"](send, driver["opened"](send), expected)
        print("PASS reads during a held commit after a run of fast ones", flush=True)

        # Let the first body reach media, then fail its publication
        # while a second group is visible. Fail every waiter and fence.
        parent, child = socket.socketpair()
        parent.settimeout(30)
        with parent, child, mount(*workers, packets=packets, crash=True, barrier=(link, child)) as send:
            file = driver["opened"](send, flags=FLAGS)
            ino, fh = file
            link.symlink_to(leg)
            driver["write"](send, file, 0, bytes(PAGE), flags=FLAGS)
            first = barrier()
            require(parent.recv(1) == b"B", "missing body")
            os.write(parent.fileno(), b"R")
            require(parent.recv(1) == b"B", "missing head")
            driver["write"](send, file, 0, b"x" * PAGE, flags=FLAGS)
            second = barrier()
            require(not send.reply_ready(), "sync before failed publication")
            parent.close()
            replies = {send.receive(), send.receive()}
            require(replies == {pack("IiQ", 16, -errno.EIO, seq) for seq in (first, second)}, replies)
            send(20, ino, pack("QII", fh, 1, 0), error=errno.EIO)
            link.unlink()
        with mount("--read-only") as send:
            driver["compare"](send, driver["opened"](send), expected)
        print("PASS failed head fences both groups and preserves previous cut", flush=True)


def cpu_samples(send, file, client, count):
    # Include all daemon threads. User time is quantized in ticks.
    total = driver["daemon_clock"](send.pid)
    user_clock = driver["daemon_user_clock"](send.pid)
    source, target = send.pipes
    for depth, rate in ((1, 1000), (1, 10000), (1, 0), (32, 0)):
        params = (file[0], depth, 1, count, 0, 0, PAGES, 1, rate)
        start = time.monotonic_ns()
        before = total()
        user = user_clock()
        result = subprocess.run([client, *map(str, params)], stdin=source, stdout=target,
                                stderr=subprocess.PIPE, text=True, timeout=120)
        user = user_clock() - user
        used = total() - before
        wall = time.monotonic_ns() - start
        require(not result.returncode, result.stderr)
        print(depth, rate, result.stderr.strip(), round(user/count/1000, 2),
              round(used/count/1000, 2), round(100*used/wall, 2), flush=True)
        driver["sync"](send, file)
    before = total()
    time.sleep(.4)
    print("idle core %", round((total()-before)/4e6, 2))


def run(binary, workers, args):
    client = args.binary.resolve() / "shorafs_stress"
    with driver["volume"](binary, legs=1, size=512 << 20, large=True, dirty=True) as (mount, member, _):
        extra = 256 if args.mixed else 0
        with mount("--drain-log") as send:
            file = driver["create"](send)
            for i in range(0, PAGES + 64 + extra, 64):
                driver["write"](send, file, i*PAGE, bytes(64*PAGE))
        parent, child = socket.socketpair()
        parent.settimeout(20)
        link = member.with_name("barrier")
        read_link = member.with_name("read")
        leg = member.with_name("write-log-0")
        if args.mixed:
            with mount(crash=True) as send:
                file = driver["opened"](send, flags=FLAGS)
                driver["write"](send, file, 0, b"x"*PAGE, flags=FLAGS)
                driver["sync"](send, file)
        trace = bytearray()
        env = {"SHORAFS_TEST_LOG_READ": str(read_link)}
        if args.mixed:
            env["SHORAFS_TEST_SLOW_READ"] = "1"
        opts = ["--kernel-cache", "--no-open", "--cache-bytes", "0", "--workers", str(workers)]
        if args.cpu:
            opts.extend(["--parallel-reads"])
        if args.classic:
            opts.append("--classic-loop")
        if args.receivers:
            opts.extend(["--log-receivers", str(args.receivers)])
        with parent, child, patch.dict(os.environ, env), mount(
                *opts, trace=trace, barrier=(link, child), packets=args.cpu or bool(args.receivers)) as send:
            ino = unpack_from("Q", send(1, 1, b"file\0"))[0]
            file = ino, 0
            if args.mixed:
                read_link.symlink_to(leg)
                seq = send(15, ino, pack("QQIIQII", 0, 0, PAGE, 0, 0, FLAGS, 0), wait=False)
                require(parent.recv(1) == b"B", "log read did not block")
                read_link.unlink()
            # Hold installation below every measured cut. For a mixed
            # run hold the independent read until the burst has finished.
            link.symlink_to(member)
            for i in range(1, 65):
                driver["write"](send, file, i*PAGE, bytes(PAGE), flags=FLAGS)
            require(parent.recv(1) == b"B", "installer did not reach barrier")
            try:
                order = [(1, 1)] + [(32, n) for n in args.senders]
                if args.cpu:
                    cpu_samples(send, file, client, args.count)
                    order = []
                for depth, threads in order:
                    for sync in ([0, 1] if args.sync else [0]):
                        count = args.count if not sync else args.sync
                        source, target = send.pipes
                        params = (ino, depth, threads, count, sync, int(args.mixed))
                        result = subprocess.run([client, *map(str, params)], stdin=source, stdout=target,
                                                stderr=subprocess.PIPE, text=True, timeout=90)
                        require(result.returncode == 0, result.stderr)
                        driver["sync"](send, file)
                        print(binary.name, workers, depth, threads, sync, count, result.stderr.strip(), flush=True)
            finally:
                link.unlink()
                os.write(parent.fileno(), b"R"*64)
            if args.mixed:
                buf = send.receive()
                require(unpack_from("=iQ", buf, 4) == (0, seq) and buf[16:] == b"x"*PAGE,
                        "wrong completion across overwrite")
        stats = json.loads(trace.splitlines()[-1])
        require(not stats["log_pacing_waits"] and not stats["log_retries"], "burst hit service limits")
        with mount("--read-only") as send:
            prefix = (b"x"*PAGE if args.mixed else bytes(PAGE)) + bytes(63*PAGE)
            expected = prefix + b"".join(bytes([1 + i % 251])*PAGE for i in range(PAGES))
            driver["compare"](send, driver["opened"](send), expected + bytes(extra * PAGE))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--before", type=Path)
    parser.add_argument("--workers", default="1,2,32")
    parser.add_argument("--senders", default="1,4", help="sender counts for depth 32")
    parser.add_argument("--runs", type=int, default=1)
    parser.add_argument("--count", type=int, default=8192)
    parser.add_argument("--sync", type=int, default=0, help="also run this many WRITE/fdatasync pairs")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--mixed", action="store_true")
    parser.add_argument("--cpu", action="store_true", help="CPU with scheduled and saturated packet input")
    loop = parser.add_mutually_exclusive_group()
    loop.add_argument("--classic", action="store_true")
    loop.add_argument("--receivers", type=int, choices=(1, 2), help="use a whole-packet socket")
    args = parser.parse_args()
    if args.check:
        checks(args.binary.resolve(), args.receivers)
        raise SystemExit
    workers = [int(n) for n in args.workers.split(",")]
    require(not args.receivers or min(workers) >= 2, "use --workers 32 with --receivers")
    args.senders = [int(n) for n in args.senders.split(",")]
    require(all(1 <= n <= 32 and 32 % n == 0 for n in args.senders), "sender counts must divide 32")
    require(not args.mixed or min(workers) >= 2, "held read needs a spare worker")
    require(args.count >= PAGES and args.count % 32 == 0 and args.sync >= 0 and args.sync % 32 == 0, "use multiples of 32")
    if args.cpu:
        require(not (args.mixed or args.classic or args.sync or args.before) and workers == [32],
                "--cpu needs --workers 32 on the shared loop")
        print("depth target iops p50_us p99_us user_us total_us core_pct", flush=True)
    else:
        print("binary workers depth senders sync operations iops p50_us p99_us", flush=True)
    for i in range(args.runs):
        cases = [(exe, n) for n in workers for exe in (args.before, args.binary) if exe]
        for exe, n in cases[::(-1 if i % 2 else 1)]:
            run(exe.resolve(), n, args)
