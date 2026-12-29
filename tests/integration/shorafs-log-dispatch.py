#!/usr/bin/env python3
"""Logged FUSE replay, pressure and per-operation wall time on disposable file members."""
import argparse
from contextlib import contextmanager
import errno
import json
import os
from pathlib import Path
from random import Random
from runpy import run_path
import socket
import stat
from statistics import median
from struct import pack, unpack_from
import subprocess
import tempfile
import time

from shorafs import bind_log, require

transport = run_path(str(Path(__file__).with_name("shorafs-kernel-cache.py")))
dispatch, initialize = transport["dispatch"], transport["initialize"]
PAGE = 4096


@contextmanager
def volume(binary, legs=2, size=4 << 20, layout=None):
    with tempfile.TemporaryDirectory(prefix="shorafs-log-") as tmp:
        members = [Path(tmp) / name for name in "abcd"]
        cli = binary / "shora"

        def call(*args):
            subprocess.run(list(map(str, args)), check=True, stdout=subprocess.DEVNULL, timeout=90)

        # The multi-layout check uses the same geometry as shorafs.py.
        geometry = (4, 8, 16) if layout else (1, 16, 32, 4096)
        for path in members:
            call(cli, "native-member-create", path, *geometry)
        call(cli, "native-array-create", layout or "raid10", "test", 5 if layout else 8, "--format", 9, *members)
        call(cli, "native-volume-create", "files", 3 if layout else 6, *members)
        arena = [] if layout else ["--metadata-pages", 256]
        call(binary / "shorafs", "mkfs", "files", "--format", 3, *arena, *members)
        logs = bind_log(cli, members, 3, bool(legs), size=size, legs=legs)

        @contextmanager
        def mount(*opts, **kwargs):
            with dispatch(binary / "shorafs_dispatch", members, *logs, *opts, **kwargs) as send:
                initialize(send)
                yield send

        def detach():
            call(cli, "fs", "log-detach", "files", *logs[1::2], *members)
            logs.clear()
            call(binary / "shorafs", "check", "files", *members)

        yield mount, members[0], detach


def create(send, name=b"file", flags=os.O_RDWR):
    entry = send(35, 1, pack("IIII", flags, stat.S_IFREG | 0o600, 0, 0) + name + b"\0")
    return unpack_from("Q", entry)[0], unpack_from("Q", entry, 128)[0]


def opened(send, name=b"file", flags=os.O_RDONLY):
    ino = unpack_from("Q", send(1, 1, name + b"\0"))[0]
    return ino, unpack_from("Q", send(14, ino, pack("II", flags, 0)))[0]


def write(send, handle, offset, data, **kwargs):
    ino, fh = handle
    reply = send(16, ino, pack("QQIIQII", fh, offset, len(data), 0, 0, os.O_RDWR, 0) + data, **kwargs)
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


def log_stats(send, file, collect=False):
    # Restricted FUSE_IOCTL, fs_control v2. Check the live view as
    # well as the independent shutdown report used by pressure().
    size = 232
    cmd = (3 << 30) | (size << 16) | (ord("S") << 8) | 0xb4
    control = pack("IIQQ", 2, 5 if collect else 0, 0, 2**64 - 1).ljust(size, b"\0")
    reply = send(39, file[0], pack("QIIQII", file[1], 0, cmd, 0, size, size) + control)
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
            write(send, file, 0, bytes(PAGE))
            require(parent.recv(1) == b"B", "missing background commit")
            send(20, file[0], pack("QII", file[1], 0, 0), wait=False)
            time.sleep(.3)
            require(not send.reply_ready(), "fsync replied before the log barrier")
    print("PASS fsync during a background commit", flush=True)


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
                    # The worker holds the session inside fsync on a
                    # native member. This must return without unblocking it.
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


def pressure():
    with volume(args.bindir, 1, 131072) as (mount, member, detach):
        trace = bytearray()
        expected = bytearray()
        with mount(trace=trace) as send:
            file = create(send)
            blocks = unpack_from("Q", send(17, 1))[0]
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
            require(i == blocks * 5 // 6, ("premature ENOSPC", i, blocks))
            require(unpack_from("Q", send(17, 1), 16)[0] == 0, "statfs after full disk")
            sync(send, file)
            compare(send, file, expected)
        stats = json.loads(trace.splitlines()[-1])
        # Scheduling may let the worker win every race against the next
        # admission. In either case the input spans many complete laps.
        require(stats["log_batches"] and (stats["log_retries"] or stats["log_background_batches"]), stats)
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


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--bench", action="store_true")
    parser.add_argument("--case", choices=("namespace", "background_commit", "crashes", "pressure", "layouts"))
    parser.add_argument("--seed", type=int, default=4701)
    parser.add_argument("--cuts", type=int, default=6)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--count", type=int, default=100)
    args = parser.parse_args()
    args.bindir = args.bindir.resolve()
    if args.bench:
        print("trial legs workload median_us p99_us foreground_ms through_exit_ms batches", flush=True)
        for trial in range(args.rounds):
            for legs in ((1, 0) if trial % 2 else (0, 1)):
                measure(legs, trial)
    else:
        for test in (namespace, background_commit, crashes, pressure, layouts):
            if not args.case or args.case == test.__name__:
                test()
