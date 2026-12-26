#!/usr/bin/env python3
"""Matched FUSE read, append and recent-write probes on disposable QEMU tmpfs images only."""

import argparse
from functools import lru_cache
import hashlib
import json
import mmap
import os
from pathlib import Path
import shutil
import tempfile

import s6archive as archive
import s6dispatch as dispatch
import s6guest as guest
from s6guest import CLOCK, MIB, STACKS, require, run
import s6matrix as matrix

T1 = "shorafs-t1"
PAGE = 4096
SIZE = 128 * MIB
READS = 1024
SLOTS = 256
VOLUME = dict(dispatch.VOLUME, zones=24)
MODES = {"write": ("default", "defer", "defer4"),
         "cold": ("default", "fair", "parallel", "both"),
         "recent": ("default", "recent")}
# One page in each MiB, permuted within a 128-page batch. Distinct page
# numbers modulo SLOTS avoid aliasing the tier's direct-mapped slots.
PAGES = tuple(((i * 53 + 7) % 128) * 257 + 13 for i in range(128))
require(len({n % SLOTS for n in PAGES}) == len(PAGES) and max(PAGES) * PAGE < SIZE, "bad probe offsets")


def order(rep, suite):
    modes = MODES[suite]
    start = (rep - 1) % len(modes)
    return modes[start:] + modes[:start]


def options(stack, suite, mode):
    require(mode in MODES[suite] and (suite != "recent" or stack == T1), "invalid candidate")
    flags = dispatch.options(stack, "fair" if mode in ("fair", "both") else "default")
    if mode in ("parallel", "both"):
        flags.append("--parallel-reads")
    if mode in ("defer", "defer4"):
        flags.append("--defer-band-close")
    if mode == "defer4":
        flags += ["--append-window-mib", "4"]
    if suite == "recent":
        flags[flags.index("--cache-bytes") + 1] = str(PAGE)
    if mode == "recent":
        flags.append("--tier-recent-writes")
    return flags


def fio_job(stack, rep, suite):
    jobs = matrix.jobs(dispatch.LAYOUT, stack, rep, smoke=True)
    job = jobs[0 if suite == "write" else 4]
    job["name"] = "candidate-" + job["name"]
    opts = job["options"]
    if suite == "write":
        opts["buffer_pattern"] = "0x5a"
    else:
        require(suite == "cold", "unexpected fio test")
        # The same finite random prefix in every run, with zero ramp and
        # no time limit. A fresh mount has no prior read of this file.
        del opts["time_based"], opts["ramp_time"]
        opts.update(size="128M", io_size="4M", runtime="0")
    return job


def parse(job, raw, wall_ms):
    # Reuse the strict option, count, depth and latency checks without
    # registering the new workload in the hardware matrix.
    row = matrix._parse_payload(job, raw, wall_ms)
    block, count = (MIB, 32) if job["op"] == "write" else (PAGE, READS)
    require(wall_ms is not None and row["ios"] == row["latency_ios"] == count
            and row["io_bytes"] == count * block, "wrong fixed payload")
    return row


def block(page, changed=False):
    return ((page + 1) * (-1 if changed else 1)).to_bytes(8, "little", signed=True) * (PAGE // 8)


def pattern(changed):
    changed_pages = set(PAGES) if changed else set()
    for start in range(0, SIZE // PAGE, MIB // PAGE):
        yield b"".join(block(i, i in changed_pages) for i in range(start, start + MIB // PAGE))


@lru_cache(maxsize=3)
def expected(suite):
    h = hashlib.sha256()
    if suite == "write":
        for _ in range(32):
            h.update(b"Z" * MIB)
    else:
        for buf in pattern(suite == "recent"):
            h.update(buf)
    return h.hexdigest()


def digest(path):
    with path.open("rb", buffering=0) as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def prepare(binary, root):
    # A 128 MiB seed fills the old 16-zone dispatch fixture completely.
    # Leave eight zones available for reserves, GC and packed overwrites.
    cli, members = binary / "shora", dispatch.members(root)
    zones = VOLUME["zones"]
    for member in members:
        run(cli, "native-member-create", member, "4", str(zones + 4), "32")
    run(cli, "native-array-create", dispatch.LAYOUT, "guest", str(zones + 1),
        "--format", "9", "--stripe-unit-kib", "64", *members)
    run(cli, "native-volume-create", "files", str(zones), *members)
    run(binary / "shorafs", "mkfs", "files", "--format", "3", *members)


def populate(binary, root):
    with guest.mounted(binary / "shorafs", dispatch.members(root), root / "mnt",
                       ["--pipeline-writes"], None) as path:
        # Use a page-aligned buffer for the same 1 MiB direct-I/O geometry
        # as the fio append workload, including the kernel page-count limit.
        with path.open("xb", buffering=0) as f, mmap.mmap(-1, MIB) as aligned:
            for buf in pattern(False):
                aligned[:] = buf
                pos = f.tell()
                nr = f.write(aligned)
                require(nr == len(buf), f"short seed write at {pos} ({nr}/{len(buf)})")
            os.fdatasync(f.fileno())
        require(path.stat().st_size == SIZE and digest(path) == expected("cold"), "seed mismatch")


def tier(binary, path):
    return json.loads(run(binary / "shorafs", "cache", "tier", path), object_pairs_hook=archive.unique)


def sync(fd):
    begin = CLOCK()
    os.fdatasync(fd)
    return CLOCK() - begin


def probe(binary, path):
    """Two passes on the same offsets, immediately following stable overwrites."""
    snapshots, passes = [tier(binary, path)], []
    with path.open("r+b", buffering=0) as f:
        fd = f.fileno()
        start = CLOCK()
        for page in PAGES:
            require(os.pwrite(fd, block(page, True), page * PAGE) == PAGE, "short probe write")
        write_ns = CLOCK() - start
        flush_ns = sync(fd)
        snapshots.append(tier(binary, path))
        for _ in range(2):
            durations = []
            for page in PAGES:
                start = CLOCK()
                data = os.pread(fd, PAGE, page * PAGE)
                durations.append(CLOCK() - start)
                require(data == block(page, True), "stale probe read")
            passes.append(durations)
            snapshots.append(tier(binary, path))
        final_ns = sync(fd)
    return dict(offset_pages=list(PAGES), snapshots=snapshots, passes_ns=passes,
                write_ns=write_ns, flush_ns=flush_ns, final_ns=final_ns)


def workload(path, out, job):
    argv = ["fio", "--eta=never", "--output-format=json", f"--output={out}"]
    if job["op"] == "randread":
        argv += ["--readonly"]
    argv += [f'--name={job["name"]}', f"--filename={path}"]
    argv += [f"--{k}={v}" for k, v in job["options"].items()]
    start = CLOCK()
    run(*argv)
    wall_ms = (CLOCK() - start) / 1e6
    # The write already requests end_fsync. A read-only fio job is followed
    # by a separate fdatasync via the still-writable validation mount.
    final_ns = None
    if job["op"] == "randread":
        with path.open("r+b", buffering=0) as f:
            final_ns = sync(f.fileno())
    raw = json.loads(out.read_text(), object_pairs_hook=archive.unique)
    parsed = parse(job, raw, wall_ms)
    kept = archive.retain(raw, job)
    require(parse(job, kept, wall_ms) == parsed, "fio redaction mismatch")
    return dict(raw=kept, wall_ms=wall_ms, final_ns=final_ns)


def exercise(binary, source, root, stack, rep, suite, mode):
    cli, fs = binary / "shora", binary / "shorafs"
    image = dispatch.clone(source, root)
    paths, point = dispatch.members(root), root / "mnt"
    flags = options(stack, suite, mode)
    args = [root / flag if flag in dispatch.CACHE else flag for flag in flags]
    if stack == T1:
        run(cli, "cache-file-create", root / "tier", str(SLOTS))
    stats = {}
    length = guest.SIZE if suite == "write" else SIZE
    with guest.mounted(fs, paths, point, args, stats) as path:
        if suite == "write":
            require(not path.exists(), "unexpected payload")
        else:
            require(path.stat().st_size == SIZE, "missing seed")
        if suite == "recent":
            test = probe(binary, path)
        else:
            test = workload(path, root / "fio.json", fio_job(stack, rep, suite))
        require(path.stat().st_size == length, "unexpected payload length")
    dispatch.clean(stats)
    if stack == T1:
        for name in dispatch.CACHE:
            (root / name).unlink()
    require(not any((root / name).exists() for name in dispatch.CACHE), "retained cache file")
    require("format=3" in run(fs, "check", "files", *paths), "format check failed")
    info = json.loads(run(cli, "native-inspect", *paths), object_pairs_hook=archive.unique)
    require(info["layout"].lower() == dispatch.LAYOUT and info["format_version"] == 9
            and info["volumes"] == [VOLUME] and info["redundancy_restored"]
            and not info["metadata_pending"], "unhealthy native array")
    with guest.mounted(fs, paths, point, ["--read-only"], None) as path:
        require(path.stat().st_size == length, "cold size mismatch")
        after = digest(path)
    require(after == expected(suite), "cold verification failed")
    return dict(layout=dispatch.LAYOUT, stack=stack, rep=rep, suite=suite, mode=mode, options=flags,
                volume=VOLUME, image=image, seed=None if suite == "write" else expected("cold"),
                after=after, stats=stats, test=test)


def guard():
    require(os.geteuid() == 0 and Path("/etc/taushora-disposable-vm").is_file()
            and Path("/sys/class/dmi/id/sys_vendor").read_text().strip() == "QEMU",
            "requires the designated disposable QEMU VM")
    require(any(line.split()[1:3] == ["/tmp", "tmpfs"] for line in Path("/proc/mounts").read_text().splitlines()),
            "requires a private tmpfs on /tmp")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("--stack", choices=STACKS)
    parser.add_argument("--suite", choices=MODES)
    parser.add_argument("--rep", choices=matrix.ROUNDS, type=int)
    args = parser.parse_args()
    guard()
    binary = args.bin.resolve()
    os.chdir("/tmp")
    tempfile.tempdir = "/tmp"
    builds = {p.name: digest(p) for p in (binary / "shora", binary / "shorafs", Path(shutil.which("fio")))}
    version = run("fio", "--version").strip()
    require(not (args.suite == "recent" and args.stack == STACKS[0]), "recent requires T1")
    for rep in [args.rep] if args.rep else matrix.ROUNDS:
        with dispatch.workspace() as source:
            prepare(binary, source)
            filled = False
            for suite in [args.suite] if args.suite else MODES:
                if suite == "recent" and args.stack == STACKS[0]:
                    continue
                if suite != "write" and not filled:
                    populate(binary, source)
                    filled = True
                for i, mode in enumerate(order(rep, suite)):
                    stacks = [args.stack] if args.stack else STACKS[::1 if (i + rep) % 2 else -1]
                    for stack in stacks:
                        if suite == "recent" and stack != T1:
                            continue
                        print("starting", rep, stack, suite, mode, flush=True)
                        with dispatch.workspace() as root:
                            row = exercise(binary, source, root, stack, rep, suite, mode)
                        row.update(builds=builds, kernel=os.uname().release, fio_version=version)
                        print("S6C", json.dumps(row, separators=(",", ":"), allow_nan=False), flush=True)


if __name__ == "__main__":
    main()
