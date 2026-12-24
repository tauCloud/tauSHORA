#!/usr/bin/env python3
"""Sustained overwrite replay on the verified disposable 19 GiB test file."""
import os
from pathlib import Path
import random
import runpy

work = runpy.run_path(str(Path(__file__).with_name("shorafs-capacity.py")))
MIB, HOT, CLOCK = work["MIB"], work["HOT"], work["CLOCK"]
require, payload = work["require"], work["payload"]
DURATION_NS = 1200 * 10**9
BURST_INTERVAL = 4  # groups of four passes


def burst(group):
    # Keep all updates within the prior 384 MiB hot region. Revisit half
    # of it to issue the same 576 MiB as the earlier low-fill burst.
    rng = random.Random(work["SEED"] + group)
    groups = rng.sample(range(384), 384) + rng.sample(range(384), 192)
    return [g * 16 + i for g in groups for i in rng.sample(range(16), 16)]


def layout(group, final):
    if group and not final and group % BURST_INTERVAL == 0:
        blocks = burst(group)
        yield "burst64", 65536, blocks, len(blocks), 0
    for phase in work["plan"](True):
        if phase[0] != "fill":
            yield phase


def replay(path, stats, record):
    def space():
        s = stats(path)
        require(s["live"] == 19 * 1024 * MIB and s["volume"] == 20 * 1024 * MIB, "expected 95% live space")
        return s

    require(path.stat().st_size == 19 * 1024 * MIB, "unexpected payload size")
    record("START", space())
    elapsed = 0
    group = 0
    with path.open("r+b", buffering=0) as f:
        fd = f.fileno()
        while True:
            # Use fresh data per group. Finish with the original four
            # passes to restore the exact pre-test payload for verification.
            final = elapsed >= DURATION_NS
            seq = 19 * 1024 * 8 if final else (group + 1) << 32
            for name, size, offsets, batch, turn in layout(group, final):
                calls, syncs = [], []
                start = CLOCK()
                for i, block in enumerate(offsets, 1):
                    seq += 1
                    data = payload(seq, size)
                    t = CLOCK()
                    n = os.pwrite(fd, data, block * size)
                    calls.append(CLOCK() - t)
                    require(n == size, "short write")
                    if i % batch == 0:
                        t = CLOCK()
                        os.fsync(fd)
                        syncs.append(CLOCK() - t)
                duration = CLOCK() - start
                elapsed += duration
                require(os.pread(fd, size, block * size) == data, "last write mismatch")
                record("PHASE", dict(group=group, final=final, name=name, size=size, turn=turn,
                                     calls=calls, syncs=syncs, elapsed=duration, space=space()))
            if final:
                return group + 1
            group += 1
