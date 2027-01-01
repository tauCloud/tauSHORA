#!/usr/bin/env python3
"""QD16 logged RAID10 streams at different native write pointers on disposable file members."""
import argparse
from collections import Counter
from contextlib import contextmanager
from importlib import import_module
import json
import os
from pathlib import Path
from struct import pack, unpack_from
import subprocess
import tempfile
from time import monotonic_ns
from unittest.mock import patch

from shorafs import mounted, require

stream = import_module("shorafs-log-stream")
driver = import_module("shorafs-log-dispatch")
entries = import_module("shorafs-log-overlay").entries
MIB = 1 << 20
OPTIONS = ("--workers", "32", "--kernel-cache", "--no-open", "--path-stats")
DIRECT = os.O_RDWR | os.O_DIRECT


def prelude(send, point):
    def create(name):
        if send:
            return driver.create(send, name.encode())
        return os.open(point / name, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o600)

    def close(handle):
        if send:
            send(18, handle[0], pack("QIIQ", handle[1], os.O_RDWR, 0, 0))
            send(2, handle[0], pack("Q", 1))
        else:
            os.close(handle)

    def write(handle, offset, data):
        if send:
            driver.write(send, handle, offset, data)
        else:
            require(os.pwrite(handle, data, offset) == len(data), "short write")

    def sync(handle):
        if send:
            driver.sync(send, handle)
        else:
            os.fsync(handle)

    def check(handle, offset, data):
        actual = driver.read(send, handle, offset, len(data)) if send else os.pread(handle, len(data), offset)
        require(data == actual, "wrong prelude data")

    hot = create("hot")
    tail = create("tail")
    block = stream.pattern(42, MIB)
    write(hot, 0, block)
    for i in range(256):
        write(hot, (i * 31 % 64) * 4096, stream.pattern(i, 4096))
        sync(hot)
        write(tail, i * 512, stream.pattern(i, 512))
        sync(tail)
    close(tail)
    for size in (4096, 16384, 65536):
        data = block[:size]
        files = {f"f{size}-{i}": create(f"f{size}-{i}") for i in range(1000)}
        for handle in files.values():
            write(handle, 0, data)
        require(set(files) <= set(entries(send) if send else os.listdir(point)), "missing small files")
        for name, handle in files.items():
            check(handle, 0, data)
            close(handle)
            if send:
                send(10, 1, name.encode() + b"\0")
            else:
                (point / name).unlink()
    for i in range(16):
        folder = f"dir{i}"
        if send:
            ino = unpack_from("Q", send(9, 1, pack("II", 0o700, 0) + folder.encode() + b"\0"))[0]
        else:
            (point / folder).mkdir()
        for j in range(64):
            handle = create("src")
            write(handle, 0, block[:512 + (i + j) * 313])
            close(handle)
            name = f"{j}.cpp"
            if send:
                send(12, 1, pack("Q", ino) + b"src\0" + name.encode() + b"\0")
            else:
                (point / "src").rename(point / folder / name)
    for i in range(32):
        write(hot, (i + 1) * MIB, block)
        check(hot, (i + 1) * MIB, block)
    sync(hot)
    close(hot)


def packets(send, handle, count, writing):
    pending = {}
    samples = []

    def receive():
        reply = send.receive()
        _, code, seq = unpack_from("IiQ", reply)
        i, start = pending.pop(seq)
        samples.append((monotonic_ns() - start, seq, start))
        require(not code, (i, code))
        if writing:
            require(unpack_from("I", reply, 16)[0] == MIB, "short write")
        else:
            require(reply[16:] == stream.pattern(i, MIB), f"bad data at {i} MiB")

    begin = monotonic_ns()
    for i in range(count):
        data = pack("QQIIQII", handle[1], i * MIB, MIB, 0, 0, DIRECT, 0)
        if writing:
            data += stream.pattern(i, MIB)
        start = monotonic_ns()
        seq = send(16 if writing else 15, handle[0], data, wait=False)
        pending[seq] = i, start
        if len(pending) == 16:
            receive()
    while pending:
        receive()
    if writing:
        driver.sync(send, handle)
    end = monotonic_ns()
    print("write" if writing else "read", round(count * 1e9 / (end - begin), 1), "MiB/s p50/p99/max ms",
          stream.percentiles([row[0] for row in samples]), flush=True)
    return begin, end, max(samples)


def report(trace, members, count, windows):
    # The file label, metadata and pointer records precede the zoned area.
    base = members[0].stat().st_size - (max(8, (3*count + 511)//512 + 4) + 4) * 256 * MIB
    slots = [m.stat().st_ino for m in members]
    for kind, (begin, end, (duration, seq, start)) in zip((b"W", b"R"), windows):
        data = [Counter() for _ in slots]
        for line in trace.splitlines():
            if line.startswith(b"transfer "):
                _, ns, ino, op, offset, size = line.split()
                if op == kind and begin <= int(ns) < end and int(ino) in slots and int(offset) >= base:
                    data[slots.index(int(ino))][int(size)//1024] += 1
        require(all(data), "missing member transfer trace")
        print(kind.decode(), [(d.total(), dict(d)) for d in data])
        if kind == b"W":
            events = [(ns, tid, packet, event) for ns, tid, packet, event in driver.wait_events(trace)
                      if start <= ns <= start + duration]
            waits = [(round((ns-start)/1e6, 2), event) for ns, _, packet, event in events
                     if packet == seq or (not packet and event in ("turn", "done"))]
            barriers = {}
            longest = (0, "")
            for ns, tid, _, event in events:
                if event in ("member", "log", "commit"):
                    barriers[tid] = ns, event
                if event == "flushed" and tid in barriers:
                    issued, device = barriers.pop(tid)
                    longest = max(longest, (round((ns-issued)/1e6, 2), device))
            print("slowest write", seq, waits, "longest complete flush ms", longest)
    stats = [json.loads(line) for line in trace.splitlines() if line.startswith(b"{")][-1]
    print({k: v for k, v in stats.items() if k in ("stripe_member_reads", "scan_refills", "overlapping_refills",
                                                  "log_pages", "log_batches", "log_dirty_bytes")}, flush=True)


def exercise(binary, root, count, prefix, kernel, installed):
    members, logs = stream.prepare(binary, root, count, True)
    point = root / "mnt"
    point.mkdir()
    print("prelude" if prefix is None else f"prefix {prefix} KiB", flush=True)
    if prefix:
        reads = import_module("shorafs-reads")
        reads.seed_files(binary, members, point, not kernel, [("prefix", [(0, bytes(prefix*1024))])],
                         [*logs, "--drain-log"])
    trace = bytearray()

    @contextmanager
    def session(drain=False):
        options = (*logs, *OPTIONS, "--drain-log") if drain else (*logs, *OPTIONS)
        if kernel:
            with mounted(binary / "shorafs", members, point, *options, shutdown_timeout=300):
                yield None
            return
        env = {"SHORAFS_TRACE_LEG": logs[-1], "SHORAFS_TRACE_TRANSFERS": "1"}
        with patch.dict(os.environ, env), driver.dispatch(binary / "shorafs_dispatch", members,
                                                         *options, trace=trace) as send:
            driver.initialize(send, driver.transport["NO_OPEN"] | driver.transport["NO_OPENDIR"] | (1 << 22))
            yield send

    def fio(*args):
        job = ["fio", "--name=stream", "--ioengine=libaio", "--direct=1", f"--size={count}m",
               f"--filename={point / 'stream'}", "--fallocate=none"]
        subprocess.run([*job, *args], check=True, cwd=root)

    def scan(send, handle):
        if kernel:
            fio("--rw=read", "--iodepth=16", "--bs=1m", "--verify=crc32c", "--verify_only=1")
            if installed:
                fio("--rw=randread", "--iodepth=32", "--bs=4k", "--time_based=1", "--runtime=30")
            return
        if not handle:
            handle = unpack_from("Q", send(1, 1, b"stream\0"))[0], 0
        return packets(send, handle, count, False)

    if installed and prefix is None:
        with session(drain=True) as send:
            prelude(send, point)
        trace.clear()
    with session(drain=installed) as send:
        if not installed and prefix is None:
            prelude(send, point)
        handle = None
        if kernel:
            fio("--rw=write", "--iodepth=16", "--bs=1m", "--verify=crc32c", "--end_fsync=1", "--do_verify=0")
        else:
            handle = driver.create(send, b"stream", DIRECT)
            dirty = driver.log_stats(send, handle)[0]
            print("dirty bytes before write", dirty, flush=True)
            require(not installed or not dirty, "prelude did not drain")
            writes = packets(send, handle, count, True)
        if not installed:
            reads = scan(send, handle)
    if installed:
        with session() as send:
            reads = scan(send, None)
    if not kernel:
        report(trace, members, count, (writes, reads))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--mounted", action="store_true")
    parser.add_argument("--installed", action="store_true", help="drain and reopen between phases, add mounted random reads")
    parser.add_argument("--mib", type=int, default=1024)
    parser.add_argument("--prefix", type=int, nargs="+", help="prefix lengths in KiB, -1 for small files")
    args = parser.parse_args()
    require(64 <= args.mib <= 32768, "expected 64..32768 MiB")
    for offset in args.prefix or (0, 4, 60, 64, 68, -1):
        require(offset == -1 or (0 <= offset < 1024 and offset % 4 == 0), "invalid prefix")
        with tempfile.TemporaryDirectory(prefix="log-offsets-") as tmp:
            exercise(args.bindir.resolve(), Path(tmp).resolve(), args.mib, None if offset == -1 else offset,
                     args.mounted, args.installed)
