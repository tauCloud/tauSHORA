#!/usr/bin/env python3
"""Compare RAID10 FUSE admission on disposable QEMU tmpfs file members only."""

import argparse
from contextlib import contextmanager
import errno
import hashlib
import json
import os
from pathlib import Path
import stat
import tempfile

import s6archive as archive
import s6guest as guest
from s6guest import MIB, SIZE, require, run
import s6matrix as matrix

LAYOUT = "raid10"
MODES = ("default", "fair", "adaptive")
CACHE = ("tier", "stage", "stripe")
VOLUME = dict(id="files", zones=16, capacity_blocks=16384, zone_blocks=16384)


def options(stack, mode):
    require(stack in guest.STACKS and mode in (*MODES, "window4"), "invalid dispatch configuration")
    args = ["--workers", "4", "--request-stats", "--pipeline-writes", "--cache-bytes", str(256 << 10)]
    if mode in ("fair", "adaptive"):
        args += [f"--{mode}-requests"]
    elif mode == "window4":
        args += ["--append-window-mib", "4"]
    if stack == "shorafs-t1":
        args += ["--tier-direct", "--tier", "tier", "--tier-random", "--stage", "stage", str(MIB),
                 "--stripe-stage", "stripe", str(MIB)]
    return args


def order(rep, job, window4):
    start = rep - 1
    variants = MODES[start:] + MODES[:start]
    return variants + (("window4",) if window4 and job["op"] == "write" else ())


@contextmanager
def workspace():
    # Never recursively walk a mount on a failing run, even if stat on a
    # disconnected FUSE filesystem fails. rmdir returns EBUSY on a mount.
    root = Path(tempfile.mkdtemp(prefix="s6dispatch-", dir="/tmp"))
    point = root / "mnt"
    point.mkdir()
    try:
        yield root
    finally:
        try:
            point.rmdir()
        except OSError as exc:
            if exc.errno != errno.EBUSY:
                raise
            run("umount", point)
            point.rmdir()
        for child in root.iterdir():
            child.unlink()
        root.rmdir()


def members(root):
    return [root / f"member-{i}" for i in range(4)]


def prepare(binary, root):
    cli = binary / "shora"
    paths = members(root)
    for member in paths:
        run(cli, "native-member-create", member, "4", "20", "32")
    run(cli, "native-array-create", LAYOUT, "guest", "17", "--format", "9",
        "--stripe-unit-kib", "64", *paths)
    run(cli, "native-volume-create", "files", "16", *paths)
    run(binary / "shorafs", "mkfs", "files", "--format", "3", *paths)


def fill(binary, root):
    # Keep setup and its digest entirely outside every measured mount.
    expected = hashlib.sha256()
    with guest.mounted(binary / "shorafs", members(root), root / "mnt",
                       ["--pipeline-writes"], None) as path:
        with path.open("xb", buffering=0) as f:
            for start in range(0, SIZE // 4096, MIB // 4096):
                block = b"".join(i.to_bytes(8, "little") * 512 for i in range(start, start + MIB // 4096))
                require(f.write(block) == len(block), "short seed write")
                expected.update(block)
            os.fdatasync(f.fileno())
        require(guest.digest(path) == expected.hexdigest(), "seed verification failed")
    return expected.hexdigest()


def clone(source, target):
    """Copy allocated tmpfs ranges, hashing member lengths, ranges and their bytes."""
    h = hashlib.sha256()
    for original, copy in zip(members(source), members(target)):
        require(stat.S_ISREG(original.lstat().st_mode), "expected a file member")
        with original.open("rb", buffering=0) as src, copy.open("xb", buffering=0) as dst:
            size = os.fstat(src.fileno()).st_size
            h.update(size.to_bytes(8, "little"))
            dst.truncate(size)
            offset = 0
            while offset < size:
                try:
                    start = src.seek(offset, os.SEEK_DATA)
                except OSError as exc:
                    if exc.errno == errno.ENXIO:
                        break
                    raise
                offset = src.seek(start, os.SEEK_HOLE)
                require(start < offset <= size, "invalid sparse member range")
                h.update(start.to_bytes(8, "little") + offset.to_bytes(8, "little"))
                src.seek(start)
                dst.seek(start)
                while start < offset:
                    n = min(MIB, offset - start)
                    data = src.read(n)
                    require(len(data) == n and dst.write(data) == n, "short member copy")
                    h.update(data)
                    start += n
            h.update(b"\xff" * 8)
    return h.hexdigest()


def clean(stats):
    require(all(stats[k] == 0 for k in ("dirty", "failures", "stripe_stage_used_bytes",
                "stripe_stage_errors", "stripe_stage_corrupt", "tier_errors", "tier_corrupt")),
            "dirty or failed cache")
    for op in ("read", "write", "sync"):
        require(all(stats[f"request_{op}_{k}"] == 0 for k in ("errors", "interrupted", "reply_errors")),
                "request failed or was interrupted")


def exercise(binary, source, root, job, mode, seed):
    cli, fs = binary / "shora", binary / "shorafs"
    image = clone(source, root)
    paths, point = members(root), root / "mnt"
    flags = options(job["stack"], mode)
    args = [root / x if x in CACHE else x for x in flags]
    t1 = job["stack"] == "shorafs-t1"
    if t1:
        run(cli, "cache-file-create", root / "tier", "16")
    stats = {}
    with guest.mounted(fs, paths, point, args, stats) as path:
        test = guest.workload(job, path, root / "fio.json")
        # Never add a verification read to a measured read phase. During a
        # write mount the validation reads are excluded from the report.
        expected = guest.digest(path) if job["op"].endswith("write") else seed
    clean(stats)
    if t1:
        for name in CACHE:
            (root / name).unlink()
    require(all(not (root / name).exists() for name in CACHE), "leftover external cache")
    require("format=3" in run(fs, "check", "files", *paths), "format 3 check failed")
    info = json.loads(run(cli, "native-inspect", *paths))
    require(info["format_version"] == 9 and info["volumes"] == [VOLUME] and info["redundancy_restored"]
            and not info["metadata_pending"], "unhealthy or unexpected v9 array")
    with guest.mounted(fs, paths, point, ["--read-only"], None) as path:
        after = guest.digest(path)
    require(after == expected, "cache-free verification failed")
    raw = test.pop("raw")
    parsed = matrix.parse(job, raw, wall_ms=test["wall_ms"], post_sync_ms=test["post_sync_ms"])
    test["raw"] = archive.retain(raw, job)
    require(matrix.parse(job, test["raw"], wall_ms=test["wall_ms"],
                         post_sync_ms=test["post_sync_ms"]) == parsed, "redaction changed measurement")
    return dict(layout=LAYOUT, stack=job["stack"], rep=job["rep"], workload=job["workload"],
                mode=mode, options=flags, kernel=os.uname().release, volume=VOLUME, image=image,
                seed=seed, expected=expected, after=after, stats=stats, test=test)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("--stack", choices=guest.STACKS, default="shorafs-t1")
    parser.add_argument("--rep", choices=matrix.ROUNDS, type=int, help="only this diagnostic round")
    parser.add_argument("--window4", action="store_true", help="add the 4 MiB sequential append control")
    args = parser.parse_args()
    require(os.geteuid() == 0 and Path("/etc/taushora-disposable-vm").is_file()
            and Path("/sys/class/dmi/id/sys_vendor").read_text().strip() == "QEMU",
            "requires the designated disposable QEMU VM")
    require(any(line.split()[1:3] == ["/tmp", "tmpfs"] for line in Path("/proc/mounts").read_text().splitlines()),
            "requires a private tmpfs on /tmp")
    binary = args.bin.resolve()
    os.chdir("/tmp")
    tempfile.tempdir = "/tmp"
    print(run("fio", "--version").strip(), flush=True)
    for rep in [args.rep] if args.rep else matrix.ROUNDS:
        with workspace() as source:
            prepare(binary, source)
            seed = None
            for job in matrix.jobs(LAYOUT, args.stack, rep, smoke=True):
                if seed is None and job["op"] != "write":
                    seed = fill(binary, source)
                for mode in order(rep, job, args.window4):
                    print("starting", job["name"], mode, flush=True)
                    with workspace() as root:
                        row = exercise(binary, source, root, job, mode, seed)
                    print("S6D", json.dumps(row, separators=(",", ":")), flush=True)


if __name__ == "__main__":
    main()
