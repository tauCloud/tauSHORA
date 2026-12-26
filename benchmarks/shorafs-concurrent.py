#!/usr/bin/env python3
"""Concurrent pwrite/fsync replay for a preverified, disposable 95%-live payload."""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
from pathlib import Path
import random
import runpy
import threading

soak = runpy.run_path(str(Path(__file__).with_name("shorafs-soak.py")))
work = soak["work"]
CLOCK, MIB, PAGE = work["CLOCK"], work["MIB"], work["PAGE"]
payload, require = work["payload"], work["require"]
WIDTH = 1024 * MIB
HOT = 32 * MIB
LANES = (4, 8)
# name, bytes per call, total calls per phase, calls per writer between syncs (0 = once at end)
PLAN = (("hot4", PAGE, 4096, 256), ("random64", 65536, 1024, 128), ("burst64", 65536, 4096, 0))


def requests(group, index, lane):
    lanes = LANES[group % len(LANES)]
    name, size, total, _ = PLAN[index]
    count = total // lanes
    # Distinct values across rounds, phases, clients and calls. Each client owns
    # disjoint addresses within a phase, so the final data is schedule-independent.
    base = (1 << 63) | (group << 32) | (index << 24) | (lane << 16)
    rng = random.Random(work["SEED"] + base)
    width = (HOT if name == "hot4" else WIDTH) // lanes
    if name == "burst64":
        offsets = [g * MIB + i * size for g in rng.sample(range(width // MIB), count // 16)
                   for i in rng.sample(range(16), 16)]
    else:
        offsets = [rng.randrange(width // size) * size for _ in range(count)]
    return [(lane * width + offset, base + i) for i, offset in enumerate(offsets)]


def apply(pages, jobs, size):
    for lane in jobs:
        for offset, value in lane:
            for page in range(offset // PAGE, (offset + size) // PAGE):
                pages[page] = value


def phase(pool, fd, jobs, size, batch):
    barrier = threading.Barrier(len(jobs), timeout=60)

    def run(lane):
        writes, syncs, starts = [], [], []
        barrier.wait()
        start = CLOCK()
        for i, (offset, value) in enumerate(lane, 1):
            data = payload(value, size)
            t = CLOCK()
            n = os.pwrite(fd, data, offset)
            writes.append(CLOCK() - t)
            starts.append(t)
            require(n == size, "short concurrent write")
            if i % batch == 0:
                t = CLOCK()
                os.fsync(fd)
                syncs.append(CLOCK() - t)
                starts.append(t)
        return dict(start=start, end=CLOCK(), calls=writes, syncs=syncs,
                    tid=threading.get_native_id(), starts=starts)

    clients = list(pool.map(run, jobs))
    for lane in jobs:
        offset, value = lane[-1]
        require(os.pread(fd, size, offset) == payload(value, size), "last write mismatch")
    elapsed = max(c["end"] for c in clients) - min(c["start"] for c in clients)
    return clients, elapsed


def replay(path, stats, record):
    def space():
        s = stats(path)
        require(s["live"] == 19 * WIDTH and s["volume"] == 20 * WIDTH, "expected 95% live space")
        return s

    require(path.stat().st_size == 19 * WIDTH, "unexpected payload size")
    record("WSTART", space())
    elapsed = group = 0
    _, pages = work["expected"](True)
    with path.open("r+b", buffering=0) as f, ThreadPoolExecutor(max_workers=max(LANES)) as pool:
        while elapsed < soak["DURATION_NS"]:
            for lanes in LANES:
                for index, (name, size, total, batch) in enumerate(PLAN):
                    jobs = [requests(group, index, i) for i in range(lanes)]
                    clients, duration = phase(pool, f.fileno(), jobs, size, batch or total // lanes)
                    elapsed += duration
                    apply(pages, jobs, size)
                    record("WIDE", dict(group=group, name=name, size=size, clients=clients,
                                        elapsed=duration, space=space()))
                group += 1
    return group, pages


def blocks(pages):
    for start in range(0, WIDTH // PAGE, MIB // PAGE):
        yield b"".join(payload(pages.get(i, i * PAGE // work["STREAM"] + 1), PAGE)
                       for i in range(start, start + MIB // PAGE))


def check_restore(path, pages):
    """On HDD reopen, compare every touched byte before restoring the original first GiB."""
    require(path.stat().st_size == 19 * WIDTH, "unexpected restore target size")
    digest = hashlib.sha256()
    with path.open("r+b", buffering=0) as f:
        for i, want in enumerate(blocks(pages)):
            data = f.read(MIB)
            require(data == want, f"concurrent data mismatch at MiB {i}")
            digest.update(data)
        _, original = work["expected"](True)
        f.seek(0)
        for i, data in enumerate(blocks(original), 1):
            step = work["STREAM"]
            for j in range(0, MIB, step):
                require(f.write(data[j:j + step]) == step, "short restore write")
            if i % 64 == 0:
                os.fsync(f.fileno())
        os.fsync(f.fileno())
    return digest.hexdigest()
