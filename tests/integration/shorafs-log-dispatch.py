#!/usr/bin/env python3
"""Logged FUSE replay, pressure and per-operation wall time on disposable file members."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, nullcontext
import csv
import ctypes
import errno
import json
import mmap
import os
from pathlib import Path
from random import Random
from runpy import run_path
import select
import socket
import stat
from statistics import median
from struct import pack, unpack_from
import subprocess
import tempfile
from threading import Event, Thread
import time
from unittest.mock import patch

from shorafs import bind_log, mounted, require

transport = run_path(str(Path(__file__).with_name("shorafs-kernel-cache.py")))
dispatch, initialize = transport["dispatch"], transport["initialize"]
PAGE = 4096


@contextmanager
def volume(binary, legs=2, size=4 << 20, layout=None, large=False, unit=64, dirty=False, log_block=512, direct=False):
    with tempfile.TemporaryDirectory(prefix="shorafs-log-") as tmp:
        members = [Path(tmp) / name for name in "abcd"]
        cli = binary / "shora"

        def call(*args, timeout=90):
            subprocess.run(list(map(str, args)), check=True, stdout=subprocess.DEVNULL, timeout=timeout)

        # The multi-layout check uses the same geometry as shorafs.py.
        geometry = (4, 8, 16) if layout else (1, 16, 32, 4096)
        if large:
            geometry = (16, 16, 64, 4096)
        if dirty:
            geometry = (256, 40, 1024, 4096)
        for path in members:
            call(cli, "native-member-create", path, *geometry)
        stripe = ["--stripe-unit-kib", unit] if large else []
        zones, volume_zones = (5, 3) if layout else (8, 6)
        pages = 1024 if large else 256
        if dirty:
            zones, volume_zones, pages = 36, 32, 131072
        call(cli, "native-array-create", layout or "raid10", "test", zones, "--format", 9, *stripe, *members)
        call(cli, "native-volume-create", "files", volume_zones, *members)
        arena = [] if layout else ["--metadata-pages", pages]
        call(binary / "shorafs", "mkfs", "files", "--format", 3, *arena, *members)
        logs = bind_log(cli, members, 3, bool(legs), size=size, legs=legs, log_block=log_block, preallocate=direct)

        @contextmanager
        def mount(*opts, kernel=False, instrumented=False, **kwargs):
            if direct and logs:
                opts = ("--log-direct", *opts)
            if kernel:
                point = Path(tmp) / "mnt"
                point.mkdir(exist_ok=True)
                program = "shorafs_dispatch" if instrumented else "shorafs"
                with mounted(binary / program, members, point, *logs, *opts, **kwargs) as daemon:
                    yield daemon
                return
            with dispatch(binary / "shorafs_dispatch", members, *logs, *opts, **kwargs) as send:
                if large:
                    # FUSE_MAX_PAGES allows the kernel to send 1 MiB WRITEs.
                    initialize(send, transport["NO_OPEN"] | transport["NO_OPENDIR"] | (1 << 22))
                else:
                    initialize(send)
                yield send

        def detach(*, timeout=90, profile=False):
            call(cli, "fs", "log-detach", "files", *(["--profile"] if profile else []),
                 *(["--single"] if legs == 1 else []), *logs[1::2], *members, timeout=timeout)
            logs.clear()
            call(binary / "shorafs", "check", "files", *members, timeout=timeout)

        yield mount, members[0], detach


def create(send, name=b"file", flags=os.O_RDWR):
    entry = send(35, 1, pack("IIII", flags, stat.S_IFREG | 0o600, 0, 0) + name + b"\0")
    return unpack_from("Q", entry)[0], unpack_from("Q", entry, 128)[0]


def opened(send, name=b"file", flags=os.O_RDONLY):
    ino = unpack_from("Q", send(1, 1, name + b"\0"))[0]
    return ino, unpack_from("Q", send(14, ino, pack("II", flags, 0)))[0]


def write(send, handle, offset, data, *, flags=os.O_RDWR, **kwargs):
    ino, fh = handle
    reply = send(16, ino, pack("QQIIQII", fh, offset, len(data), 0, 0, flags, 0) + data, **kwargs)
    if kwargs:
        return reply
    require(unpack_from("I", reply)[0] == len(data), "short write")


def sync(send, handle):
    send(20, handle[0], pack("QII", handle[1], 0, 0))


def read(send, handle, pos, count):
    return send(15, handle[0], pack("QQIIQII", handle[1], pos, count, 0, 0, 0, 0))


def compare(send, handle, expected):
    ino = handle[0]
    size = unpack_from("Q", send(3, ino, bytes(16)), 24)[0]
    require(size == len(expected), (ino, size, len(expected)))
    for pos in range(0, size, 65536):
        reply = read(send, handle, pos, 65536)
        require(reply == expected[pos:pos+65536], f"wrong data in inode {ino} at {pos}")


def log_stats(send, file, collect=False, profile=False):
    # Restricted FUSE_IOCTL, fs_control v3. Check the live view as
    # well as the independent shutdown report used by pressure().
    size = 800
    cmd = (3 << 30) | (size << 16) | (ord("S") << 8) | 0xb4
    control = pack("IIQQ", 3, 5 if collect else 0, 0, 2**64 - 1).ljust(size, b"\0")
    reply = send(39, file[0], pack("QIIQII", file[1], 0, cmd, 0, size, size) + control)
    if profile:
        return unpack_from("9Q", reply, 16 + 152 + 80)
    return unpack_from("10Q", reply, 16 + 152)


def namespace():
    with volume(args.bindir) as (mount, member, detach):
        expected = bytearray(Random(41).randbytes(6 * PAGE))
        with mount(crash=True) as send:
            a, b = create(send), create(send, b"b", os.O_RDWR | os.O_DSYNC)
            write(send, a, 0, expected)
            send(45, 1, pack("QII", 1, 2, 0) + b"file\0b\0")
            send(12, 1, pack("Q", 1) + b"b\0file\0")
            write(send, b, 0, b"open victim")
            write(send, b, 0, b"open victim")
            dirty, retained, pinned, used, capacity, *_ = log_stats(send, b)
            require(dirty >= retained >= PAGE and not pinned and 0 < used <= capacity, "live counters")
            compare(send, b, b"open victim")
            require(unpack_from("I", send(3, b[0], bytes(16)), 80)[0] == 0, "orphan links")
        with mount("--drain-log") as send:
            compare(send, opened(send), expected)
        with mount(crash=True) as send:
            a = opened(send, flags=os.O_RDWR)
            # Repeated reads populate the RAM copy that a write must drop.
            for i in range(4):
                compare(send, a, expected)
                write(send, a, PAGE + 5, bytes([i]) * 9)
                expected[PAGE+5:PAGE+14] = bytes([i]) * 9
            compare(send, a, expected)
            send(43, a[0], pack("QQQII", a[1], 97, 4 * PAGE, 3, 0))
            expected[97:97+4*PAGE] = bytes(4 * PAGE)
            require(unpack_from("Q", send(46, a[0], pack("QQII", a[1], PAGE, os.SEEK_DATA, 0)))[0] == 4*PAGE,
                    "punch skipped data")
            write(send, a, 2 * PAGE, b"x")
            expected[2 * PAGE] = ord("x")
            sync(send, a)
            compare(send, a, expected)
        for mode in ("--read-only", "--drain-log"):
            with mount(mode) as send:
                compare(send, opened(send), expected)
        detach()
        with mount("--read-only") as send:
            compare(send, opened(send), expected)
    print("PASS exchange, open victim, O_DSYNC, hole replay, detach", flush=True)


def background_commit():
    """fsync must wait while the worker's own log commit is not durable yet."""
    with volume(args.bindir) as (mount, member, detach):
        link = member.with_name("barrier")
        parent, child = socket.socketpair()
        parent.settimeout(60)
        with parent, child, mount(crash=True, barrier=(link, child)) as send:
            file = create(send)
            sync(send, file)
            state, quiet = None, 0
            while quiet < 6:  # the first metadata batch also writes the log
                time.sleep(.05)
                now = log_stats(send, file)
                state, quiet = now, quiet + 1 if now == state else 0
            link.symlink_to(member.with_name("write-log-0"))
            # A short, unexpired batch stays volatile until a sync.
            # Fill the cold target to make the worker own this commit.
            for i in range(4):
                write(send, file, i * 16 * PAGE, bytes(16 * PAGE))
            require(parent.recv(1) == b"B", "missing background commit")
            send(20, file[0], pack("QII", file[1], 0, 0), wait=False)
            time.sleep(.3)
            require(not send.reply_ready(), "fsync replied before the log barrier")
    print("PASS fsync during a background commit", flush=True)


def groups():
    """Queue synchronous writes behind a held log commit. Replies can arrive in any order."""
    with volume(args.bindir, 1) as (mount, member, detach):
        with mount("--drain-log") as send:
            create(send)
        parent, child = socket.socketpair()
        parent.settimeout(60)
        link = member.with_name("log-barrier")
        expected = bytes(range(1, 25))
        barriers = []
        with parent, child:
            with mount("--workers", "4", barrier=(link, child)) as send:
                child.close()
                file = opened(send, flags=os.O_RDWR | os.O_DSYNC)
                link.symlink_to(member.with_name("write-log-0"))
                pending = {write(send, file, 0, expected[:1], wait=False)}
                require(parent.recv(1) == b"B", "missing synchronous commit")
                # All remaining tiny requests and replies fit in their pipes.
                for offset in range(1, len(expected)):
                    pending.add(write(send, file, offset, expected[offset:offset+1], wait=False))
                require(not send.reply_ready(), "write replied before its commit")

                def resume():
                    while True:
                        barriers.append(1)
                        os.write(parent.fileno(), b"R")
                        if not parent.recv(1):
                            return

                pump = Thread(target=resume, daemon=True)
                pump.start()
                while pending:
                    reply = send.receive()
                    size, code, seq, written = unpack_from("IiQI", reply)
                    require((size, code, written) == (24, 0, 1), "bad grouped write reply")
                    pending.remove(seq)
                link.unlink()
                compare(send, file, expected)
            pump.join()
        # One body barrier and one pair per compact single-leg commit.
        require(len(barriers) % 2 == 0 and 4 <= len(barriers) < 2 * len(expected), barriers)
        with mount("--read-only") as send:
            compare(send, opened(send), expected)
        print("PASS", len(expected), "synchronous writes in", len(barriers) // 2, "commits", flush=True)


def overlap():
    """Hold every fsync on one member. No foreground reply may need its completion."""
    with volume(args.bindir) as (mount, member, detach):
        rng = Random(args.seed)
        expected = bytearray(rng.randbytes(80 * PAGE))
        with mount("--drain-log") as send:
            file = create(send)
            for pos in range(0, len(expected), 65536):
                write(send, file, pos, expected[pos:pos+65536])
        parent, child = socket.socketpair()
        parent.settimeout(60)
        link = member.with_name("barrier")
        created = {}
        with parent, child, mount("--cache-bytes", "0", barrier=(link, child), crash=True) as send:
            file = opened(send, flags=os.O_RDWR)
            link.symlink_to(member)
            for pos in range(0, 64 * PAGE, 65536):
                data = rng.randbytes(65536)
                write(send, file, pos, data)
                expected[pos:pos+65536] = data

            def opendir():
                return unpack_from("Q", send(27, 1, pack("II", os.O_DIRECTORY, 0)))[0]

            def listing(handle):
                return send(28, 1, pack("QQIIQII", handle, 0, PAGE, 0, 0, 0, 0))

            count = 0
            deadline = time.monotonic() + 120
            while not log_stats(send, file)[9]:
                require(time.monotonic() < deadline, "worker did not finish")
                if not select.select([parent], [], [], .05)[0]:
                    continue
                require(parent.recv(1) == b"B", "missing barrier notification")
                count += 1
                # Both an old sealed mapping and data in the submitted pack.
                compare(send, file, expected)
                send(17, 1)
                old, same = opendir(), opendir()
                names = listing(old)
                name = f"new{count}".encode()
                tmp = create(send, b"tmp", os.O_RDWR | os.O_DSYNC)
                data = rng.randbytes(PAGE)
                write(send, tmp, 0, data)
                send(12, 1, pack("Q", 1) + b"tmp\0" + name + b"\0")
                created[name] = data
                compare(send, opened(send, name), data)
                gone = create(send, b"gone")
                write(send, gone, 0, b"old")
                send(10, 1, b"gone\0")
                send(1, 1, b"gone\0", error=errno.ENOENT)
                compare(send, gone, b"old")
                new = opendir()
                require(listing(old) == listing(same) == names and name not in names, "unstable handles")
                current = listing(new)
                require(name in current and b"gone" not in current and b"tmp" not in current, "stale listing")
                for view in (old, same, new):
                    send(29, 1, pack("QIIQ", view, os.O_DIRECTORY, 0, 0))
                pos = count * PAGE - 3
                write(send, file, pos, data[:9])
                expected[pos:pos+9] = data[:9]
                # Clip a dirty boundary, grow across discarded pages
                # and punch both a partial and a whole page.
                if count == 1:
                    for size in (60 * PAGE + 5, 65 * PAGE):
                        send(4, file[0], pack("I12xQ64x", 8, size))
                    expected[60*PAGE+5:] = bytes(5*PAGE-5)
                    send(43, file[0], pack("QQQII", file[1], 31*PAGE+17, 2*PAGE, 3, 0))
                    expected[31*PAGE+17:33*PAGE+17] = bytes(2*PAGE)
                write(send, file, len(expected), data[:51])
                expected.extend(data[:51])
                sync(send, file)
                send(30, 1, bytes(16))
                compare(send, file, expected)
                require(log_stats(send, file)[9] == 0, "worker crossed held barrier")
                os.write(parent.fileno(), b"R")
            link.unlink()
            require(count >= 2, ("too few barriers", count))
            compare(send, file, expected)
        for opts in (["--read-only"], ["--drain-log"], ["--read-only"]):
            with mount(*opts) as send:
                compare(send, opened(send), expected)
                for name, data in created.items():
                    compare(send, opened(send, name), data)
                for name in (b"tmp", b"gone"):
                    send(1, 1, name + b"\0", error=errno.ENOENT)
        detach()
        print("PASS foreground across", count, "member barriers, replay and detach", flush=True)


def backlog():
    """Queue a burst behind one checkpoint and hold the next bounded turn."""
    with volume(args.bindir, 1, 128 << 20, large=True) as (mount, member, detach):
        rng = Random(args.seed)
        count = 2048
        expected = bytearray((64 + 2 * count - 1) * PAGE)

        def latency(send, file, positions):
            elapsed = []
            for pos in positions:
                data = rng.randbytes(PAGE)
                start = time.monotonic_ns()
                write(send, file, pos, data)
                sync(send, file)
                elapsed.append((time.monotonic_ns() - start) // 1000)
                expected[pos:pos+PAGE] = data
            elapsed.sort()
            return elapsed[49], elapsed[98], elapsed[-1]

        with mount("--workers", "4", "--drain-log") as send:
            # Keep the control below the cold wakeup threshold.
            file = create(send)
            control = latency(send, file, [i % 32 * PAGE for i in range(100)])
        parent, child = socket.socketpair()
        parent.settimeout(60)
        link = member.with_name("barrier")
        with parent, child, mount("--workers", "4", barrier=(link, child), crash=True) as send:
            file = opened(send, flags=os.O_RDWR)

            def put(pos):
                data = rng.randbytes(PAGE)
                write(send, file, pos, data)
                expected[pos:pos+PAGE] = data

            link.symlink_to(member)
            for i in range(64):
                put(i * PAGE)
            require(parent.recv(1) == b"B", "missing first barrier")
            for i in rng.sample(range(count), count):
                put((64 + 2 * i) * PAGE)
            sync(send, file)
            while not log_stats(send, file)[9]:
                os.write(parent.fileno(), b"R")
                require(parent.recv(1) == b"B", "missing backlog barrier")

            # Publication cannot finish while we hold this descriptor.
            # Replacing selected pages also tests the frozen prefix.
            pending = latency(send, file, [(64 + 2 * i) * PAGE for i in rng.sample(range(count), 100)])
            stats = log_stats(send, file)
            require(stats[9] == 1 and not stats[8], ("unexpected progress or retry", stats))
            link.unlink()
            os.write(parent.fileno(), b"R")
            deadline = time.monotonic() + 60
            while log_stats(send, file)[9] < 2:
                require(time.monotonic() < deadline, "backlog did not retire")
                time.sleep(.005)
            stats = log_stats(send, file)
            require(64 < stats[6] <= 64 + (stats[9] - 1) * 1024 and not stats[8],
                    ("unbounded or stalled backlog installation", stats))
        with mount("--drain-log") as send:
            compare(send, opened(send), expected)
        detach()
        print("PASS 4 KiB write + sync us p50 p99 max, control", *control, "backlog", *pending)


def crashes():
    rng = Random(args.seed)
    with volume(args.bindir) as (mount, member, detach):
        expected = bytearray(rng.randbytes(128 * PAGE))
        appended = bytearray()
        with mount("--drain-log") as send:
            file = create(send)
            create(send, b"scratch")
            for off in range(0, len(expected), 65536):
                write(send, file, off, expected[off:off+65536])
        for trial in range(args.cuts):
            background = trial % 2
            link = member.with_name(f"barrier-{trial}")
            parent, child = socket.socketpair()
            parent.settimeout(60)
            with parent, child, mount(crash=True, barrier=(link, child)) as send:
                file = opened(send, flags=os.O_RDWR)
                scratch = opened(send, b"scratch", os.O_RDWR | os.O_DSYNC)
                # Distinct cold pages. The final operation targets another
                # inode so no unacknowledged update can hide a synced byte.
                for index in rng.sample(range(128), 63 if background else rng.randrange(8, 55)):
                    first = index * PAGE + rng.randrange(256)
                    data = rng.randbytes(rng.randint(1, PAGE - first % PAGE))
                    write(send, file, first, data)
                    expected[first:first+len(data)] = data
                    if rng.randrange(4) == 0:
                        sync(send, file)
                sync(send, file)
                suffix = rng.randbytes(PAGE if background else 65536)
                if background:
                    link.symlink_to(member)
                    write(send, scratch, len(appended), suffix)
                    appended.extend(suffix)
                    require(parent.recv(1) == b"B", "missing native barrier")
                    # The worker is inside fsync on a native member.
                    # Both syncs must return without unblocking it.
                    sync(send, file)
                    send(30, 1, bytes(16))
                else:
                    link.symlink_to(member.with_name("write-log-1"))
                    write(send, scratch, len(appended), suffix, wait=False)
                    require(parent.recv(1) == b"B", "missing second leg barrier")
                    require(not send.reply_ready(), "O_DSYNC replied before both log legs")
                time.sleep(rng.random() * .0005)
            for mode in ("--read-only", "--drain-log"):
                with mount(mode) as send:
                    compare(send, opened(send), expected)
                    other = opened(send, b"scratch")
                    # Only the interrupted last append can be absent or
                    # present. Once observed, require exactly the same cut.
                    if not background and mode == "--read-only":
                        size = unpack_from("Q", send(3, other[0], bytes(16)), 24)[0]
                        if size == len(appended) + len(suffix):
                            appended.extend(suffix)
                    compare(send, other, appended)
            print("PASS SIGKILL", trial, "background" if background else "foreground",
                  len(expected) + len(appended), flush=True)
        detach()
        with mount("--read-only") as send:
            compare(send, opened(send), expected)
            compare(send, opened(send, b"scratch"), appended)


def resume_writes(send, parent, pending, start):
    deadline = start + 60
    barriers = 0
    while True:
        time.sleep(.020)
        barriers += 1
        os.write(parent.fileno(), b"R")
        while not send.reply_ready() and not select.select([parent], [], [], .005)[0]:
            require(time.monotonic() < deadline, "credit wait stalled")
        if send.reply_ready():
            break
        require(parent.recv(1) == b"B", "worker stopped")
    replies = sorted(unpack_from("IiQI", send.receive()) for _ in pending)
    require(replies == [(24, 0, request, PAGE) for request in pending], ("bad retry replies", replies))
    elapsed = time.monotonic() - start
    require(barriers >= 2 and elapsed >= .020 * barriers, (barriers, elapsed))
    return barriers, elapsed


def wait_events(trace):
    events = []
    for line in trace.decode().splitlines():
        if line.startswith("wait "):
            _, ns, tid, packet, event = line.split(" ", 4)
            events.append((int(ns), tid, int(packet), event))
    return sorted(events)


@contextmanager
def trace_leg(member):
    with patch.dict(os.environ, {"SHORAFS_TRACE_LEG": str(member.with_name("write-log-0"))}):
        yield bytearray()


def check_turns(trace, packets, reason, count):
    """Positive controls for refusal, member completion and worker handoff."""
    events = wait_events(trace)
    for request in packets:
        waiting = False
        turns = resumes = retries = 0
        for _, _, packet, event in events:
            if packet == request and event == reason:
                waiting = True
                turns = resumes = 0
            elif waiting and event == "resume":
                resumes += 1
            elif waiting and event == "done":
                turns += 1
            elif packet == request and event == "retry":
                require(waiting and resumes and turns == 1, (request, reason, resumes, turns))
                waiting = False
                retries += 1
        require(not waiting and retries == count, ("wrong retry trace", request, retries))


def credits():
    """Exhaust slot credits while holding the first 64-page checkpoint."""
    with volume(args.bindir, 1, 64 << 20) as (mount, member, detach):
        with mount("--drain-log") as send:
            create(send)
        parent, child = socket.socketpair()
        parent.settimeout(60)
        link = member.with_name("slow-member")
        expected = bytearray()
        with parent, child, trace_leg(member) as trace, mount(
                "--workers", "4", barrier=(link, child), crash=True, trace=trace) as send:
            file = opened(send, flags=os.O_RDWR)
            link.symlink_to(member)

            def append(pages):
                data = bytes([len(expected) // PAGE % 251]) * (pages * PAGE)
                write(send, file, len(expected), data)
                expected.extend(data)

            for _ in range(4):
                append(16)
            require(parent.recv(1) == b"B", "worker missed the cold target")
            # 256 arena pages, 24 slots each. Two slots for the file and
            # three per new page. Cross three zone ends without a retry.
            limit = (256 * 24 - 2) // 3
            start = time.monotonic()
            while len(expected) < limit * PAGE:
                append(min(16, limit - len(expected) // PAGE))
            sync(send, file)
            funded = time.monotonic() - start
            before = log_stats(send, file)
            require(before[0] == len(expected) and before[3] < before[4] and not any(before[5:]), before)
            require(not unpack_from("Q", send(17, 1), 32)[0], "loose slot fixture")
            start = time.monotonic()
            pending = [write(send, file, 0, b"z" * PAGE, flags=os.O_RDWR | os.O_APPEND, wait=False)
                       for _ in range(2)]
            while log_stats(send, file)[8] < len(pending):
                require(time.monotonic() - start < 60, "missing refusals")
            # A waiting request must not stop a funded replacement or
            # access to V. The replacement inherits an unsubmitted page.
            write(send, file, 512 * PAGE, b"y" * PAGE)
            expected[512*PAGE:513*PAGE] = b"y" * PAGE
            # Resolve O_APPEND again after an intervening sparse growth.
            expected.extend(bytes(PAGE))
            send(4, file[0], pack("I12xQ64x", 8, len(expected)))
            sync(send, file)
            require(read(send, file, 512 * PAGE, PAGE) == b"y" * PAGE, "stale page while waiting")
            require(not send.reply_ready(), "unfunded write acknowledged")
            barriers, elapsed = resume_writes(send, parent, pending, start)
            expected.extend(b"z" * (len(pending) * PAGE))
            sync(send, file)
            after = log_stats(send, file)
            require(after[5:] == (1, 64, 0, len(pending), 1), ("waited past first funded turn", after))
        check_turns(trace, pending, "shoraFS log credits exhausted", 1)
        with mount("--drain-log") as send:
            compare(send, opened(send), expected)
        detach()
        with mount("--read-only") as send:
            compare(send, opened(send), expected)
        print(f"PASS {limit-64} pages in {funded:.3f}s with zero batches, two refusals, "
              f"one batch, {barriers} delayed barriers, {elapsed:.3f}s", flush=True)


def packed(log_block):
    """Keep the synced suffix below the cold target and inside one segment."""
    rng = Random(args.seed)
    expected = bytearray(41 * PAGE)
    positions = rng.sample(range(41), 41)
    with volume(args.bindir, log_block=log_block) as (mount, member, detach):
        path = member.parent / "mnt" / "file"
        with mount("--workers", "8", kernel=args.mounted, **({} if args.mounted else {"crash": True})) as client:
            if args.mounted:
                handle = path.open("xb", buffering=0)
            else:
                file = create(client)
                handle = nullcontext()

            def occupied():
                if not args.mounted:
                    return log_stats(client, file)[3]
                stats = subprocess.check_output([args.bindir / "shorafs", "cache", "stats", path])
                return json.loads(stats)["log_occupied_bytes"]

            with handle as stream, ThreadPoolExecutor(32) as pool:
                for depth in (1, 8, 32):
                    before = occupied()
                    batch = [(positions.pop() * PAGE, rng.randbytes(PAGE)) for _ in range(depth)]
                    for pos, data in batch:
                        expected[pos:pos+PAGE] = data
                    if args.mounted:
                        jobs = [pool.submit(os.pwrite, stream.fileno(), data, pos) for pos, data in batch]
                        require(all(job.result() == PAGE for job in jobs), "short mounted write")
                        os.fsync(stream.fileno())
                    else:
                        pending = {write(client, file, pos, data, wait=False) for pos, data in batch}
                        while pending:
                            length, code, seq, count = unpack_from("IiQI", client.receive())
                            require((length, code, count) == (24, 0, PAGE), "bad page reply")
                            pending.remove(seq)
                        sync(client, file)
                    used = occupied() - before
                    require(used == depth * (PAGE + log_block), ("wrong ring charge", depth, used))
            if args.mounted:
                client.kill()
                client.wait(timeout=30)

        def verify(option):
            with mount(option, kernel=args.mounted) as client:
                if args.mounted:
                    require(path.read_bytes() == expected, ("wrong synced prefix", option))
                else:
                    compare(client, opened(client), expected)

        verify("--read-only")
        verify("--drain-log")
        detach()
        verify("--read-only")
    print(f"PASS mirrored {PAGE + log_block}-byte frames at depths 1, 8 and 32, crash, replay and detach", flush=True)


def segment(log_block):
    """The first 64 pages retire half a segment. Only the next 64 free space."""
    # A page of creates and a header leave exactly 128 frames. The other
    # three segments have a spare page each.
    size = 2 * PAGE + 4 * (2 * PAGE + 128 * (PAGE + log_block))
    with volume(args.bindir, 1, size, log_block=log_block) as (mount, member, detach):
        with mount("--drain-log") as send:
            create(send)
            for i in range(PAGE // log_block - 1):
                create(send, f"other{i}".encode())
        parent, child = socket.socketpair()
        parent.settimeout(60)
        link = member.with_name("slow-member")
        expected = bytearray()
        with parent, child, trace_leg(member) as trace, mount(
                "--workers", "4", barrier=(link, child), crash=True, trace=trace) as send:
            file = opened(send, flags=os.O_RDWR)
            link.symlink_to(member)
            for i in range(512):
                data = bytes([i % 251]) * PAGE
                write(send, file, len(expected), data)
                expected.extend(data)
                if i == 63:
                    require(parent.recv(1) == b"B", "worker missed the cold target")
                if i == 270:
                    # Past half full, still more than two turns of room
                    # even with the first turn frozen at its barrier.
                    profile = log_stats(send, file, profile=True)
                    require(profile[4:8] == (0, 0, 0, 0), ("early pacing", profile))
            before = log_stats(send, file)
            require(before[4] - before[3] == PAGE and not any(before[5:]), before)
            start = time.monotonic()
            pending = write(send, file, len(expected), b"z" * PAGE, wait=False)
            while not log_stats(send, file)[8]:
                require(time.monotonic() - start < 60, "no ring refusal")
            barriers, elapsed = resume_writes(send, parent, [pending], start)
            expected.extend(b"z" * PAGE)
            sync(send, file)
            after = log_stats(send, file)
            require(after[5:] == (2, 128, 0, 2, 2), ("waited past segment release", after))
            turns, wall, gaps, gap, paced, pacing, waits, refused, cpu = log_stats(send, file, profile=True)
            require(turns >= 2 and gaps == turns - 1 and wall and gap and cpu, "missing worker clocks")
            require(paced and pacing and waits == 2 and refused, "missing pacing or refusal time")
        check_turns(trace, [pending], "log ring full", 2)
        with mount("--drain-log") as send:
            compare(send, opened(send), expected)
        detach()
        print(f"PASS block {log_block}, one segment, two batches, {barriers} delayed barriers, {elapsed:.3f}s", flush=True)


def pressure():
    with volume(args.bindir, 1, 131072) as (mount, member, detach):
        trace = bytearray()
        expected = bytearray()
        with mount(trace=trace) as send:
            file = create(send)
            blocks, _, available = unpack_from("QQQ", send(17, 1))
            require(available == blocks * 5 // 6, ("wrong evacuation reserve", available, blocks))
            for i in range(blocks + 1):
                page = bytes([i % 251]) * PAGE
                code = write(send, file, len(expected), page, error=None)
                if code == -errno.ENOSPC:
                    break
                require(code == 0, (i, code))
                expected.extend(page)
            else:
                raise AssertionError("disk never filled")
            # The sixth zone is the empty evacuation reserve.
            require(i == available, ("premature ENOSPC", i, available))
            require(unpack_from("Q", send(17, 1), 16)[0] == 0, "statfs after full disk")
            sync(send, file)
            compare(send, file, expected)
        stats = json.loads(trace.splitlines()[-1])
        # Scheduling may let the worker win every race against the next
        # admission. In either case the input spans many complete laps.
        require(stats["log_batches"] and (stats["log_retries"] or stats["log_background_batches"]), stats)
        require(stats["log_min_free_append_pages"] == 0 and stats["log_peak_append_pages_percent"] == 100, stats)
        with mount("--read-only") as send:
            compare(send, opened(send), expected)
        with mount("--drain-log") as send:
            send(10, 1, b"file\0")
            write(send, create(send), 0, b"after full")
        with mount("--read-only") as send:
            compare(send, opened(send), b"after full")
        print("PASS full disk and ring", i, "pages", stats["log_retries"], "retries", flush=True)


def layouts():
    dense = bytes(range(256)) * 16385
    far = 2**32 + 4094
    for layout in ("raid6", "raid5", "raid0"):
        with volume(args.bindir, layout=layout) as (mount, member, detach):
            with mount(crash=True) as send:
                file = create(send)
                for pos in range(0, len(dense), 32768):
                    write(send, file, pos, dense[pos:pos+32768])
                write(send, file, far, b"tail")
                sync(send, file)
                stats = log_stats(send, file, collect=True)
                require(stats[0] == 0 and stats[5] > 0, "collection did not drain the log")
            with mount("--drain-log") as send:
                file = opened(send, flags=os.O_RDWR)
                for pos in range(0, len(dense), 65536):
                    part = dense[pos:pos+65536]
                    require(read(send, file, pos, len(part)) == part, "dense data changed")
                require(read(send, file, far-12, 16) == bytes(12) + b"tail", "sparse tail changed")
                for size in (4101, 16384):
                    send(4, file[0], pack("I12xQ64x", 8, size))
                compare(send, file, dense[:4101] + bytes(16384-4101))
            with mount("--read-only") as send:
                compare(send, opened(send), dense[:4101] + bytes(16384-4101))
        print("PASS", layout, "large file, sparse tail, collection and truncate", flush=True)


def daemon_user_clock(pid):
    # Linux stat field 14, in clock ticks for the whole thread group.
    # The virtual clock's raw tick samples can alias periodic requests.
    path = Path(f"/proc/{pid}/stat")
    ticks = os.sysconf("SC_CLK_TCK")
    return lambda: int(path.read_bytes().rsplit(b")", 1)[1].split()[11]) * 10**9 // ticks


def daemon_clock(pid):
    # The process clock includes the dispatch threads and maintenance.
    clock = ctypes.c_int()
    require(ctypes.CDLL(None).clock_getcpuclockid(pid, ctypes.byref(clock)) == 0, "daemon clock")
    return lambda: time.clock_gettime_ns(clock.value)


def mounted_writes(binary, mount, path, opts, depth, writes, expected, legs):
    with mount("--workers", "4", *opts, kernel=True) as daemon:
        cpu = daemon_clock(daemon.pid)
        with path.open("r+b", buffering=0) as f, ThreadPoolExecutor(max_workers=depth) as pool:
            def issue(pair):
                at, data = pair
                require(os.pwrite(f.fileno(), data, at) == len(data), "short pwrite")

            start_cpu = cpu()
            start = time.monotonic_ns()
            if depth == 1:
                for pair in writes:
                    issue(pair)
            else:
                # Complete each permutation before reusing an offset.
                for i in range(0, len(writes), 1024):
                    list(pool.map(issue, writes[i:i+1024]))
            elapsed = time.monotonic_ns() - start
            written = cpu() - start_cpu
            os.fsync(f.fileno())
            synced = cpu() - start_cpu
        stats = json.loads(subprocess.check_output([binary / "shorafs", "cache", "stats", path])) if legs else {}
        daemon.kill()
        daemon.wait(timeout=30)
    with mount("--read-only", kernel=True):
        require(path.read_bytes() == expected, "wrong file after fsync and SIGKILL")
    return (elapsed, written, synced), stats


def packet_writes(mount, opts, depth, writes, expected, legs):
    trace = bytearray()
    with mount("--workers", "4", *opts, trace=trace) as send:
        file = opened(send, flags=os.O_RDWR)
        cpu = daemon_clock(send.pid)
        pending = set()

        def receive():
            length, code, seq, written = unpack_from("IiQI", send.receive())
            require((length, code, written) == (24, 0, len(writes[0][1])), "bad queued reply")
            pending.remove(seq)

        start_cpu = cpu()
        start = time.monotonic_ns()
        for i, (at, data) in enumerate(writes):
            if i % 1024 == 0:
                while pending:
                    receive()
            pending.add(write(send, file, at, data, wait=False))
            if len(pending) == depth:
                receive()
        while pending:
            receive()
        elapsed = time.monotonic_ns() - start
        written = cpu() - start_cpu
        sync(send, file)
        synced = cpu() - start_cpu
        if legs:
            retries = log_stats(send, file)[8]
            require(log_stats(send, file, collect=True)[0] == 0, "incomplete drain")
        drained = cpu() - start_cpu
    stats = json.loads(trace.splitlines()[-1])
    if legs:
        stats["log_retries"] = retries  # Exclude waiting for explicit collection.
    with mount("--read-only") as send:
        compare(send, opened(send), expected)
    return (elapsed, written, synced, drained), stats


def buffered(binary, legs, depth, sequential, trial, kernel=False):
    rng = Random(args.seed + trial)
    size = (1 << 20 if kernel else 65536) if sequential else PAGE
    count = (32 << 20) // size if sequential else 4096
    expected = bytearray(0 if sequential else 1024 * PAGE)
    with volume(binary, legs, 64 << 20, large=True) as (mount, member, detach):
        path = member.with_name("mnt") / "file"
        with mount(*(["--drain-log"] if legs else []), kernel=kernel) as handle:
            if kernel:
                require(path.write_bytes(expected) == len(expected), "short seed")
            else:
                file = create(handle)
                for start in range(0, len(expected), 65536):
                    write(handle, file, start, bytes(65536))
        opts = [] if legs else ["--stage", str(member.with_name("stage")), str(64 << 20)]
        offsets = range(count) if sequential else [i for _ in range(4) for i in rng.sample(range(1024), 1024)]
        writes = [(i * size, rng.randbytes(size)) for i in offsets]
        for at, data in writes:
            expected[at:at+size] = data
        if kernel:
            times, stats = mounted_writes(binary, mount, path, opts, depth, writes, expected, legs)
        else:
            times, stats = packet_writes(mount, opts, depth, writes, expected, legs)
        print(trial, legs, depth, size, count, *(round(t / count / 1000, 2) for t in times),
              *(stats.get("log_" + key, 0) for key in ("retries", "background_batches", "batches", "pages", "copies")),
              flush=True)


def wait_for_retry(retries):
    deadline = time.monotonic() + 10
    while not retries():
        require(time.monotonic() < deadline, "append never waited for remap")
        time.sleep(.001)


def remap_mounted(point, extra, small, release):
    def retries():
        stats = subprocess.check_output([args.bindir / "shorafs", "cache", "stats", point / "small"], timeout=10)
        return json.loads(stats)["log_retries"]

    def foreground():
        wait_for_retry(retries)
        with (point / "small").open("r+b", buffering=0) as other:
            require(other.write(small) == PAGE, "short overwrite")
            os.fsync(other.fileno())
            require(os.pread(other.fileno(), PAGE, 0) == small, "wrong small read")

    with (point / "file").open("ab", buffering=0) as stream, ThreadPoolExecutor(2) as pool:
        append = pool.submit(stream.write, extra)
        try:
            pool.submit(foreground).result(timeout=15)
            require(not append.done(), "append crossed held copy")
        finally:
            release()
        require(append.result(timeout=30) == len(extra), "short resumed append")
        os.fsync(stream.fileno())


def remap_packets(send, end, extra, small, parent, release):
    file = opened(send, flags=os.O_RDWR)
    other = opened(send, b"small", os.O_RDWR)
    pending = write(send, file, end, extra, wait=False)
    if args.bench:
        # The old daemon only starts copying when the append arrives.
        require(parent.recv(1) == b"B", "no remap")
    else:
        wait_for_retry(lambda: log_stats(send, other)[8])
    samples = []
    for i in range(16):
        start = time.perf_counter_ns()
        seq = write(send, other, 0, small, wait=False)
        if args.bench and not i:
            release()
        while True:
            length, code, reply, count = unpack_from("IiQI", send.receive())
            require((length, code) == (24, 0), "write failed")
            if reply == seq:
                require(count == PAGE, "short small write")
                break
            require(args.bench and reply == pending and count == len(extra), "early append")
            pending = None
        samples.append(time.perf_counter_ns() - start)
    if not args.bench:
        sync(send, other)
        require(read(send, other, 0, PAGE) == small and read(send, file, 0, PAGE) == b"a" * PAGE,
                "wrong data while waiting")
        require(not send.reply_ready(), "append crossed held copy")
        release()
    if pending:
        require(unpack_from("IiQI", send.receive()) == (24, 0, pending, len(extra)), "append stalled")
    sync(send, file)
    print(f"{end >> 20} MiB prefix, longest of 16 small writes {max(samples)/1e6:.3f} ms", flush=True)


def remap():
    """Kill at a native barrier, then stop the first scratch write on restart."""
    mib = 1 << 20
    chunk = b"a" * mib
    extra = b"b" * mib
    small = b"c" * PAGE
    for used in ((2,) if args.bench else (16, 158)):  # Six 32 MiB logical zones, one held for evacuation.
        with volume(args.bindir, large=True, unit=4) as (mount, member, detach):
            with mount("--drain-log") as send:
                file = create(send)
                create(send, b"small")
                for i in range(used):
                    write(send, file, i * mib, chunk)
                sync(send, file)
            end = used * mib
            link = member.with_name("barrier")
            parent, child = socket.socketpair()
            parent.settimeout(15)
            with parent, child, mount(barrier=(link, child), crash=True) as send:
                file = opened(send, flags=os.O_RDWR)
                link.symlink_to(member)
                write(send, file, end, b"x" * mib, wait=False)
                send(20, file[0], pack("QII", file[1], 0, 0), wait=False)
                require(parent.recv(1) == b"B", "missing uncommitted append barrier")
            link.unlink()
            gate = member.with_name("copy")
            gate.symlink_to(member)
            parent, child = socket.socketpair()
            parent.settimeout(15)

            def release():
                gate.unlink()
                os.write(parent.fileno(), b"R")

            opts = ("--workers", "4", "--cache-bytes", "0")
            env = dict(SHORAFS_TEST_WRITE=str(gate), SHORAFS_TEST_SOCKET=str(child.fileno()))
            if args.mounted:
                env["SHORAFS_TEST_MOUNT"] = "1"
            with parent, child, patch.dict(os.environ, env), mount(
                    *opts, kernel=args.mounted, instrumented=True, pass_fds=(child.fileno(),)) as send:
                if not args.bench:
                    require(parent.recv(1) == b"B", "no idle remap")
                if args.mounted:
                    remap_mounted(member.with_name("mnt"), extra, small, release)
                else:
                    remap_packets(send, end, extra, small, parent, release)
            with mount("--drain-log") as send:
                compare(send, opened(send, b"small"), small)
                file = opened(send)
                require(unpack_from("Q", send(3, file[0], bytes(16)), 24)[0] == end + mib, "wrong resumed size")
                require(read(send, file, end - PAGE, PAGE * 2) == chunk[-PAGE:] + extra[:PAGE], "wrong seam")
                for offset in range(0, mib, 65536):
                    require(read(send, file, end + offset, 65536) == extra[offset:offset+65536], "wrong resumed data")
            detach()
            print(f"PASS remap after {used} MiB, sync, replay and detach", flush=True)


def slices():
    """One 64-page pack reads back 128 KiB per member. No individual old shard is needed."""
    rng = Random(args.seed)
    mib = 1 << 20
    expected = bytearray(rng.randbytes(8 * mib))
    with volume(args.bindir, 1, 64 * mib, large=True) as (mount, member, detach):
        point = member.with_name("mnt")
        with mount("--drain-log", kernel=args.mounted) as send:
            if args.mounted:
                (point / "file").write_bytes(expected)
            else:
                file = create(send)
                for pos in range(0, len(expected), mib):
                    write(send, file, pos, expected[pos:pos+mib])
                sync(send, file)

        gate = member.with_name("old-shard")
        parent, child = socket.socketpair()
        env = dict(SHORAFS_TEST_READ=str(gate), SHORAFS_TEST_SOCKET=str(child.fileno()))
        if args.mounted:
            env["SHORAFS_TEST_MOUNT"] = "1"
        with parent, child, patch.dict(os.environ, env):
            # Let unexpected reads finish and report their count after shutdown.
            os.write(parent.fileno(), b"R" * 256)
            with mount("--workers", "4", "--drain-log", kernel=args.mounted, instrumented=True,
                       pass_fds=(child.fileno(),)) as send:
                with (point / "file").open("r+b", buffering=0) if args.mounted else nullcontext() as fd:
                    if not args.mounted:
                        file = opened(send, flags=os.O_RDWR)
                    gate.symlink_to(member)
                    for i in rng.sample(range(64), 64):
                        at = i * 128 * 1024 + (1 + i % 14) * PAGE
                        data = rng.randbytes(PAGE)
                        if args.mounted:
                            require(os.pwrite(fd.fileno(), data, at) == PAGE, "short page")
                        else:
                            write(send, file, at, data)
                        expected[at:at+PAGE] = data
                    if args.mounted:
                        os.fsync(fd.fileno())
                    else:
                        sync(send, file)
            require(not select.select([parent], [], [], 0)[0], "installation read old shards")
        detach()
        with mount("--read-only", kernel=args.mounted) as send:
            if args.mounted:
                require((point / "file").read_bytes() == expected, "wrong retained data")
            else:
                compare(send, opened(send), expected)
        print("PASS cold overwrites, retained pages and detached check", flush=True)


def first():
    """Hold the first member write after a clean close. Both new files must reach the log."""
    mib = 1 << 20
    direct = b"a" * mib
    buffered = b"b" * (4 * mib)
    with volume(args.bindir, 1, 256 * mib, large=True) as (mount, member, detach):
        subprocess.run([args.bindir / "shora_test_logged_session", "backlog"],
                       cwd=member.parent, check=True, timeout=90)
        gate = member.with_name("install")
        gate.symlink_to(member)
        parent, child = socket.socketpair()
        parent.settimeout(15)
        env = dict(SHORAFS_TEST_WRITE=str(gate), SHORAFS_TEST_SOCKET=str(child.fileno()))
        if args.mounted:
            env["SHORAFS_TEST_MOUNT"] = "1"
        opts = ("--workers", "32", "--parallel-reads", "--kernel-cache")
        with parent, child, patch.dict(os.environ, env), mount(
                *opts, kernel=args.mounted, instrumented=True, pass_fds=(child.fileno(),)) as send:
            point = member.with_name("mnt")

            def append():
                with mmap.mmap(-1, mib) as data:
                    data[:] = direct
                    fd = os.open(point / "direct", os.O_CREAT | os.O_APPEND | os.O_WRONLY | os.O_DIRECT, 0o600)
                    try:
                        require(os.write(fd, data) == mib, "short direct append")
                    finally:
                        os.close(fd)

            def barrier():
                with (point / "buffered").open("w+b", buffering=0) as f:
                    require(f.write(buffered) == len(buffered), "short buffered write")
                    os.fsync(f.fileno())
                    require(os.pread(f.fileno(), PAGE, 0) == buffered[:PAGE], "wrong buffered data")

            def packets():
                flags = os.O_RDWR | os.O_DIRECT
                one = create(send, b"direct", flags)
                four = create(send, b"buffered")
                pending = {write(send, one, 0, direct, flags=flags, wait=False),
                           write(send, four, 0, buffered[:mib], wait=False)}
                while pending:
                    length, code, seq, count = unpack_from("IiQI", send.receive())
                    require((length, code, count) == (24, 0, mib), ("first write", code, count))
                    pending.remove(seq)
                for at in range(mib, len(buffered), mib):
                    write(send, four, at, buffered[at:at+mib])
                sync(send, four)
                require(read(send, four, 0, PAGE) == buffered[:PAGE], "wrong page during install")

            with ThreadPoolExecutor(2) as pool:
                try:
                    require(parent.recv(1) == b"B", "no installation write")
                    tasks = (append, barrier) if args.mounted else (packets,)
                    for job in [pool.submit(task) for task in tasks]:
                        job.result(timeout=10)
                finally:
                    gate.unlink()
                    os.write(parent.fileno(), b"R" * 32)
        with mount("--drain-log") as send:
            compare(send, opened(send, b"direct"), direct)
            compare(send, opened(send, b"buffered"), buffered)
        detach()
        print("PASS first writes and fsync during held installation, clean reopen and detach", flush=True)


def dirty():
    """Kill both writers with a committed backlog and check every acknowledged prefix."""
    mib = 1 << 20
    flags = os.O_RDWR | os.O_DIRECT
    names = (b"stream", b"side")
    sizes = (mib, PAGE)
    written = [0, 0]
    synced = [0, 0]
    barriers = [0, 0]
    progress = []
    longest = [0., 0.]

    def pattern(lane, index):
        return pack("<II", lane + 1, index) * (sizes[lane] // 8)

    def complete(lane, cut):
        barriers[lane] += 1
        # Either sync covers earlier completions on both files.
        for i in range(2):
            synced[i] = max(synced[i], cut[i])

    def packets(send):
        handles = (create(send, names[0], flags), create(send, names[1]))
        pending = {}

        def submit(lane, barrier=False):
            handle = handles[lane]
            before = time.monotonic()
            if barrier:
                # FUSE_FSYNC_FDATASYNC is bit zero.
                seq = send(20, handle[0], pack("QII", handle[1], lane, 0), wait=False)
                pending[seq] = lane, tuple(written), before
            else:
                i = written[lane]
                seq = write(send, handle, i * sizes[lane], pattern(lane, i),
                            flags=os.O_RDWR if lane else flags, wait=False)
                pending[seq] = lane, None, before

        start = time.monotonic()
        submit(0)
        submit(1)
        while True:
            reply = send.receive()
            length, error, seq = unpack_from("IiQ", reply)
            lane, cut, before = pending.pop(seq)
            require(not error, ("concurrent I/O", lane, error))
            if not lane:
                i = int(cut is not None)
                longest[i] = max(longest[i], time.monotonic() - before)
            if cut:
                require(length == 16, "sync reply")
                complete(lane, cut)
                submit(lane)
            else:
                require(length == 24 and unpack_from("I", reply, 16)[0] == sizes[lane], "short write")
                written[lane] += 1
                if not lane:
                    progress.append(time.monotonic() - start)
                submit(lane, lane or written[lane] % 64 == 0)
            elapsed = time.monotonic() - start
            if elapsed >= 5 and all(barriers):
                # Both lanes still have a packet outstanding at SIGKILL.
                return elapsed
            require(elapsed < 45, ("missing concurrent sync", written, barriers))

    def kernel(daemon, point):
        start = time.monotonic()
        stopping = Event()

        def writer(lane):
            fd = os.open(point / names[lane].decode(), os.O_EXCL | os.O_CREAT | (os.O_RDWR if lane else flags), 0o600)
            try:
                with os.fdopen(fd, "r+b", buffering=0), mmap.mmap(-1, sizes[lane]) as data:
                    while not stopping.is_set():
                        i = written[lane]
                        data[:] = pattern(lane, i)
                        before = time.monotonic()
                        require(os.pwrite(fd, data, i * sizes[lane]) == len(data), "short write")
                        written[lane] += 1
                        if not lane:
                            progress.append(time.monotonic() - start)
                            longest[0] = max(longest[0], time.monotonic() - before)
                        if lane or written[lane] % 64 == 0:
                            before = time.monotonic()
                            (os.fdatasync if lane else os.fsync)(fd)
                            if not lane:
                                longest[1] = max(longest[1], time.monotonic() - before)
                            # Buffered data on another inode may still
                            # be in the kernel and absent from V.
                            synced[lane] = written[lane]
                            barriers[lane] += 1
            except OSError as e:
                if not stopping.is_set() or e.errno not in (errno.EIO, errno.ENOTCONN, errno.ECONNABORTED):
                    raise

        with ThreadPoolExecutor(2) as pool:
            jobs = [pool.submit(writer, lane) for lane in range(2)]
            while time.monotonic() - start < 45 and not any(job.done() for job in jobs):
                time.sleep(.01)
                if time.monotonic() - start >= 5 and all(barriers):
                    break
            elapsed = time.monotonic() - start
            stopping.set()
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "daemon did not stop")
            for job in jobs:
                job.result()
        return elapsed

    with volume(args.bindir, 1, 4096 * mib, large=True, dirty=True) as (mount, member, _):
        subprocess.run([args.bindir / "shora_test_logged_session", "dirty"],
                       cwd=member.parent, check=True, timeout=600)
        with mount("--workers", "32", "--kernel-cache", "--parallel-reads",
                   kernel=args.mounted, **({} if args.mounted else {"crash": True})) as send:
            elapsed = kernel(send, member.with_name("mnt")) if args.mounted else packets(send)

        per_second = [0] * int(elapsed)
        for t in progress:
            if int(t) < len(per_second):
                per_second[int(t)] += 1
        print("MiB per full second", per_second, "syncs", barriers, "synced writes", synced, flush=True)
        print(f"stream max ms write={longest[0]*1000:.1f} fsync={longest[1]*1000:.1f}", flush=True)
        start_replay = time.monotonic()
        with mount("--read-only") as send:
            print(f"read-only replay through INIT {time.monotonic()-start_replay:.3f} s", flush=True)
            for lane, name in enumerate(names):
                handle = opened(send, name)
                for i in range(synced[lane]):
                    require(read(send, handle, i * sizes[lane], sizes[lane]) == pattern(lane, i),
                            ("lost synced write", name, i))
            handle = opened(send, b"backlog")
            pages = [bytes([i + 1]) * PAGE for i in range(251)]
            for i in range(1331):
                expected = b"".join(pages[(i * 256 + j) % 251] for j in range(256))
                require(read(send, handle, i * mib, mib) == expected, ("lost backlog MiB", i))
        require(all(barriers) and synced[0] >= 64, "no acknowledged stream or side sync")
        require(elapsed >= 5 and all(per_second), ("stream stalled", per_second))
    print("PASS dirty mount, direct stream, fdatasync, SIGKILL and replay", flush=True)


def stream():
    mib = 1 << 20
    total = args.stream_mib * mib
    for legs in (0, 1, 2):
        with volume(args.bindir, legs, large=True) as (mount, member, detach):
            for flags in (os.O_RDWR | os.O_DIRECT, os.O_RDWR):
                expected = Random(args.seed + flags).randbytes(total)
                opts = [] if legs else ["--stage", member.with_name(f"scratch-{flags}"), 16 * mib]
                if not flags & os.O_DIRECT:
                    opts.append("--kernel-cache")
                name = str(flags).encode()
                with mount("--workers", "4", *map(str, opts), crash=True) as send:
                    file = create(send, name, flags)
                    start = time.monotonic()
                    for base in range(0, len(expected), 16 * mib):
                        pending = {write(send, file, at, expected[at:at+mib], flags=flags, wait=False)
                                   for at in range(base, base + 16 * mib, mib)}
                        while pending:
                            length, code, seq, count = unpack_from("IiQI", send.receive())
                            require((length, code, count) == (24, 0, mib), ("stream write", code, count))
                            pending.remove(seq)
                    written = time.monotonic()
                    sync(send, file)
                    elapsed = time.monotonic() - start
                    if legs:
                        stats = log_stats(send, file)
                        require(not stats[0] and not stats[6] and stats[3] < mib, ("payload in log", stats))
                    print(f"stream legs={legs} direct={bool(flags & os.O_DIRECT)} "
                          f"{args.stream_mib/elapsed:.1f} MiB/s through sync, {1000*(elapsed-(written-start)):.1f} ms sync", flush=True)
                with mount("--read-only") as send:
                    compare(send, opened(send, name), expected)
            if legs:
                with mount("--drain-log") as send:
                    compare(send, opened(send, name), expected)
                detach()
                with mount("--read-only") as send:
                    for flags in (os.O_RDWR | os.O_DIRECT, os.O_RDWR):
                        compare(send, opened(send, str(flags).encode()), Random(args.seed + flags).randbytes(total))
    print("PASS stream SIGKILL, replay and detach", flush=True)


def latency():
    """Queue an independent O_DSYNC overwrite alongside each stream burst."""
    for trial in range(args.rounds):
        with volume(args.bindir, 1, large=True) as (mount, member, detach):
            flags = os.O_RDWR | os.O_DSYNC
            with mount("--workers", "4", "--kernel-cache") as send:
                file, small = create(send), create(send, b"small", flags)
                write(send, small, 0, bytes(PAGE), flags=flags)
                samples = []
                size = args.packet
                packet = bytes([41]) * size
                for i in range(args.count):
                    pending = {write(send, file, i * (1 << 20) + pos, packet, wait=False)
                               for pos in range(0, 1 << 20, size)}
                    start = time.monotonic_ns()
                    other = write(send, small, 0, bytes([i % 251]) * PAGE, flags=flags, wait=False)
                    pending.add(other)
                    while pending:
                        length, code, seq, count = unpack_from("IiQI", send.receive())
                        if seq == other:
                            samples.append((time.monotonic_ns() - start) / 1000)
                        require((length, code, count) == (24, 0, PAGE if seq == other else size), "mixed write")
                        pending.remove(seq)
                sync(send, file)
                print(f"trial={trial} packet={size} O_DSYNC n={len(samples)} median={median(samples):.1f} "
                      f"p99={sorted(samples)[int(.99*len(samples))]:.1f} us", flush=True)


def measure(legs, trial):
    rng = Random(args.seed + trial)
    with volume(args.bindir, legs) as (mount, member, detach):
        drain = ["--drain-log"] if legs else []
        expected = bytearray(rng.randbytes(64 * PAGE))
        with mount(*drain) as send:
            file = create(send)
            for off in range(0, len(expected), 65536):
                write(send, file, off, expected[off:off+65536])
        for kind in ("overwrite", "create", "append"):
            samples, trace = [], bytearray()
            with mount(*drain, trace=trace) as send:
                file = opened(send, flags=os.O_RDWR)
                start = time.perf_counter_ns()
                for i in range(args.count):
                    pos = rng.randrange(64) * PAGE if kind == "overwrite" else len(expected)
                    data = rng.randbytes(512 if kind == "append" else PAGE)
                    name = str(i).encode()
                    t = time.perf_counter_ns()
                    if kind == "create":
                        new = create(send, name)
                        write(send, new, 0, data)
                        sync(send, new)
                        send(18, new[0], pack("QIIQ", new[1], os.O_RDWR, 0, 0))
                    else:
                        write(send, file, pos, data)
                        sync(send, file)
                    samples.append((time.perf_counter_ns() - t) / 1000)
                    if kind != "create":
                        expected[pos:pos+len(data)] = data
                end = time.perf_counter_ns()
            done = time.perf_counter_ns()
            stats = json.loads(trace.splitlines()[-1])
            print(f"{trial} {legs} {kind} {median(samples):.1f} {sorted(samples)[int(.99*args.count)]:.1f} "
                  f"{(end-start)/1e6:.2f} {(done-start)/1e6:.2f} {stats.get('log_batches', 0)}", flush=True)
        with mount("--read-only") as send:
            compare(send, opened(send), expected)


def wait_rows(output, trace, windows, kind, trial):
    """Match events by thread and packet. Time on another thread is overlap only."""
    intervals = []
    started = {}
    # A retry carries the actual admission error through the wait.
    for ns, tid, packet, event in wait_events(trace):
        if event in ("turn", "done"):
            continue
        if event == "delay":
            started[tid, "delay"] = ns, packet, event
        elif event in ("flushed", "locked", "ready", "retry", "resume"):
            begin, owner, cause = started.pop((tid, "delay" if event == "resume" else "wait"))
            require(owner == packet, "wait crossed packets")
            intervals.append((begin, ns, packet, cause))
            if event == "locked":
                started[tid, "wait"] = ns, packet, "priority"
        else:
            started[tid, "wait"] = ns, packet, event
    require(not started and intervals, "incomplete wait trace")
    for i, (start, stop) in enumerate(windows):
        waits = {}
        guards = []
        logs = 0
        for a, b, packet, cause in intervals:
            if packet and start <= a < stop:
                require(b <= stop, "reply before end of wait")
                waits[cause] = waits.get(cause, 0) + b - a
                if cause == "guard":
                    guards.append((a, b))
                logs += cause == "log"
        require(guards, "missing request guard")
        # Worker commits and floor releases take the guard. Count only
        # the part of their leg barriers inside a foreground lock wait.
        behind = sum(max(0, min(b, end) - max(a, begin))
                     for begin, end in guards for a, b, packet, cause in intervals
                     if not packet and cause == "log")
        delay = sum(max(0, min(b, stop) - max(a, start))
                    for a, b, packet, cause in intervals if cause == "delay")
        values = [waits.pop(key, 0) for key in ("guard", "priority", "log", "member")]
        output.writerow([kind, trial, i, stop-start, *values, logs, behind, delay,
                         sum(waits.values()), "|".join(waits)])
        require(not waits and not values[3], ("unexpected credit or member wait", i, waits, values))
        if args.hold:
            require(delay == stop-start and logs == 2, ("lost held barrier or log commit", i, delay, logs))


def delayed(output=None):
    """Start each 40-request burst at a real member barrier, with space to finish it."""
    if output:
        output.writerow(["kind", "trial", "request", "wall_ns", "guard_ns", "priority_ns", "log_ns",
                         "member_ns", "log_flushes", "guard_worker_log_ns", "delay_overlap_ns",
                         "retry_ns", "refusal"])
    print("workload samples median_us p99_us max_us barriers")
    for kind in ("overwrite", "create", "append"):
        rng = Random(args.seed)
        samples, barriers = [], []
        for trial in range(args.rounds):
            with volume(args.bindir, 1) as (mount, member, detach):
                expected = bytearray(rng.randbytes(64 * PAGE))
                with mount("--drain-log") as send:
                    create(send, b"driver")
                    file = create(send)
                    for pos in range(0, len(expected), 65536):
                        write(send, file, pos, expected[pos:pos+65536])
                parent, child = socket.socketpair()
                parent.settimeout(60)
                link = member.with_name("delay")
                windows = []
                capture = trace_leg(member) if output else nullcontext(bytearray())
                with parent, child, capture as trace:
                    with mount("--drain-log", barrier=(link, child), trace=trace) as send:
                        child.close()
                        driver = opened(send, b"driver", os.O_RDWR)
                        file = opened(send, flags=os.O_RDWR)
                        link.symlink_to(member)
                        for pos in range(0, len(expected), 65536):
                            write(send, driver, pos, expected[pos:pos+65536])
                        require(parent.recv(1) == b"B", "no worker barrier")

                        def resume():
                            while True:
                                time.sleep(.020)
                                barriers.append(1)
                                os.write(parent.fileno(), b"R")
                                if not parent.recv(1):
                                    return

                        pump = Thread(target=resume, daemon=True)
                        if not args.hold:
                            pump.start()
                        created = {}
                        for i in range(40):
                            pos = rng.randrange(64) * PAGE if kind == "overwrite" else len(expected)
                            data = rng.randbytes(512 if kind == "append" else PAGE)
                            name = str(i).encode()
                            start = time.monotonic_ns()
                            target = create(send, name) if kind == "create" else file
                            write(send, target, 0 if kind == "create" else pos, data)
                            sync(send, target)
                            if kind == "create":
                                send(18, target[0], pack("QIIQ", target[1], os.O_RDWR, 0, 0))
                            stop = time.monotonic_ns()
                            windows.append((start, stop))
                            samples.append((stop - start) / 1000)
                            if kind == "create":
                                created[name] = data
                            else:
                                expected[pos:pos+len(data)] = data
                        if args.hold:
                            pump.start()
                    pump.join()
                require(not json.loads(trace.splitlines()[-1])["log_retries"], "funded burst retried")
                if output:
                    wait_rows(output, trace, windows, kind, trial)
                with mount("--read-only") as send:
                    compare(send, opened(send), expected)
                    for name, data in created.items():
                        compare(send, opened(send, name), data)
        print(f"{kind} {len(samples)} {median(samples):.1f} {sorted(samples)[int(.99*len(samples))]:.1f} "
              f"{max(samples):.1f} {len(barriers)}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--delayed", action="store_true")
    parser.add_argument("--wait-trace", type=Path, help="write per-request waits for --delayed to CSV")
    parser.add_argument("--hold", action="store_true", help="hold the first barrier through all 40 replies")
    parser.add_argument("--buffered", action="store_true")
    parser.add_argument("--mounted", action="store_true", help="use a real mount for --buffered or --case first/remap/dirty/slices/packed")
    parser.add_argument("--bench", action="store_true")
    parser.add_argument("--case", choices=("packed", "remap", "first", "dirty", "slices", "stream", "latency", "namespace", "background_commit", "groups", "overlap", "backlog", "crashes", "credits", "segment", "pressure", "layouts"))
    parser.add_argument("--seed", type=int, default=4701)
    parser.add_argument("--cuts", type=int, default=6)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--stream-mib", type=int, choices=(32, 64), default=32)
    parser.add_argument("--packet", type=int, choices=(65536, 131072, 1048576), default=65536)
    parser.add_argument("--count", type=int, default=100)
    args = parser.parse_args()
    args.bindir = args.bindir.resolve()
    if args.mounted and args.case == "remap" and args.bench:
        parser.error("remap timing requires the packet transport")
    if args.mounted and not args.buffered and args.case not in ("first", "remap", "dirty", "slices", "packed"):
        parser.error("--mounted requires --buffered or --case first/remap/dirty/slices/packed")
    if args.buffered:
        drain = "" if args.mounted else " drain_cpu_us"
        print(f"trial legs depth bytes ops wall_us cpu_us sync_cpu_us{drain} retries background batches pages copies")
        for trial in range(args.rounds):
            for legs in (2, 0):
                for depth, sequential in ((1, False), (32, False), (1, True)):
                    buffered(args.bindir, legs, depth, sequential, trial, args.mounted)
    elif args.wait_trace:
        with args.wait_trace.open("w", newline="") as output:
            delayed(csv.writer(output, lineterminator="\n"))
    elif args.delayed or args.hold:
        delayed()
    elif args.case == "slices":
        slices()
    elif args.case == "dirty":
        dirty()
    elif args.case == "first":
        first()
    elif args.case == "remap":
        remap()
    elif args.bench:
        print("trial legs workload median_us p99_us foreground_ms through_exit_ms batches", flush=True)
        for trial in range(args.rounds):
            for legs in ((1, 0) if trial % 2 else (0, 1)):
                measure(legs, trial)
    elif args.case == "latency":
        latency()
    else:
        for test in (stream, namespace, background_commit, groups, overlap, backlog, crashes, credits, packed, segment, pressure, layouts):
            if not args.case or args.case == test.__name__:
                if test in (packed, segment):
                    for block in (512, 4096):
                        test(block)
                else:
                    test()
