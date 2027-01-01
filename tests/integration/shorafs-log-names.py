#!/usr/bin/env python3
"""Small logged workloads through libfuse. Use --mounted --profile io for kernel request counts."""
import argparse
from collections import Counter
from contextlib import contextmanager
import json
import os
from pathlib import Path
from runpy import run_path
import stat
from struct import pack, unpack_from
import sys
from time import monotonic_ns
from unittest.mock import patch

from shorafs import require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
transport = driver["transport"]
write, read, sync = (driver[key] for key in ("write", "read", "sync"))
PAGE = 4096
DATA = b"d" * PAGE
OPS = {2: "forget", 3: "getattr", 9: "mkdir", 10: "unlink", 11: "rmdir", 12: "rename",
       15: "read", 16: "write", 18: "release", 20: "fsync", 27: "opendir", 28: "readdir",
       29: "releasedir", 30: "fsyncdir", 35: "create", 44: "readdirplus"}


class Bench:
    def __init__(self, send, cache_hit, warm_attrs):
        self.send = send
        self.cache_hit = cache_hit
        self.warm_attrs = warm_attrs
        self.cached = set()
        self.cpu = driver["daemon_clock"](send.pid)
        self.packets = ["", "init"]  # volume already sent request 1
        self.jobs = {}

    def __call__(self, op, *args, **kwargs):
        self.packets.append(OPS[op])
        return self.send(op, *args, **kwargs)

    @contextmanager
    def time(self, name, count):
        first = len(self.packets)
        cpu = self.cpu()
        start = monotonic_ns()
        yield
        stop = monotonic_ns()
        self.jobs[name] = (count, first, len(self.packets), start, stop, self.cpu() - cpu)

    def report(self, trace):
        samples = {int(seq): int(ns) for key, seq, ns in
                   (line.split() for line in trace.splitlines() if line.startswith(b"cpu "))}
        events = driver["wait_events"](trace)
        for name, (n, first, last, start, stop, cpu) in self.jobs.items():
            totals, measured, waits, io = Counter(), Counter(), Counter(), Counter()
            packets = Counter(self.packets[first:last])
            # A retiring worker may never ask for another packet. Only
            # average complete intervals and report their sample counts.
            for seq in range(first, last):
                if seq in samples:
                    totals[self.packets[seq]] += samples[seq]
                    measured[self.packets[seq]] += 1
            previous = {}
            for ns, tid, seq, event in events:
                if first <= seq < last or (not seq and start <= ns < stop):
                    io[event] += 1
                    if not seq or event in ("drive_read", "log_read"):
                        continue
                    if event in ("locked", "ready", "retry", "flushed"):
                        label, since = previous.pop((tid, seq))
                        waits[label if event != "retry" else "retry"] += ns - since
                        if event == "locked":
                            previous[tid, seq] = "priority", ns
                    else:
                        previous[tid, seq] = event, ns
            row = dict(job=name, n=n, requests=packets, cpu_us=cpu / n / 1000,
                       cpu_us_per_request=cpu / (last - first) / 1000, ops_s=n * 1e9 / (stop - start))
            if samples:
                row["packet_samples"] = measured
                row["packet_cpu_us"] = {k: v / measured[k] / 1000 for k, v in totals.items()}
            if events:
                row.update(waits_us={k: v / n / 1000 for k, v in waits.items()},
                           commits=io["commit"], heads=io["log"], reads=io["drive_read"],
                           retries=io["retry"], turns=io["turn"])
            print(json.dumps(row), flush=True)


def create(send, parent, name):
    buf = send(35, parent, pack("IIII", os.O_RDWR, stat.S_IFREG | 0o600, 0, 0) + name)
    return unpack_from("Q", buf)[0], unpack_from("Q", buf, 128)[0]


def opened(send, ino):
    return unpack_from("Q", send(27, ino, pack("II", os.O_DIRECTORY, 0)))[0]


def close_dir(send, ino, fh):
    send(29, ino, pack("QIIQ", fh, os.O_DIRECTORY, 0, 0))


def listing(send, ino, files, warm=False):
    fh, flags = unpack_from("QI", send(27, ino, pack("II", os.O_DIRECTORY, 0)))
    # S6 also fstats the parent in the intervening file read loop.
    if not warm or not send.warm_attrs:
        send(3, ino, bytes(16))
    if warm and send.cache_hit:
        # Simulate only a complete, resident listing. The first fstat
        # after an uncached readdir can still have to refresh atime.
        require(ino in send.cached and flags & 10 == 10, "no reusable directory cache")
        close_dir(send, ino, fh)
        return
    if flags & 8:
        send.cached.add(ino)
    data = send(44, ino, pack("QQIIQII", fh, 0, 32768, 0, 0, 0, 0))
    pos = 0
    for cookie, name in enumerate([b".\0", b"..\0", *files], 1):
        child, size = unpack_from("Q40xQ", data, pos)
        _, offset, length = unpack_from("QQI", data, pos + 128)
        require(name[:-1] == data[pos+152:pos+152+length] and offset == cookie, "bad dirent")
        if cookie > 2:
            require(child == files[name][0] and size == PAGE, "bad plus attributes")
        else:
            require(not child, "dot entry acquired a lookup")
        pos += (152 + length + 7) & ~7
    require(pos == len(data), "extra entries")
    require(not send(28, ino, pack("QQIIQII", fh, cookie, 32768, 0, 0, 0, 0)), "missing EOF")
    close_dir(send, ino, fh)


def small(send, count, tree):
    dirs = {}
    for i in range(count):
        folder = f"module-{i}\0".encode() if tree else f"dir-{i}\0".encode()
        ino = unpack_from("Q", send(9, 1, pack("II", 0o700, 0) + folder))[0]
        fh = opened(send, ino)
        files = {}
        for j in range(8):
            name = f"unit-{j}.cpp\0".encode() if tree else f"file-{j}\0".encode()
            data = DATA
            if tree:
                text = "".join(f"int item{k} = {i+j+k};\n" for k in range(8 << (j % 6)))
                data = f"namespace m{i}_{j} {{\n{text}}}\n".encode()
            handle = create(send, ino, name)
            files[name] = handle[0], 0
            write(send, handle, 0, data)
            sync(send, handle)
            send(18, handle[0], pack("QIIQ", handle[1], os.O_RDWR, 0, 0))
        send(30, ino, pack("QII", fh, 0, 0))
        if tree:
            close_dir(send, ino, fh)
            send(30, 1, bytes(16))
        dirs[folder] = ino, fh, files

    if not tree:
        for ino, _, files in dirs.values():
            listing(send, ino, files)
            for handle in files.values():
                require(read(send, handle, 0, PAGE) == DATA, "cold read")
        with send.time("list-4k-assumed-hit" if send.cache_hit else "list-4k-warm", count):
            for ino, _, files in dirs.values():
                listing(send, ino, files, warm=True)
        # Force a daemon hit. Linux can satisfy a page hit without any READ.
        with send.time("read-4k-warm", count * 8):
            for _, _, files in dirs.values():
                for handle in files.values():
                    require(read(send, handle, 0, PAGE) == DATA, "warm read")
    else:
        for _, _, files in dirs.values():
            for handle in files.values():
                require(read(send, handle, 0, PAGE), "empty source")
    with send.time("delete" if tree else "unlink-4k", count if tree else count * 8):
        for folder, (ino, fh, files) in dirs.items():
            if tree:
                fh = opened(send, ino)
            for name, handle in files.items():
                send(10, ino, name)
                # A kernel cache hit acquires no READDIRPLUS references.
                send(2, handle[0], pack("Q", 1 if tree else 3 - send.cache_hit))
            send(30, ino, pack("QII", fh, 0, 0))
            if tree:
                close_dir(send, ino, fh)
                send(11, 1, folder)
                send(30, 1, bytes(16))
    if not tree:
        for folder, (ino, fh, _) in dirs.items():
            close_dir(send, ino, fh)
            send(11, 1, folder)


def mixed(send, count):
    with send.time("mixed-small", count):
        for i in range(count):
            handle = create(send, 1, b"tmp\0")
            write(send, handle, 0, DATA)
            write(send, handle, 0, b"x")
            send(12, 1, pack("Q", 1) + b"tmp\0final\0")
            require(read(send, handle, 0, PAGE) == b"x" + DATA[1:], "overwrite")
            send(18, handle[0], pack("QIIQ", handle[1], os.O_RDWR, 0, 0))
            send(10, 1, b"final\0")
            send(2, handle[0], pack("Q", 1))
            if (i + 1) % 8 == 0:
                send(30, 1, bytes(16))

    # Repeatable interleaving of the two s6files writers, with shorter streams.
    block = DATA * 256
    side = create(send, 1, b"side\0")
    stream = create(send, 1, b"large\0")
    write(send, side, 0, block)
    sync(send, side)
    with send.time("mixed-write", count):
        for i in range(count):
            write(send, stream, i * len(block), block)
            write(send, side, (i * 137 % 256) * PAGE, DATA)
            if (i + 1) % 8 == 0:
                sync(send, side)
        sync(send, stream)


OPTIONS = ("--kernel-cache", "--no-open", "--workers", "32")


def run(binary, count, profile, cache_hit, warm_attrs):
    with driver["volume"](binary, 1, 128 << 20, large=True) as (mount, member, _):
        env = {"SHORAFS_DISPATCH_COST": "1"} if profile else {}
        if profile == "io":
            env["SHORAFS_TRACE_LEG"] = str(member.with_name("write-log-0"))
        trace = bytearray()
        with patch.dict(os.environ, env), mount(*OPTIONS, trace=trace) as request:
            send = Bench(request, cache_hit, warm_attrs)
            small(send, count, False)
            small(send, count, True)
            mixed(send, count)
        send.report(trace)


def mounted_jobs(point, cpu, log, debug):
    """Run the actual S6 loops. Keep debug counts separate from untraced timings."""
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "benchmarks" / "hc620"))
    import s6files as s6

    class Results:
        def capture(self, fn):
            def timed(*args):
                offset = log.stat().st_size
                start = cpu()
                result = fn(*args)
                self.cost = cpu() - start
                if debug:
                    with log.open("rb") as stream:
                        stream.seek(offset)
                        self.requests = transport["opcodes"](stream.read())
                return result
            return timed

        def __setitem__(self, name, value):
            elapsed, samples = value
            n = len(samples)
            row = dict(job=name, n=n, cpu_us=self.cost / n / 1000, ops_s=n * 1e9 / elapsed)
            if debug:
                row["requests"] = self.requests
            print(json.dumps(row), flush=True)

    results = Results()
    with s6.scratch(point, s6.FULL, "names") as root, \
            patch.object(s6, "serial", results.capture(s6.serial)), \
            patch.object(s6, "parallel", results.capture(s6.parallel)):
        s6.small(root, s6.FULL, 4, results)
        s6.mixed(root, s6.FULL, results)
        s6.tree(root, s6.FULL, results)

        def cycle(i):
            with s6.opened(root, "tmp", s6.NEW) as fd:
                require(os.write(fd, DATA) == PAGE and os.pwrite(fd, b"x", 0) == 1, "short write")
                os.rename("tmp", "final", src_dir_fd=root, dst_dir_fd=root)
                require(os.pread(fd, PAGE, 0) == b"x" + DATA[1:], "overwrite")
            os.unlink("final", dir_fd=root)
            if (i + 1) % 8 == 0:
                os.fsync(root)

        results["mixed-small"] = s6.serial(s6.FULL.directories, cycle)


def mounted(binary, debug):
    opts = ["--fuse-debug"] if debug else []
    with driver["volume"](binary, 1, 4 << 30, large=True, dirty=True) as (mount, member, _):
        point, log = member.with_name("mnt"), member.with_name("requests")
        with log.open("wb") as out, mount(*OPTIONS, *opts, kernel=True, stats=out) as daemon:
            mounted_jobs(point, driver["daemon_clock"](daemon.pid), log, debug)

            # Rewind a completed handle after another process changes
            # the last child. A fresh handle must see the replacement.
            folder = point / "view"
            folder.mkdir()
            path = folder / "old"
            path.write_bytes(DATA)
            with transport["opened"](folder, os.O_DIRECTORY) as view, \
                    transport["opened"](path, os.O_RDONLY) as held:
                require(os.listdir(view) == ["old"] and path.stat().st_size == PAGE, "initial snapshot")
                transport["mutate"](path.write_bytes, b"new")
                require(path.stat().st_size == 3 and os.fstat(held).st_size == 3, "stale size")
                transport["mutate"](path.unlink)
                (folder / "new").write_bytes(DATA)
                require(os.listdir(view) == ["new"] and not path.exists(), "stale rewind")
                require(os.listdir(folder) == ["new"] and os.fstat(held).st_nlink == 0, "stale name")
                require(os.read(held, PAGE) == b"new", "lost orphan")
                os.fsync(view)
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "daemon exit")
        with mount("--read-only", kernel=True):
            require(os.listdir(folder) == ["new"] and (folder / "new").read_bytes() == DATA, "sync prefix")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--count", type=int, choices=(8, 16, 32, 64, 128), default=64)
    parser.add_argument("--profile", choices=("cpu", "io"),
                        help="CPU by opcode, or waits and device calls (FUSE debug counts when mounted)")
    parser.add_argument("--mounted", action="store_true")
    parser.add_argument("--cache-hit", action="store_true", help="simulate a warm directory cache hit in dispatch")
    parser.add_argument("--warm-attrs", action="store_true", help="simulate a cached directory fstat in dispatch")
    args = parser.parse_args()
    if args.mounted:
        if args.profile == "cpu" or args.cache_hit or args.warm_attrs:
            parser.error("per-packet CPU and simulated hits require dispatch")
        mounted(args.bindir.resolve(), args.profile == "io")
    else:
        run(args.bindir.resolve(), args.count, args.profile, args.cache_hit, args.warm_attrs)
