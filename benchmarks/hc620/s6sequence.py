#!/usr/bin/env python3
"""Rehearse one S6 file sequence per disposable RAID10 mount with live timing windows."""

import argparse
import json
import os
from pathlib import Path
import shutil
import tempfile

import s6archive as archive
import s6candidate as candidate
import s6dispatch as dispatch
import s6guest as guest
from s6guest import MIB, STACKS, require, run
import s6matrix as matrix
from s6windows import Windows, audit

MODES = ("base", "fair", "parallel", "paired", "nearby", "balanced", "window4", "window6", "window8")
SPLIT = 4 * MIB
STAGE = 16 * MIB
SLOTS = 767
SOCKET = "stats.sock"
NAMES = ("warm", "reclaim", *matrix.WORKLOADS, "digest")


def order(rep, modes, stacks):
    require(type(rep) is int and rep in matrix.ROUNDS and modes and stacks
            and len(set(modes)) == len(modes) and set(modes) <= set(MODES)
            and len(set(stacks)) == len(stacks) and set(stacks) <= set(STACKS), "invalid trial selection")
    n = (rep - 1) % len(modes)
    for i, mode in enumerate(modes[n:] + modes[:n]):
        for stack in stacks[::1 if (i + rep) % 2 else -1]:
            yield stack, mode


def options(stack, mode):
    require(stack in STACKS and mode in MODES, "invalid configuration")
    flags = ["--workers", "4", "--admin", SOCKET, "--request-stats", "--pipeline-writes", "--pace-resets",
             "--cache-bytes", str(256 << 10), "--index-cache-pages", "1024", "--split-cache-bytes", str(SPLIT)]
    if mode not in ("base", "parallel"):
        flags.append("--fair-requests")
    if mode not in ("base", "fair"):
        flags.append("--parallel-reads")
    if mode not in ("base", "fair", "parallel", "paired"):
        flags.append("--nearby-mirror-reads")
    grouped = mode.startswith("window")
    deferred = mode == "balanced" or grouped
    if deferred:
        flags.append("--defer-band-close")
    if grouped:
        flags += ["--append-window-mib", mode[-1]]
    if stack == candidate.T1:
        flags += ["--tier-direct", "--tier", "tier", "--tier-random", "--stage", "stage", str(STAGE),
                  "--stripe-stage", "stripe", str(STAGE)]
        if deferred:
            flags.append("--tier-recent-writes")
    return flags


def reclaim(binary, path):
    with path.open("r+b", buffering=0) as f:
        os.ftruncate(f.fileno(), 0)
        os.fdatasync(f.fileno())
    stats = json.loads(run(binary / "shorafs", "cache", "stats", path), object_pairs_hook=archive.unique)
    for _ in range(candidate.VOLUME["zones"] * 2):
        if not stats["written"]:
            break
        stats = json.loads(run(binary / "shorafs", "gc", path), object_pairs_hook=archive.unique)
    require(path.stat().st_size == stats["live"] == stats["written"] == 0, "incomplete reclamation")
    return {k: stats[k] for k in ("live", "written")}


def workload(binary, job, path, output):
    before = candidate.tier(binary, path) if job["op"] == "randread" else None
    record = guest.workload(job, path, output)
    after = candidate.tier(binary, path) if before else None
    raw = record.pop("raw")
    original = matrix.parse(job, raw, wall_ms=record["wall_ms"], post_sync_ms=record["post_sync_ms"])
    data = archive.retain(raw, job)
    require(original == matrix.parse(job, data, wall_ms=record["wall_ms"], post_sync_ms=record["post_sync_ms"]),
            "retained fio metrics changed")
    return dict(**record, raw=data, tier=[before, after] if before else None)


def measure(binary, root, layout, stack, rep, paths, flags, windows):
    """Run identical file jobs on a prepared, empty filesystem in the disposable guest."""
    point = root / "mnt"
    args = [root / flag if flag in (*dispatch.CACHE, SOCKET) else flag for flag in flags]
    if stack == candidate.T1:
        run(binary / "shora", "cache-file-create", root / "tier", str(SLOTS))
    stats, records = {}, []
    jobs = matrix.jobs(layout, stack, rep, smoke=True)
    with guest.mounted(binary / "shorafs", paths, point, args, stats) as path:
        require(not path.exists(), "unexpected payload")
        with windows.phase("warm"):
            warm = workload(binary, jobs[0], path, root / "warm.json")
        with windows.phase("reclaim"):
            empty = reclaim(binary, path)
        for job in jobs:
            with windows.phase(job["workload"]):
                records.append(workload(binary, job, path, root / "fio.json"))
        with windows.phase("digest"):
            before = guest.digest(path)
    dispatch.clean(stats)
    if stack == candidate.T1:
        for name in dispatch.CACHE:
            (root / name).unlink()
    return dict(before=before, warm=warm, empty=empty, jobs=records, stats=stats)


def exercise(binary, source, root, stack, rep, mode):
    image = dispatch.clone(source, root)
    flags = options(stack, mode)
    windows = Windows(binary / "shora", root / SOCKET)
    data = measure(binary, root, dispatch.LAYOUT, stack, rep, dispatch.members(root), flags, windows)
    audit(windows.rows, data["stats"], NAMES)
    after, cold_order = candidate.recover(binary, root, guest.SIZE)
    require(data["before"] == after, "payload changed after reverse assembly without caches")
    return dict(layout=dispatch.LAYOUT, stack=stack, mode=mode, rep=rep, volume=candidate.VOLUME,
                options=flags, image=image, after=after, cold_order=cold_order, windows=windows.rows, **data)


def selections(parser):
    parser.add_argument("--stack", choices=STACKS)
    parser.add_argument("--rep", choices=matrix.ROUNDS, type=int)
    parser.add_argument("--mode", choices=MODES, action="append", help="repeat to select an ordered subset")


def selected(args):
    reps = (args.rep,) if args.rep else matrix.ROUNDS
    stacks = (args.stack,) if args.stack else STACKS
    return [(rep, stack, mode) for rep in reps for stack, mode in order(rep, args.mode or MODES, stacks)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    selections(parser)
    args = parser.parse_args()
    candidate.guard()
    binary = args.bin.resolve()
    os.chdir("/tmp")
    tempfile.tempdir = "/tmp"
    builds = {p.name: candidate.digest(p) for p in (binary / "shora", binary / "shorafs", Path(shutil.which("fio")))}
    version = run("fio", "--version").strip()
    trials = selected(args)
    for rep in dict.fromkeys(t[0] for t in trials):
        with dispatch.workspace() as source:
            candidate.prepare(binary, source)
            for current, stack, mode in trials:
                if current != rep:
                    continue
                print("starting", rep, stack, mode, flush=True)
                with dispatch.workspace() as root:
                    row = exercise(binary, source, root, stack, rep, mode)
                row.update(builds=builds, kernel=os.uname().release, fio_version=version)
                print("S6W", json.dumps(row, separators=(",", ":"), allow_nan=False), flush=True)


if __name__ == "__main__":
    main()
