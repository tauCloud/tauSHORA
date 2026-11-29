"""QD1 workload for an already mounted, dedicated ext4 test directory.

Use seed on a fresh directory, measure once, then verify after reopening the
origin. Direct reads bypass the page cache. The sync test uses buffered writes.
"""
import argparse
import hashlib
import json
import math
import mmap
import os
from pathlib import Path
import random
import time

PAGE = 4096
BATCH = 128 * 1024
MIB = 1024 * 1024
STREAM = 64 * MIB
FILES = {"hot": MIB, "sync": 128 * PAGE, "stream": STREAM}


def emit(event, **row):
    print(json.dumps({"event": event, **row}, sort_keys=True), flush=True)


def pattern(label, i, size):
    unit = hashlib.sha256(f"{label}/{i}".encode()).digest()
    return unit * (size // len(unit))


def seed(root):
    for name, size in FILES.items():
        with (root / name).open("xb") as f:
            for i in range(size // BATCH):
                f.write(pattern(name, i, BATCH))
            f.flush()
            os.fsync(f.fileno())
    fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def latency(label, ns):
    ordered = sorted(ns)
    at = lambda q: ordered[math.ceil(q * len(ns)) - 1] / 1e6
    emit(label, n=len(ns), p50_ms=at(.5), p95_ms=at(.95), p99_ms=at(.99), max_ms=at(1))


def measure(root, status=lambda phase: None):
    rng = random.Random(87131)
    offsets = [rng.randrange(MIB // PAGE) * PAGE for _ in range(256)]
    fd = os.open(root / "hot", os.O_RDONLY | os.O_DIRECT)
    try:
        with mmap.mmap(-1, PAGE) as buf:
            for warm in (True, False):
                samples = []
                start = time.monotonic_ns()
                for off in offsets:
                    t = time.monotonic_ns()
                    count = os.preadv(fd, [buf], off)
                    samples.append(time.monotonic_ns() - t)
                    if count != PAGE or buf[:] != pattern("hot", off // BATCH, PAGE):
                        raise IOError("direct read oracle mismatch")
                if not warm:
                    latency("hot_read_4k", samples)
                    emit("hot_read_rate", iops=len(samples)*1e9/(time.monotonic_ns()-start))
    finally:
        os.close(fd)
    status("after_hot_read")

    fd = os.open(root / "sync", os.O_RDWR)
    try:
        sync_times, total_times = [], []
        for i in range(128):
            off = ((i * 37) % 128) * PAGE
            payload = pattern("sync-new", i, PAGE)
            start = time.monotonic_ns()
            if os.pwrite(fd, payload, off) != PAGE:
                raise IOError("short buffered write")
            t = time.monotonic_ns()
            os.fsync(fd)
            end = time.monotonic_ns()
            sync_times.append(end-t)
            total_times.append(end-start)
        latency("fsync_4k", sync_times)
        latency("write_plus_fsync_4k", total_times)
    finally:
        os.close(fd)
    status("after_fsync")

    fd = os.open(root / "stream", os.O_RDWR | os.O_DIRECT)
    samples, windows = [], []
    try:
        with mmap.mmap(-1, BATCH) as buf:
            start = time.monotonic()
            for window in range(8):
                tick = time.monotonic()
                for j in range(64):
                    i = window * 64 + j
                    buf[:] = pattern("stream-new", i, BATCH)
                    t = time.monotonic_ns()
                    if os.pwrite(fd, buf, i * BATCH) != BATCH:
                        raise IOError("short direct write")
                    samples.append(time.monotonic_ns()-t)
                # All foreground windows have the same explicit durability barrier.
                os.fsync(fd)
                windows.append(time.monotonic()-tick)
                emit("stream_window", window=window+1, mib=8, seconds=windows[-1])
            elapsed = time.monotonic()-start
        latency("direct_write_128k", samples)
        emit("stream", mib=64, mib_s=64/elapsed, last32_mib_s=32/sum(windows[-4:]), seconds=elapsed)
    finally:
        os.close(fd)
    status("after_stream")
    return start


def verify(root):
    for name, size in FILES.items():
        with (root / name).open("rb") as f:
            digest = hashlib.sha256()
            if name == "sync":
                for slot in range(128):
                    expected = pattern("sync-new", (slot * pow(37, -1, 128)) % 128, PAGE)
                    actual = f.read(PAGE)
                    if actual != expected:
                        raise IOError(f"sync data mismatch at {slot}")
                    digest.update(actual)
            else:
                label = "hot" if name == "hot" else "stream-new"
                for i in range(size // BATCH):
                    actual = f.read(BATCH)
                    if actual != pattern(label, i, BATCH):
                        raise IOError(f"{name} data mismatch at {i}")
                    digest.update(actual)
            if f.read(1):
                raise IOError(f"unexpected bytes after {name}")
            emit("verified", file=name, sha256=digest.hexdigest())


def steady_write(root):
    """Three passes over a 320 MiB file, with a durability barrier every 8 MiB."""
    fd = os.open(root / "steady", os.O_CREAT | os.O_EXCL | os.O_DIRECT | os.O_RDWR, 0o600)
    try:
        os.posix_fallocate(fd, 0, 320 * MIB)
        os.fsync(fd)
        with mmap.mmap(-1, BATCH) as buf:
            for epoch in range(3):
                begin = time.monotonic()
                for window in range(40):
                    tick = time.monotonic()
                    for j in range(64):
                        index = window * 64 + j
                        buf[:] = pattern(f"steady-{epoch}", index, BATCH)
                        if os.pwrite(fd, buf, index * BATCH) != BATCH:
                            raise IOError("short steady-state write")
                    os.fsync(fd)
                    emit("steady_window", epoch=epoch+1, window=window+1,
                         mib=8, seconds=time.monotonic()-tick)
                emit("steady_pass", epoch=epoch+1, mib=320, seconds=time.monotonic()-begin)
    finally:
        os.close(fd)


def steady_verify(root):
    digest = hashlib.sha256()
    with (root / "steady").open("rb") as f:
        for index in range(320 * MIB // BATCH):
            data = f.read(BATCH)
            if data != pattern("steady-2", index, BATCH):
                raise IOError(f"steady-state data mismatch at offset {index * BATCH}")
            digest.update(data)
        if f.read(1):
            raise IOError("unexpected bytes after steady-state workload")
    emit("steady_verified", size=320 * MIB, sha256=digest.hexdigest())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("phase", choices=["seed", "measure", "verify", "steady-write", "steady-verify"])
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    phases = {"seed": seed, "measure": measure, "verify": verify,
              "steady-write": steady_write, "steady-verify": steady_verify}
    phases[args.phase](args.directory)
