#!/usr/bin/env python3
"""Reproducible shoraFS staging and 95% live-space workloads on an existing mount."""
import hashlib
import os
import random
import time

MIB = 1 << 20
PAGE = 4096
CLOCK = time.monotonic_ns
SEED = 51017
CAPACITIES = (64, 512, 4096)
ROUNDS = 4
HOT = 384 * MIB
STREAM = 128 * 1024


def require(ok, message):
    if not ok:
        raise ValueError(message)


def plan(high):
    rng = random.Random(SEED)
    if high:
        yield "fill", STREAM, range(19 * 1024 * 8), 1024, 0
        for turn in range(ROUNDS):
            yield "stream", STREAM, range(HOT // STREAM), 512, turn
            yield "hot4", PAGE, [rng.randrange(128) for _ in range(2048)], 256, turn
            yield "hot64", 65536, rng.sample(range(32, 160), 128), 128, turn
    else:
        yield "sequential", STREAM, range(640 * 8), 512, 0
        yield "hot4", PAGE, [rng.randrange(128) for _ in range(2048)], 256, 0
        # One pass in randomized 1 MiB groups, random order inside each group.
        burst = [group * 16 + i for group in rng.sample(range(64, 640), 576)
                 for i in rng.sample(range(16), 16)]
        yield "burst64", 65536, burst, len(burst), 0
        yield "hot64", 65536, [32 + rng.randrange(256) for _ in range(512)], 64, 0


def payload(sequence, size):
    return sequence.to_bytes(8, "little") * (size // 8)


def expected(high):
    # Retain only changed pages. The untouched 18+ GiB can be regenerated.
    pages = {}
    serial = 0
    for name, size, offsets, _, _ in plan(high):
        if name in ("fill", "sequential"):
            length = len(offsets) * size
            serial = len(offsets)
            continue
        for block in offsets:
            serial += 1
            start = block * size // PAGE
            for i in range(size // PAGE):
                pages[start + i] = serial
    return length, pages


def verify(path, high):
    length, pages = expected(high)
    require(path.stat().st_size == length, "file length")
    h = hashlib.sha256()
    with path.open("rb", buffering=0) as f:
        for offset in range(0, length, MIB):
            data = f.read(MIB)
            require(len(data) == MIB, "short verification read")
            if not high or offset < HOT:
                want = b"".join(payload(pages.get(i, i * PAGE // STREAM + 1), PAGE)
                                for i in range(offset // PAGE, (offset + MIB) // PAGE))
            else:
                want = b"".join(payload(i + 1, STREAM) for i in range(offset // STREAM, (offset + MIB) // STREAM))
            require(data == want, f"data mismatch at MiB {offset // MIB}")
            h.update(data)
    return h.hexdigest()


def replay(path, high, stats, log=print, *, resume_hot=False):
    rows = []
    seq = 0
    # Reuse only a previously verified 19 GiB test payload. The first
    # stream pass replaces the complete hot region with the same sequence.
    if resume_hot:
        require(high and path.stat().st_size == 19 * 1024 * MIB, "invalid reuse target")
        space = stats(path)
        require(space["live"] == path.stat().st_size and space["volume"] == 20 * 1024 * MIB, "invalid reuse volume")
    with path.open("r+b" if resume_hot else "xb+", buffering=0) as f:
        fd = f.fileno()
        for name, size, offsets, batch, turn in plan(high):
            if resume_hot and name == "fill":
                seq += len(offsets)
                continue
            calls, syncs = [], []
            start = CLOCK()
            for i, block in enumerate(offsets, 1):
                seq += 1
                data = payload(seq, size)
                then = CLOCK()
                n = os.pwrite(fd, data, block * size)
                calls.append(CLOCK() - then)
                require(n == size, "short write")
                if i % batch == 0:
                    then = CLOCK()
                    os.fsync(fd)
                    syncs.append(CLOCK() - then)
                if name == "fill" and i % 8192 == 0:
                    log("GiB", i // 8192, round((CLOCK() - start) / 1e9, 1))
            elapsed = CLOCK() - start
            space = stats(path)
            if high:
                require(space["live"] == 19 * 1024 * MIB and space["volume"] == 20 * 1024 * MIB,
                        "expected 95% live space")
            rows.append(dict(name=name, turn=turn, size=size, calls=calls, syncs=syncs, elapsed=elapsed, space=space))
            log(name, turn, "MiB/s", round(size * len(calls) * 1e9 / elapsed / MIB, 2),
                "write/sync max ms", round(max(calls) / 1e6, 2), round(max(syncs) / 1e6, 2),
                "GC", space["resets"], space["relocated"])
    return rows
