"""S1-20 file jobs. The supervisor provisions and verifies the private mount."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import time

import acceptance as a
from media import counters, require, save
from raw import errors


def fingerprint(path):
    """Sample the first 4 KiB of each GiB, and the last 4 KiB of the payload."""
    digest = hashlib.sha256()
    with path.open("rb", buffering=0) as stream:
        require(os.fstat(stream.fileno()).st_size == a.SIZE, "unexpected payload size")
        for offset in (*range(0, a.SIZE, 1 << 30), a.SIZE - 4096):
            block = os.pread(stream.fileno(), 4096, offset)
            require(len(block) == 4096 and any(block), "short or unwritten sample")
            digest.update(block)
    return digest.hexdigest()


def check_queue(layout, stack, attrs):
    width = a.LAYOUTS[layout][0]
    reserve = 22 if stack == "xfs" else 0
    require(stack in ("xfs", "btrfs"), "expected a native filesystem")
    expected = dict(zoned="host-managed", nr_zones="130", logical_block_size="4096",
                    chunk_sectors=str((1 << (width - 1).bit_length()) * a.ZONE_MIB * a.MIB // 512),
                    max_open_zones=str(125 - reserve), max_active_zones=str(128 - reserve),
                    write_cache="write back", fua="1")
    require(all(attrs.get(k) == v for k, v in expected.items()), f"unexpected native queue: {attrs}")


def measure_pair(root, members, layout, stack, rep, mount, log, snapshot):
    """Use only on a fresh, exclusively held test filesystem. Never reuse a file."""
    require(stack in a.STACKS and stack != "raw" and layout in a.LAYOUTS and rep in a.ROUNDS,
            "invalid filesystem case")
    require(len(set(members)) == len(members) == 4, "expected four distinct members")
    require(mount.is_mount() and not mount.is_symlink() and mount.resolve() == mount,
            "expected a dedicated absolute mount")
    target = mount / "payload"
    require(all(c.isalnum() or c in "/._-" for c in str(target)), "unsafe fio filename")
    with target.open("xb", buffering=0) as stream:
        stream.truncate(a.SIZE)
        ident = os.fstat(stream.fileno())
        require(ident.st_blocks == 0, "expected a fresh sparse file")
    for op in ("write", "read"):
        name = f"{layout}-{stack}-{rep}-{op}"
        opts, targets = a.job(layout, stack, op)
        job = a.template(name, opts, targets)
        with (root / f"{name}.fio.in").open("x") as template:
            template.write(job)
        output = root / "results" / f"{name}.json"
        require(not os.path.lexists(output), "refusing to overwrite a result")
        command = ["fio", "--eta=never", "--output-format=json", f"--output={output}"]
        if op == "read":
            command.append("--readonly")
        snapshot(name, "before")
        require(mount.is_mount() and os.path.samestat(ident, target.lstat()), "lost test file")
        log("START", name)
        err = errors(members)
        before = counters(members)
        start = time.monotonic_ns()
        proc = subprocess.run([*command, "-"], input=job.replace("@FILE@", str(target)),
                              text=True, timeout=7200)
        elapsed = time.monotonic_ns() - start
        after = counters(members)
        end_err = errors(members)
        delta = [[y - x for x, y in zip(b, e, strict=True)] for b, e in zip(before, after, strict=True)]
        save(root / f"{name}.stats.json", dict(elapsed_ns=elapsed, diskstats_delta=delta,
                                               errors_before=err, errors_after=end_err))
        proc.check_returncode()
        require(end_err == err, "member error or timeout counter changed")
        rate, p99 = a.sample(json.loads(output.read_text()), name, layout, stack, op)
        snapshot(name, "after")
        log("PASS", name, round(rate, 3), "MiB/s", round(p99, 3), "ms p99")
    return fingerprint(target)
