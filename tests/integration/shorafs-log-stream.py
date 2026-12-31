#!/usr/bin/env python3
"""QD16 streams and concurrent O_DSYNC on disposable RAID10 file members."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from itertools import count
import mmap
import os
from pathlib import Path
import subprocess
import tempfile
from threading import Barrier, Event
from time import monotonic_ns

from shorafs import bind_log, mounted, require

MIB = 1 << 20
DEPTH = 16


def percentiles(samples):
    samples.sort()
    return " ".join(f"{samples[(len(samples)*p-1)//100]/1e6:.3f}" for p in (50, 99, 100))


def pattern(index, width):
    return (index + 1).to_bytes(4, "little") * (width // 4)


def stream(point, name, size):
    mixed = name == "mixed"
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
    start = Barrier(DEPTH + 1)
    stop = Event()
    offsets = count()
    with ExitStack() as stack:
        fd = os.open(point / name, flags | (0 if name == "buffered" else os.O_DIRECT), 0o600)
        stack.callback(os.close, fd)
        if mixed:
            side = os.open(point / "sync", flags | os.O_DSYNC, 0o600)
            stack.callback(os.close, side)

        def writer():
            samples = []
            with mmap.mmap(-1, MIB) as data:
                start.wait(timeout=30)
                while (i := next(offsets)) < size:
                    data[:] = pattern(i, MIB)
                    begin = monotonic_ns()
                    require(os.pwrite(fd, data, i*MIB) == MIB, "short stream write")
                    samples.append(monotonic_ns() - begin)
            return samples

        def synchronous():
            samples = []
            while not stop.is_set():
                page = pattern(len(samples), 4096)
                begin = monotonic_ns()
                require(os.pwrite(side, page, 0) == len(page), "short O_DSYNC")
                samples.append(monotonic_ns() - begin)
            return samples

        with ThreadPoolExecutor(max_workers=DEPTH+1) as pool:
            jobs = [pool.submit(writer) for _ in range(DEPTH)]
            begin = monotonic_ns()
            start.wait(timeout=30)
            if mixed:
                sync = pool.submit(synchronous)
            try:
                writes = [latency for job in jobs for latency in job.result()]
            finally:
                stop.set()
            os.fdatasync(fd)
            seconds = (monotonic_ns() - begin) / 1e9
            require(len(writes) == size, "missing stream writes")
            print(f"{name} {size/seconds:.2f} MiB/s through sync, write p50/p99/max ms {percentiles(writes)}")
            if mixed:
                waits = sync.result()
                require(waits, "no concurrent sync")
                print(f"O_DSYNC n={len(waits)} p50/p99/max ms {percentiles(waits)}")
                return len(waits)


def verify(point, name, size):
    with (point / name).open("rb") as src:
        for i in range(size):
            require(src.read(MIB) == pattern(i, MIB), ("wrong stream data", name, i))
        require(not src.read(1), "long stream")


def prepare(bindir, root, size, logged):
    cli, fs = bindir / "shora", bindir / "shorafs"
    members = [root / name for name in "abcd"]
    zones = max(8, (3*size + 511)//512 + 4)

    def run(*args):
        subprocess.run(list(map(str, args)), check=True, stdout=subprocess.DEVNULL, timeout=180)

    for disk in members:
        run(cli, "native-member-create", disk, 256, zones + 4, 512, 4096)
    run(cli, "native-array-create", "raid10", "test", zones, "--format", 9, "--stripe-unit-kib", 64, *members)
    run(cli, "native-volume-create", "files", zones, *members)
    run(fs, "mkfs", "files", "--format", 3, "--metadata-pages", 8192, *members)
    return members, bind_log(cli, members, 3, logged, size=4 << 30, legs=1)


def exercise(bindir, root, size, logged):
    fs = bindir / "shorafs"
    point = root / "mnt"
    point.mkdir()
    members, logs = prepare(bindir, root, size, logged)
    options = logs or ["--pipeline-writes", "--stage", root / "stage", str(64*MIB),
                       "--append-window-mib", "8", "--defer-band-close"]
    print("log" if logged else "stage", flush=True)
    with mounted(fs, members, point, *options, "--kernel-cache", "--workers", "32",
                 "--parallel-reads", shutdown_timeout=300):
        for name in ("direct", "buffered", "mixed"):
            syncs = stream(point, name, size)
    with mounted(fs, members, point, *logs, "--read-only", shutdown_timeout=180):
        for name in ("direct", "buffered", "mixed"):
            verify(point, name, size)
        require((point / "sync").read_bytes() == pattern(syncs - 1, 4096), "lost O_DSYNC")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--mib", type=int, default=512)
    args = parser.parse_args()
    require(64 <= args.mib <= 32768, "expected 64..32768 MiB")
    for logged in (False, True):
        with tempfile.TemporaryDirectory(prefix="shorafs-stream-") as tmp:
            exercise(args.bindir.resolve(), Path(tmp), args.mib, logged)
    print("PASS QD16 write, sync and remount")
