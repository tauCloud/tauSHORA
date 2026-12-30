#!/usr/bin/env python3
"""Cold small writes on disposable file members. Kill the daemon just after sync."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import suppress
from importlib import import_module
import json
from mmap import mmap
import os
from pathlib import Path
import stat
from struct import pack, unpack_from
import subprocess
import tempfile
from threading import Barrier
import time

from shorafs import mounted, require

fixture = import_module("shorafs-sync")
protocol = import_module("shorafs-kernel-cache")
PAGE = 4096
UNIT = 65536


def packets(binary, members, name, data, offset, create, datasync, options):
    with protocol.dispatch(binary, members, *options, crash=True) as send:
        protocol.initialize(send)
        flags = os.O_RDWR
        key = name.encode() + b"\0"
        if create:
            entry = send(35, 1, pack("IIII", flags, stat.S_IFREG | 0o600, 0, 0) + key)
            ino = unpack_from("Q", entry)[0]
            fh = unpack_from("Q", entry, 128)[0]
        else:
            ino = unpack_from("Q", send(1, 1, key))[0]
            fh = unpack_from("Q", send(14, ino, pack("II", flags, 0)))[0]
        for pos in range(0, len(data), UNIT):
            part = data[pos:pos + UNIT]
            request = pack("QQIIQII", fh, offset + pos, len(part), 0, 0, flags, 0)
            require(unpack_from("I", send(16, ino, request + part))[0] == len(part), "short WRITE")
        send(20, ino, pack("QII", fh, datasync, 0))


def write_aligned(file, data):
    # Direct writes from an unaligned buffer lose one page per request.
    # Their extents then straddle member shards and cost twice the reads.
    with mmap(-1, len(data)) as buffer:
        buffer[:] = data
        require(file.write(buffer) == len(data), "short seed")


def stages(root):
    return ["--stripe-stage", root / "stripe", "1048576", "--stage", root / "file", "1048576"]


def check_pages(binary, members, point, dispatch, expected, options):
    # One page per cold shard, then a page-at-a-time scan of the same file.
    offsets = range(0, len(expected), PAGE)
    scattered = [(i * 13 % 32) * UNIT + i % 16 * PAGE for i in range(32)]
    options = [*options, "--path-stats"]
    trace = bytearray()

    def verify(read, at):
        require(read(at) == expected[at:at + PAGE], f"incorrect page at {at}")

    if dispatch:
        with protocol.dispatch(binary / "shorafs_dispatch", members, *options, trace=trace) as send:
            protocol.initialize(send)
            ino = unpack_from("Q", send(1, 1, b"base\0"))[0]
            fh = unpack_from("Q", send(14, ino, bytes(8)))[0]

            def read(at, wait=True):
                return send(15, ino, pack("QQIIQII", fh, at, PAGE, 0, 0, 0, 0), wait=wait)

            pending = {read(at, wait=False): at for at in scattered}
            while pending:
                reply = send.receive()
                _, error, seq = unpack_from("IiQ", reply)
                at = pending.pop(seq)
                require(not error and reply[16:] == expected[at:at + PAGE], f"wrong queued read at {at}")
            for at in offsets:
                verify(read, at)
    else:
        with (
            (point.parent / "stats").open("wb") as log,
            mounted(binary / "shorafs", members, point, *options, stats=log),
            (point / "base").open("rb", buffering=0) as f,
        ):
            def read(at):
                return os.pread(f.fileno(), PAGE, at)

            ready = Barrier(32, timeout=60)

            def queued(at):
                ready.wait()
                verify(read, at)

            with ThreadPoolExecutor(32) as pool:
                list(pool.map(queued, scattered))
            for at in offsets:
                verify(read, at)
        trace = (point.parent / "stats").read_bytes()
    stats, = [json.loads(line) for line in trace.splitlines() if line.startswith(b"{")]
    total = stats["stripe_member_reads"]
    hits = stats["stripe_cache_hits"]
    # Arrival order can train read-ahead and combine several cold shards.
    require(0 < total <= 32 and hits >= 480, f"failed shard reuse, member reads {total}, hits {hits}")
    print("PASS raid10 32 queued pages and 2 MiB scan, member reads", total, "hits", hits, flush=True)


def read_case(binary, version, dispatch, staged):
    with tempfile.TemporaryDirectory(prefix="shorafs-reads-") as work:
        root = Path(work)
        members = fixture.prepare(binary, root, "raid10", version)
        point = root / "mnt"
        point.mkdir()
        data = b"".join(pack("I", i) * (PAGE // 4) for i in range(32 * UNIT // PAGE))
        if dispatch:
            packets(binary / "shorafs_dispatch", members, "base", data, 0, True, False, ())
        else:
            with mounted(binary / "shorafs", members, point), (point / "base").open("xb", buffering=0) as f:
                write_aligned(f, data)
                os.fsync(f.fileno())
        check_pages(binary, members, point, dispatch, data, stages(root) if staged else [])


def exercise(binary, layout, version, op, seal, dispatch, staged):
    stripe = fixture.DATA_MEMBERS[layout] * UNIT
    end = stripe - (PAGE if seal else 0)
    size = end - (PAGE - 512 if op == "append" else 0)
    original = bytes(i // PAGE + 1 for i in range(size))
    data = b"\xe3" * (512 if op == "append" else PAGE)
    # Same interior pages as the seeded simulator.
    index = (23 if seal else 34) if layout == "raid5" else (4 if seal else 8)
    offset = size if op == "append" else index * PAGE if op == "overwrite" else 0
    name = "new" if op == "create" else "base"
    expected = {"base": original}
    if name == "base":
        expected[name] = original[:offset] + data + original[offset + len(data):]
    else:
        expected[name] = data

    with tempfile.TemporaryDirectory(prefix="shorafs-barriers-") as work:
        root = Path(work)
        point = root / "mnt"
        point.mkdir()
        members = fixture.prepare(binary, root, layout, version)
        fs = binary / "shorafs"

        def persist(file, content, pos, create, datasync, options=()):
            if dispatch:
                packets(binary / "shorafs_dispatch", members, file, content, pos, create, datasync, options)
                return
            with mounted(fs, members, point, *options) as daemon:
                start = time.monotonic_ns()
                handle = (point / file).open("xb" if create else "r+b", buffering=0)
                try:
                    fd = handle.fileno()
                    if not create:
                        start = time.monotonic_ns()
                    require(os.pwrite(fd, content, pos) == len(content), "short write")
                    written = time.monotonic_ns()
                    (os.fdatasync if datasync else os.fsync)(fd)
                    done = time.monotonic_ns()
                    daemon.kill()
                    require(daemon.wait(timeout=10) == -9, "writer did not exit")
                finally:
                    # The kernel sends FLUSH on close to the dead daemon.
                    with suppress(OSError):
                        handle.close()
                return f"write_ms={(written-start)/1e6:.3f} sync_ms={(done-written)/1e6:.3f}"

        persist("base", original, 0, True, False)
        options = stages(root) if staged else []
        timing = persist(name, data, offset, op == "create", op != "create", options)
        if staged:
            (root / "stripe").unlink()
            (root / "file").unlink()
        subprocess.run([fs, "check", "files", *members], check=True, stdout=subprocess.DEVNULL, timeout=90)
        if dispatch:
            with protocol.dispatch(binary / "shorafs_dispatch", members, "--read-only") as send:
                protocol.initialize(send)
                for file, value in expected.items():
                    ino = unpack_from("Q", send(1, 1, file.encode() + b"\0"))[0]
                    fh = unpack_from("Q", send(14, ino, bytes(8)))[0]
                    request = pack("QQIIQII", fh, 0, len(value) + 1, 0, 0, 0, 0)
                    require(send(15, ino, request) == value, f"wrong recovered {file}")
        else:
            with mounted(fs, members, point, "--read-only"):
                for file, value in expected.items():
                    require((point / file).read_bytes() == value, f"wrong recovered {file}")
        print("PASS", version, layout, op, "seal" if seal else "tail", timing or "dispatch", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--format", type=int, choices=(3, 4), required=True)
    parser.add_argument("--dispatch", action="store_true", help="send libfuse packets over pipes")
    parser.add_argument("--staged", action="store_true", help="RAID10 with both disposable Format 3 stages")
    args = parser.parse_args()
    if args.staged and args.format != 3:
        parser.error("--staged requires --format 3")
    read_case(args.directory.resolve(), args.format, args.dispatch, args.staged)
    for raid in (("raid10",) if args.staged else ("raid10", "raid5", "raid6")):
        for operation in ("overwrite", "append", "create"):
            for boundary in (False, True):
                exercise(args.directory.resolve(), raid, args.format, operation, boundary, args.dispatch, args.staged)
