#!/usr/bin/env python3
"""S6-B smoke only. Four sparse tmpfs members, in the designated QEMU guest."""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

import s6matrix as matrix

MIB = 1 << 20
SIZE = 32 * MIB
LAYOUTS = ("raid0", "raid10", "raid5", "raid6")
STACKS = ("shorafs-hdd", "shorafs-t1")
CLOCK = time.monotonic_ns


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def run(*cmd, timeout=180):
    return subprocess.check_output(cmd, text=True, timeout=timeout)


@contextmanager
def mounted(binary, members, point, options, stats):
    with tempfile.TemporaryFile() as log:
        proc = subprocess.Popen([binary, "mount", "files", point, *options, *members], stderr=log)
        try:
            deadline = time.monotonic() + 120
            while not os.path.ismount(point):
                require(proc.poll() is None, "mount failed")
                require(time.monotonic() < deadline, "mount timed out")
                time.sleep(.05)
            try:
                yield point / "payload"
            finally:
                run("umount", point)
            require(proc.wait(timeout=120) == 0, "unclean unmount")
            if stats is not None:
                log.seek(0)
                line, = [line for line in log if line.startswith(b"{") and b'"gc_reads":' in line]
                stats.update(json.loads(line))
        except BaseException:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            log.seek(0)
            print(log.read().decode(errors="replace"), flush=True)
            raise


def digest(path):
    require(path.stat().st_size == SIZE, "unexpected payload length")
    sha = hashlib.sha256()
    with path.open("rb") as f:
        for _ in range(SIZE // MIB):
            block = f.read(MIB)
            require(len(block) == MIB, "short readback")
            sha.update(block)
        require(not f.read(1), "trailing data")
    return sha.hexdigest()


def workload(job, path, output):
    args = matrix.fio_args(job, str(path), str(output))
    start = CLOCK()
    run(*args)
    wall = (CLOCK() - start) / 1e6
    require(path.stat().st_size == SIZE, "fio did not preserve the expected file size")
    post = None
    if job["op"] == "randwrite":
        with path.open("r+b", buffering=0) as f:
            start = CLOCK()
            os.fdatasync(f.fileno())
            post = (CLOCK() - start) / 1e6
    raw = json.loads(output.read_text())
    result, = raw["jobs"]
    direction = "write" if job["op"].endswith("write") else "read"
    require(result["error"] == 0 and result[direction]["io_bytes"] > 0, "no successful I/O")
    print(job["name"], round(wall), "ms", flush=True)
    return dict(name=job["name"], wall_ms=wall, post_sync_ms=post, raw=raw)


def exercise(binary, root, layout, stack, rep):
    cli, fs = binary / "shora", binary / "shorafs"
    members = [root / f"member-{i}" for i in range(4)]
    point = root / "mnt"
    point.mkdir()
    for member in members:
        run(cli, "native-member-create", member, "4", "20", "32")
    run(cli, "native-array-create", layout, "guest", "17", "--format", "9",
        "--stripe-unit-kib", "64", *members)
    run(cli, "native-volume-create", "files", "16", *members)
    run(fs, "mkfs", "files", "--format", "3", *members)
    tier, stage, stripe = (root / name for name in ("tier", "stage", "stripe"))
    options = ["--workers", "4", "--pipeline-writes", "--cache-bytes", str(256 << 10)]
    t1 = stack == "shorafs-t1"
    if t1:
        run(cli, "cache-file-create", tier, "16")
        options.extend(["--tier-direct", "--tier", tier, "--stage", stage, str(MIB),
                        "--stripe-stage", stripe, str(MIB)])
    stats, tests = {}, []
    with mounted(fs, members, point, options, stats) as path:
        for i, job in enumerate(matrix.jobs(layout, stack, rep, smoke=True)):
            tests.append(workload(job, path, root / f"fio-{i}.json"))
        before = digest(path)
    require(all(stats[k] == 0 for k in ("dirty", "failures", "stripe_stage_used_bytes",
                "stripe_stage_errors", "stripe_stage_corrupt", "tier_errors", "tier_corrupt")),
            "caches not clean")
    if t1:
        for cache in (tier, stage, stripe):
            cache.unlink()
    require(not any(p.exists() for p in (tier, stage, stripe)), "leftover cache")
    require("format=3" in run(fs, "check", "files", *members), "format 3 check failed")
    info = json.loads(run(cli, "native-inspect", *members))
    require(info["format_version"] == 9 and info["redundancy_restored"] and not info["metadata_pending"],
            "unhealthy v9 array")
    with mounted(fs, members, point, ["--read-only"], None) as path:
        after = digest(path)
        require(before == after, "payload changed after cache removal")
    return dict(layout=layout, stack=stack, rep=rep, kernel=os.uname().release,
                volume=info["volumes"][0], stats=stats, before=before, after=after, tests=tests)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("--layout", choices=LAYOUTS, nargs="+", default=LAYOUTS)
    parser.add_argument("--stack", choices=STACKS, nargs="+", default=STACKS)
    parser.add_argument("--rep", type=int, choices=(1, 2, 3), nargs="+", default=(1, 2, 3))
    args = parser.parse_args()
    require(os.geteuid() == 0 and Path("/etc/taushora-disposable-vm").is_file()
            and Path("/sys/class/dmi/id/sys_vendor").read_text().strip() == "QEMU",
            "requires the designated disposable QEMU VM")
    require(any(line.split()[1:3] == ["/tmp", "tmpfs"] for line in Path("/proc/mounts").read_text().splitlines()),
            "requires a private tmpfs on /tmp")
    binary = args.bin.resolve()
    os.chdir("/tmp")
    print(run("fio", "--version").strip(), flush=True)
    for rep in args.rep:
        for layout in args.layout:
            for stack in args.stack:
                print("starting", layout, stack, rep, flush=True)
                with tempfile.TemporaryDirectory(prefix="s6-", dir="/tmp") as directory:
                    case = exercise(binary, Path(directory), layout, stack, rep)
                print("S6G", json.dumps(case, separators=(",", ":")), flush=True)


if __name__ == "__main__":
    main()
