#!/usr/bin/env python3
"""Single-client T1 comparison on a fresh, already mounted shoraFS volume.

Only creates a new file. Use the same seed and settings on each mount.
The caller does all array, filesystem, tier preparation and remounts.
"""
import argparse
from functools import lru_cache
import hashlib
import json
import os
from pathlib import Path
import random
import time

PAGE = 4096
MIB = 1 << 20
SIZE = 64 * MIB
SEED = 51017
CLOCK = time.monotonic_ns


def require(condition, message):
    if not condition:
        raise ValueError(message)


def plan():
    rng = random.Random(SEED)
    # Fixed positions and contents for all cache modes. The hot read set is
    # larger than the 16-page RAM cache. Pair first touches to train admission.
    read_set = rng.sample(range(SIZE // PAGE), 128)
    yield "sequential", 128 * 1024, range(512), 512
    yield "warm", PAGE, [page for page in read_set for _ in range(2)], 0
    yield "read4", PAGE, read_set * 4, 0
    yield "write4", PAGE, [rng.randrange(128) for _ in range(2048)], 256
    yield "write64", 65536, [32 + rng.randrange(256) for _ in range(512)], 64


def pattern(index, size):
    return (index + 1).to_bytes(4, "little") * (size // 4)


def replay(path, log=print):
    expected = bytearray(SIZE)
    result = {}
    with path.open("xb+", buffering=0) as handle:
        fd = handle.fileno()
        for name, size, offsets, batch in plan():
            samples, syncs = [], []
            start = CLOCK()
            for i, block in enumerate(offsets):
                offset = block * size
                if batch:
                    data = pattern(i, size)
                    t = CLOCK()
                    n = os.pwrite(fd, data, offset)
                    samples.append(CLOCK() - t)
                    require(n == size, "short write")
                    expected[offset:offset + size] = data
                    if (i + 1) % batch == 0:
                        t = CLOCK()
                        os.fsync(fd)
                        syncs.append(CLOCK() - t)
                else:
                    t = CLOCK()
                    data = os.pread(fd, size, offset)
                    samples.append(CLOCK() - t)
                    require(data == expected[offset:offset + size], "read mismatch")
            elapsed = CLOCK() - start
            result[name] = dict(elapsed=elapsed, samples=samples, syncs=syncs)
            log(name, len(samples), "calls", round(elapsed / 1e9, 3), "s")
    with path.open("rb", buffering=0) as handle:
        require(handle.read() == expected, "full read mismatch")
    return dict(results=result, sha256=hashlib.sha256(expected).hexdigest())


@lru_cache(maxsize=1)
def expected_digest():
    data = bytearray(SIZE)
    for _, size, offsets, batch in plan():
        if batch:
            for i, block in enumerate(offsets):
                data[block * size:(block + 1) * size] = pattern(i, size)
    return hashlib.sha256(data).hexdigest()


def check(result):
    require(result["sha256"] == expected_digest(), "unexpected file digest")
    for name, _, offsets, batch in plan():
        p = result["results"][name]
        require(len(p["samples"]) == len(offsets), "sample count")
        require(len(p["syncs"]) == (len(offsets) // batch if batch else 0), "sync count")
        values = p["samples"] + p["syncs"]
        require(min(values) > 0 and sum(values) <= p["elapsed"], "bad clock data")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--verify", action="store_true", help="only verify an existing trace and remounted file")
    args = parser.parse_args()
    if args.verify:
        result = json.loads(args.trace.read_text())
        require(hashlib.sha256(args.file.read_bytes()).hexdigest() == result["sha256"], "remount mismatch")
    else:
        with args.trace.open("x") as output:
            result = replay(args.file)
            json.dump(result, output)
    check(result)


if __name__ == "__main__":
    main()
