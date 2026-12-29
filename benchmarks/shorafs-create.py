#!/usr/bin/env python3
"""Single-client file operations on fresh v9 file members, libfuse pipes or a local directory."""

import argparse
import ctypes
import errno
from importlib import import_module
import json
import os
from pathlib import Path
import stat
from struct import pack, unpack_from
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tests/integration"))
protocol = import_module("shorafs-kernel-cache")
require = protocol.require
prepare = import_module("shorafs-create").prepare_large
PAGE = b"x" * 4096
CREATE = os.O_WRONLY | os.O_CREAT | os.O_EXCL


class Packets:
    def __init__(self, send):
        self.send = send
        protocol.initialize(send)

    def mkdir(self, name):
        return unpack_from("Q", self.send(9, 1, pack("II", 0o700, 0) + name))[0]

    def create(self, parent, name, data, sync):
        self.send(1, parent, name, errno.ENOENT)
        entry = self.send(35, parent, pack("IIII", CREATE, stat.S_IFREG | 0o600, 0, 0) + name)
        ino = unpack_from("Q", entry)[0]
        fh = unpack_from("Q", entry, 128)[0]
        if data:
            written = self.send(16, ino, pack("QQIIQII", fh, 0, len(data), 0, 0, os.O_WRONLY, 0) + data)
            require(unpack_from("I", written)[0] == len(data), "short WRITE")
        if sync:
            self.send(20, ino, pack("QII", fh, 0, 0))
        self.send(18, ino, pack("QIIQ", fh, os.O_WRONLY, 0, 0))
        return ino

    def lookup(self, parent, name):
        entry = self.send(1, parent, name)
        require(unpack_from("Q", entry, 48)[0] == len(PAGE), "wrong size")
        return unpack_from("Q", entry)[0]

    def read(self, parent, name):
        ino = self.lookup(parent, name)
        fh = unpack_from("Q", self.send(14, ino, bytes(8)))[0]
        require(self.send(15, ino, pack("QQIIQII", fh, 0, len(PAGE), 0, 0, 0, 0)) == PAGE, "wrong data")
        self.send(18, ino, pack("QIIQ", fh, 0, 0, 0))

    def rename(self, parent, name):
        self.send(12, parent, pack("Q", parent) + name + b"r" + name)

    def unlink(self, parent, name):
        self.send(10, parent, name)

    def barrier(self):
        self.send(30, 1, bytes(16))


class Paths:
    def __init__(self, point):
        self.point = os.fsencode(point)

    def mkdir(self, name):
        path = self.point + b"/" + name[:-1]
        os.mkdir(path)
        return path

    def create(self, parent, name, data, sync):
        fd = os.open(parent + b"/" + name[:-1], CREATE, 0o600)
        try:
            if data:
                require(os.write(fd, data) == len(data), "short write")
            if sync:
                os.fsync(fd)
        finally:
            os.close(fd)

    def lookup(self, parent, name):
        require(os.stat(parent + b"/" + name[:-1]).st_size == len(PAGE), "wrong size")

    def read(self, parent, name):
        fd = os.open(parent + b"/" + name[:-1], os.O_RDONLY)
        try:
            require(os.read(fd, len(PAGE)) == PAGE, "wrong data")
        finally:
            os.close(fd)

    def rename(self, parent, name):
        os.rename(parent + b"/" + name[:-1], parent + b"/r" + name[:-1])

    def unlink(self, parent, name):
        os.unlink(parent + b"/" + name[:-1])

    def barrier(self):
        fd = os.open(self.point, os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)


def switches(pid):
    counts = [0, 0]
    for task in Path(f"/proc/{pid}/task").iterdir():
        try:
            for line in (task / "status").read_text().splitlines():
                if "ctxt_switches:" in line:
                    counts[line.startswith("non")] += int(line.split()[1])
        except (FileNotFoundError, ProcessLookupError):
            pass
    return counts


def exercise(args, fs, pid, case):
    clock = ctypes.c_int()
    require(ctypes.CDLL(None).clock_getcpuclockid(pid, ctypes.byref(clock)) == 0, "process clock")
    count = case["files"]
    folders = [fs.mkdir(f"d{i}\0".encode()) for i in range(case["dirs"])]
    names = [(folders[i % len(folders)], f"f{i}\0".encode()) for i in range(count)]
    fs.barrier()

    def measure(op, fn, items=names):
        voluntary, forced = switches(pid)
        cpu = time.clock_gettime_ns(clock.value)
        start = time.perf_counter_ns()
        for parent, name in items:
            fn(parent, name)
        elapsed = time.perf_counter_ns() - start
        cpu = time.clock_gettime_ns(clock.value) - cpu
        end, preempt = switches(pid)
        n = len(items)
        print(json.dumps(dict(case, op=op, n=n, us=elapsed / n / 1000, cpu_us=cpu / n / 1000,
                              voluntary=end-voluntary, involuntary=preempt-forced)), flush=True)
        fs.barrier()

    if not args.profile:
        measure("create", lambda p, n: fs.create(p, n, b"", False))
        for parent, name in names:
            fs.unlink(parent, name)
        fs.barrier()
    measure("write", lambda p, n: fs.create(p, n, PAGE, False))
    if args.profile:
        if isinstance(fs, Packets):
            # Separate control packets, outside the timed workload.
            ino = fs.create(folders[0], b"probe\0", b"", False)
            protocol.probes(fs.send, ino, 0)
            fs.send(3, ino, bytes(16))
            fs.send(4, ino, pack("I64xI16x", 1, stat.S_IFREG | 0o600))
        return
    measure("stat", fs.lookup)
    measure("read", fs.read)
    measure("rename", fs.rename)
    measure("unlink", fs.unlink, [(p, b"r" + n) for p, n in names])
    limit = args.sync_files if args.sync_files is not None else count
    if limit:
        measure("fsync", lambda p, n: fs.create(p, n, PAGE, True), names[:limit])


def run(args, version, count, dirs):
    case = dict(mode=args.mode, format=version, files=count, dirs=dirs)
    with tempfile.TemporaryDirectory(dir=args.scratch, prefix="small-") as tmp:
        root = Path(tmp).resolve()
        if args.mode == "local":
            exercise(args, Paths(root), os.getpid(), case)
            return
        members = prepare(args.binary, root, version)
        options = ["--path-stats"] if args.profile else []
        if args.debug:
            options.append("--fuse-debug")
        trace = bytearray()
        if args.mode == "dispatch":
            with protocol.dispatch(args.binary / "shorafs_dispatch", members, *options, trace=trace) as send:
                exercise(args, Packets(send), send.pid, case)
        else:
            point = root / "mount"
            point.mkdir()
            with tempfile.TemporaryFile() as log:
                with protocol.mounted(args.binary / "shorafs", members, point, *options, stats=log) as proc:
                    exercise(args, Paths(point), proc.pid, case)
                log.seek(0)
                trace.extend(log.read())
        if args.profile or args.debug:
            packets = [line.decode() for line in trace.splitlines() if line.startswith(b"packet ")]
            print(json.dumps(dict(case, opcodes=protocol.opcodes(trace), packets=packets,
                                  stats=json.loads(trace.splitlines()[-1]))))
        subprocess.run([args.binary / "shorafs", "check", "files", *members], check=True, stdout=subprocess.DEVNULL)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("mode", choices=["dispatch", "mount", "local"])
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--files", type=int, choices=[1000, 20000], nargs="+", default=[1000, 20000])
    parser.add_argument("--dirs", type=int, choices=[1, 64], nargs="+", default=[1, 64])
    parser.add_argument("--format", type=int, choices=[3, 4], nargs="+", default=[3, 4])
    parser.add_argument("--sync-files", type=int, help="limit the per-file fsync phase on slow media")
    parser.add_argument("--profile", action="store_true", help="only create+write with --path-stats")
    parser.add_argument("--debug", action="store_true", help="also count packets from --fuse-debug")
    args = parser.parse_args()
    if args.profile and args.mode == "dispatch":
        os.environ["SHORAFS_DISPATCH_PROFILE"] = "1"
    if args.sync_files is not None and args.sync_files < 0:
        parser.error("negative sync count")
    for version in ([None] if args.mode == "local" else args.format):
        for count in args.files:
            for dirs in args.dirs:
                run(args, version, count, dirs)
