#!/usr/bin/env python3
"""Ordinary mounts around a logged session on disposable files."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import errno
import hashlib
import json
import mmap
import os
from pathlib import Path
from random import Random
import subprocess
import tempfile
from threading import Barrier
import time

from shorafs import bind_log, mounted, require


def exercise(bindir, root, offline):
    cli, fs = bindir / "shora", bindir / "shorafs"
    helper = bindir / "shora_test_logged_session"
    disks = [root / name for name in "abcd"]
    logs = [root / name for name in ("first", "second")]
    point = root / "mnt"
    point.mkdir()

    def run(*args, refusal=None):
        result = subprocess.run(list(map(str, args)), cwd=root, capture_output=True, timeout=60)
        if refusal is None:
            require(result.returncode == 0, (args, result.stderr))
        else:
            require(result.returncode == 1 and refusal in result.stderr, (args, result.stderr))

    def snapshot():
        def digest(path):
            with path.open("rb") as f:
                return hashlib.file_digest(f, "sha256").digest()
        return [digest(path) for path in disks]

    for disk in disks:
        run(cli, "native-member-create", disk, 1, 16, 32, 4096)
    run(cli, "native-array-create", "raid10", "logged", 8, "--format", 9, *disks)
    run(cli, "native-volume-create", "files", 6, *disks)
    run(fs, "mkfs", "files", "--format", 3, "--metadata-pages", 256, *disks)
    if not offline:
        source = point / "source"
        data = bytes([19]) * 8192
        with mounted(fs, disks, point):
            with source.open("xb", buffering=0) as f:
                f.write(data)
                os.fsync(f.fileno())
        with mounted(fs, disks[::-1], point, "--read-only"):
            require(source.read_bytes() == data, "ordinary remount lost synced bytes")
    run(fs, "check", "files", *disks)
    for log in logs:
        run(cli, "fs", "log-create", log, 131072)
    run(cli, "fs", "log-bind", "files", "--log-block", 4096, *logs, *disks)
    before = snapshot()
    run(helper, "seed" if offline else "publish")
    for roster in (disks, disks[1:]):
        for flags in ([], ["--read-only"], ["--read-only", "--bounded"]):
            run(fs, "mount", "files", point, *flags, *roster, refusal=b"write log required")
            require(not point.is_mount(), "mounted the stale base")
        run(fs, "check", "files", *roster, refusal=b"write log required")
        run(cli, "fs", "list", "files", *roster, refusal=b"write log required")
        run(cli, "native-read", "files", 0, 1, *roster, refusal=b"write log required")
    run(cli, "fs", "log-detach", "files", *logs, *disks, refusal=b"write log is not empty")
    run(helper, "verify")
    run(helper, "verify")
    require(before == snapshot(), "inline replay or refused operation changed an HDD")
    run(helper, "step")
    run(helper, "verify")
    run(helper, "verify")
    run(cli, "fs", "log-detach", "files", *logs, *disks, refusal=b"write log needs drain")
    if not offline:
        run(fs, "mount", "files", point, "--read-only", *disks, refusal=b"write log required")
        require(not point.is_mount(), "mounted with a carried page")
    run(helper, "drain")
    run(helper, "verify")
    run(helper, "wrap")
    run(helper, "reused")
    run(helper, "reused")
    run(fs, "check", "files", *disks, refusal=b"write log required")
    run(cli, "fs", "log-detach", "files", *logs, *disks)
    run(fs, "check", "files", *disks)
    run(cli, "fs", "fsck", "files", *disks)
    if not offline:
        expected = bytearray(data)
        expected[4095:4097] = bytes([71, 71])
        expected[7001] = 193
        with mounted(fs, disks[::-1], point, "--read-only"):
            require(os.listdir(point) == ["destination"], "wrong detached namespace")
            destination = point / "destination"
            attrs = destination.stat()
            require(attrs.st_mode & 0o7777 == 0o640, "wrong detached mode")
            require(attrs.st_mtime_ns == 1_700_000_000_123_456_789, "wrong detached mtime")
            require(destination.read_bytes() == expected, "wrong detached contents")
    # A larger second binding can hold a whole cold batch and its hot copy.
    logs = [root / name for name in ("left", "right")]
    for log in logs:
        run(cli, "fs", "log-create", log, 4194304)
    run(cli, "fs", "log-bind", "files", "--log-block", 512, *logs, *disks)
    run(helper, "batch")
    run(fs, "mount", "files", point, "--read-only", *disks, refusal=b"write log required")
    run(cli, "fs", "log-detach", "files", *logs, *disks, refusal=b"write log needs drain")
    run(helper, "finish")
    run(cli, "fs", "log-detach", "files", *logs, *disks)
    run(cli, "fs", "fsck", "files", *disks)
    if not offline:
        scatter = bytearray(64 * 8192 + 4096)
        scatter[0] = 4
        for i in range(1, 65):
            scatter[i * 8192:i * 8192 + 4096] = bytes([i]) * 4096
        with mounted(fs, disks[::-1], point, "--read-only"):
            require((point / "scatter").read_bytes() == scatter, "wrong batch, holes or hot page")
            require((point / "destination").read_bytes() == expected, "unrelated file changed")
    print("PASS RAID10 v9 Format 3 logged restart, repeated wrap, cold batch and ordinary detach")


def space(bindir, root, ordinary):
    cli, fs = bindir / "shora", bindir / "shorafs"
    disks = [root / name for name in "abcd"]
    point = root / "mnt"
    point.mkdir()

    def run(*args):
        subprocess.run(list(map(str, args)), check=True, stdout=subprocess.DEVNULL, timeout=120)

    def populate():
        for i in range(18000):
            (point / str(i)).touch(exist_ok=False)

    for disk in disks:
        run(cli, "native-member-create", disk, 1, 16, 64, 4096)
    run(cli, "native-array-create", "raid10", "logged", 8, "--format", 9, *disks)
    run(cli, "native-volume-create", "files", 6, *disks)
    run(fs, "mkfs", "files", "--format", 3, "--metadata-pages", 2048, *disks)
    if ordinary:
        with mounted(fs, disks, point):
            populate()
    logs = bind_log(cli, disks, 3, True, size=64 << 20)
    with mounted(fs, disks, point, *logs):
        if not ordinary:
            populate()
        (point / "17999").rename(point / "last")
        (point / "0").unlink()
        with (point / "data").open("xb", buffering=0) as f:
            f.write(b"x" * 4096)
            os.fsync(f.fileno())
    # The final unmount can now install five full zones and most of the creates.
    with mounted(fs, disks, point, *logs, "--drain-log", shutdown_timeout=180):
        require(len(os.listdir(point)) == 18000 and (point / "last").exists(), "lost names on restart")
        stats = os.statvfs(point)
        require(stats.f_bavail == stats.f_blocks * 5 // 6 - 1, stats)

        def counters():
            report = json.loads(subprocess.check_output([fs, "cache", "stats", point / "data"]))
            return report["log_batches"], report["log_retries"]

        with (point / "data").open("ab", buffering=0) as f:
            longest = (0, 0)
            boundary = stats.f_blocks // 6
            for page in range(1, stats.f_bavail + 1):
                if page == boundary:
                    batches, retries = counters()
                start = time.perf_counter_ns()
                require(f.write(b"y" * 4096) == 4096, "short append")
                elapsed = time.perf_counter_ns() - start
                longest = max(longest, (elapsed, page))
                if page == boundary:
                    done, waits = counters()
                    print(f"page {page} {elapsed/1000:.1f} us, {done-batches} batches, {waits-retries} retries")
            print(f"slowest page {longest[1]} {longest[0]/1000:.1f} us", flush=True)
            try:
                f.write(b"z" * 4096)
            except OSError as exc:
                require(exc.errno == errno.ENOSPC, exc)
            else:
                raise AssertionError("borrowed the evacuation zone")
            os.fsync(f.fileno())
        require(os.statvfs(point).f_bavail == 0, "available space after ENOSPC")
    run(cli, "fs", "log-detach", "files", *logs[1::2], *disks)
    run(cli, "fs", "fsck", "files", *disks)
    with mounted(fs, disks, point, "--read-only"):
        require(set(os.listdir(point)) == {"data", "last"} | {str(i) for i in range(1, 17999)}, "detached names")
        require((point / "data").read_bytes() == b"x" * 4096 + b"y" * (stats.f_bavail * 4096), "detached data")
    print("PASS 18,000 files", "before bind" if ordinary else "after bind", stats.f_bavail, "appended pages")


def extents(bindir, root):
    """Interleave physical owners, clip a mapped page and regrow over holes."""
    cli, fs = bindir / "shora", bindir / "shorafs"
    disks = [root / name for name in "abcd"]
    point = root / "mnt"
    point.mkdir()

    def run(*args):
        subprocess.run(list(map(str, args)), check=True, stdout=subprocess.DEVNULL, timeout=120)

    for disk in disks:
        run(cli, "native-member-create", disk, 4, 16, 32, 4096)
    run(cli, "native-array-create", "raid10", "logged", 8, "--format", 9, *disks)
    run(cli, "native-volume-create", "files", 6, *disks)
    run(fs, "mkfs", "files", "--format", 3, "--metadata-pages", 512, *disks)
    page, count = 4096, 512
    paths = [point / "left", point / "right"]
    expected = [bytearray((2 * count - 1) * page) for _ in paths]
    blocks = [count, count]

    def verify():
        for path, data, pages in zip(paths, expected, blocks):
            require(path.stat().st_blocks == pages * 8, ("wrong allocation", path, path.stat(), pages))
            require(path.read_bytes() == data, ("wrong sparse data", path))

    with mounted(fs, disks, point):
        with paths[0].open("xb", buffering=0) as left, paths[1].open("xb", buffering=0) as right:
            for i in range(count):
                at = (i * 37 % count) * 2 * page
                for j, f in enumerate((left, right)):
                    data = bytes([1 + (i + j) % 251]) * page
                    require(os.pwrite(f.fileno(), data, at) == page, "short sparse write")
                    expected[j][at:at+page] = data
            os.fsync(right.fileno())
        verify()

    logs = bind_log(cli, disks, 3, True, size=16 << 20)
    with mounted(fs, disks, point, *logs, "--workers", "4") as daemon:
        verify()
        with paths[0].open("r+b", buffering=0) as f:
            cut = count * page + 17
            f.truncate(cut)
            f.truncate(len(expected[0]))
            expected[0][cut:] = bytes(len(expected[0]) - cut)
            blocks[0] = count // 2 + 1
            os.fsync(f.fileno())
        verify()
        daemon.kill()
        daemon.wait(timeout=30)
    for option in ("--read-only", "--drain-log"):
        with mounted(fs, disks, point, *logs, option, shutdown_timeout=120):
            verify()
    run(cli, "fs", "log-detach", "files", *logs[1::2], *disks)
    run(fs, "check", "files", *disks)
    with mounted(fs, disks, point, "--read-only"):
        verify()
    print("PASS interleaved sparse mappings, clipped allocation, restart and detach")


def backlog(bindir, root):
    """Four log capacities of distinct scattered writes, including many wraps."""
    cli, fs = bindir / "shora", bindir / "shorafs"
    disks = [root / name for name in "abcd"]
    point = root / "mnt"
    point.mkdir()

    def run(*args):
        subprocess.run(list(map(str, args)), check=True, stdout=subprocess.DEVNULL, timeout=120)

    for disk in disks:
        run(cli, "native-member-create", disk, 16, 16, 64, 4096)
    run(cli, "native-array-create", "raid10", "logged", 8, "--format", 9, "--stripe-unit-kib", 64, *disks)
    run(cli, "native-volume-create", "files", 6, *disks)
    run(fs, "mkfs", "files", "--format", 3, "--metadata-pages", 4096, *disks)
    size, page = 16 << 20, 4096
    logs = bind_log(cli, disks, 3, True, size=size)
    path = point / "burst"
    rng = Random(4701)
    expected = bytearray(2 * size - page)
    with mounted(fs, disks, point, *logs, "--workers", "4") as daemon:
        with path.open("xb", buffering=0) as f:
            for _ in range(4):
                for i in rng.sample(range(size // page), size // page):
                    data = rng.randbytes(page)
                    pos = 2 * i * page
                    require(os.pwrite(f.fileno(), data, pos) == page, "short write")
                    expected[pos:pos+page] = data
                os.fsync(f.fileno())
        daemon.kill()
        daemon.wait(timeout=30)
    for option in ("--read-only", "--drain-log"):
        with mounted(fs, disks, point, *logs, option, shutdown_timeout=180):
            require(path.read_bytes() == expected, ("wrong replay", option))
    run(cli, "fs", "log-detach", "files", *logs[1::2], *disks)
    run(fs, "check", "files", *disks)
    with mounted(fs, disks, point, "--read-only"):
        require(path.read_bytes() == expected, "wrong detached data")
    print("PASS four log capacities of random 4 KiB writes, crash, replay and detach")


def stream(bindir, root):
    """Crash with a synced stream larger than both write-log legs."""
    cli, fs = bindir / "shora", bindir / "shorafs"
    disks = [root / name for name in "abcd"]
    point = root / "mnt"
    point.mkdir()
    mib = 1 << 20

    def run(*args):
        subprocess.run(list(map(str, args)), check=True, stdout=subprocess.DEVNULL, timeout=120)

    for disk in disks:
        run(cli, "native-member-create", disk, 16, 16, 64, 4096)
    run(cli, "native-array-create", "raid10", "logged", 8, "--format", 9, "--stripe-unit-kib", 64, *disks)
    run(cli, "native-volume-create", "files", 6, *disks)
    run(fs, "mkfs", "files", "--format", 3, "--metadata-pages", 1024, *disks)
    logs = bind_log(cli, disks, 3, True)
    expected = {}

    def verify():
        for path, data in expected.items():
            require(path.read_bytes() == data, ("stream mismatch", path))

    for name, flag in (("direct", os.O_DIRECT), ("buffered", 0)):
        path = point / name
        expected[path] = Random(flag + 47).randbytes(32 * mib)
        with mounted(fs, disks, point, *logs, "--workers", "4", "--kernel-cache") as daemon:
            fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | flag, 0o600)
            try:
                with mmap.mmap(-1, mib) as block:
                    for at in range(0, len(expected[path]), mib):
                        block[:] = expected[path][at:at+mib]
                        require(os.pwrite(fd, block, at) == mib, "short stream write")
                if flag:
                    os.fdatasync(fd)
                else:
                    os.fsync(fd)
            finally:
                os.close(fd)
            daemon.kill()
            daemon.wait(timeout=30)
        with mounted(fs, disks, point, *logs, "--read-only"):
            verify()
    # Drive three independent handles. Replay must cover the O_DSYNC
    # acknowledgements as well as the two explicitly synced files.
    start = Barrier(3)

    def write_file(name, flags, count, width, slots):
        path = point / name
        data = bytearray(slots * width)
        rng = Random(count)
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | flags, 0o600)
        try:
            start.wait(timeout=30)
            with mmap.mmap(-1, width) as block:
                for i in range(count):
                    pos = (i if count == slots else rng.randrange(slots)) * width
                    block[:] = rng.randbytes(width)
                    require(os.pwrite(fd, block, pos) == width, "short mixed write")
                    data[pos:pos+width] = block
            if not flags & os.O_DSYNC:
                os.fdatasync(fd)
        finally:
            os.close(fd)
        return path, data

    with mounted(fs, disks, point, *logs, "--workers", "8") as daemon:
        with ThreadPoolExecutor(max_workers=3) as pool:
            writes = [pool.submit(write_file, "mixed", os.O_DIRECT, 32, mib, 32),
                      pool.submit(write_file, "hot", 0, 512, 4096, 8),
                      pool.submit(write_file, "sync", os.O_DSYNC, 64, 4096, 1)]
            expected.update(job.result() for job in writes)
        daemon.kill()
        daemon.wait(timeout=30)
    with mounted(fs, disks, point, *logs, "--read-only"):
        verify()
    with mounted(fs, disks, point, *logs, "--drain-log", shutdown_timeout=120):
        verify()
    run(cli, "fs", "log-detach", "files", *logs[1::2], *disks)
    run(fs, "check", "files", *disks)
    with mounted(fs, disks, point, "--read-only"):
        verify()
    print("PASS direct, buffered and mixed streams, SIGKILL, replay and detach")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--offline", action="store_true", help="skip the ordinary FUSE mounts")
    parser.add_argument("--space", action="store_true", help="mount large namespaces and fill to statfs")
    parser.add_argument("--extents", action="store_true", help="check logged sparse allocation across restart")
    parser.add_argument("--stream", action="store_true", help="restart after direct and buffered streams")
    parser.add_argument("--backlog", action="store_true", help="wrap, kill and compare random 4 KiB writes")
    args = parser.parse_args()
    if args.backlog:
        if args.offline or args.space or args.extents or args.stream:
            parser.error("--backlog is a separate mounted test")
        with tempfile.TemporaryDirectory(prefix="shorafs-backlog-") as root:
            backlog(args.bindir.resolve(), Path(root))
        return
    if args.stream:
        if args.offline or args.space or args.extents:
            parser.error("--stream is a separate mounted test")
        with tempfile.TemporaryDirectory(prefix="shorafs-stream-") as root:
            stream(args.bindir.resolve(), Path(root))
        return
    if args.extents:
        if args.offline or args.space:
            parser.error("--extents is a separate mounted test")
        with tempfile.TemporaryDirectory(prefix="shorafs-extents-") as root:
            extents(args.bindir.resolve(), Path(root))
        return
    if args.space:
        if args.offline:
            parser.error("--space needs FUSE")
        for ordinary in (False, True):
            with tempfile.TemporaryDirectory(prefix="shorafs-space-") as root:
                space(args.bindir.resolve(), Path(root), ordinary)
        return
    with tempfile.TemporaryDirectory(prefix="shorafs-logged-") as root:
        exercise(args.bindir.resolve(), Path(root), args.offline)


if __name__ == "__main__":
    main()
