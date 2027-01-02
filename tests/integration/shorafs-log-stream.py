#!/usr/bin/env python3
"""QD16 streams and concurrent O_DSYNC on disposable RAID10 file members."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from itertools import count
import json
import mmap
import os
from pathlib import Path
from random import Random
import subprocess
import tempfile
from threading import Barrier, Event
from time import monotonic_ns, sleep

from shorafs import bind_log, mounted, require

MIB = 1 << 20
DEPTH = 16


def percentiles(samples):
    samples.sort()
    return " ".join(f"{samples[(len(samples)*p-1)//100]/1e6:.3f}" for p in (50, 99, 100))


def pattern(index, width):
    return (index + 1).to_bytes(4, "little") * (width // 4)


def stream(point, name, size, rewrite=False):
    mixed = name == "mixed"
    sequence = name in ("clean", "churn", "random")
    finished = count(1)
    first = []
    flags = os.O_WRONLY if rewrite else os.O_WRONLY | os.O_CREAT | os.O_EXCL
    start = Barrier(DEPTH + 1)
    stop = Event()
    offsets = count()
    with ExitStack() as stack:
        fd = os.open(point / name, flags | (0 if name == "buffered" else os.O_DIRECT), 0o600)
        stack.callback(os.close, fd)
        if mixed:
            side = os.open(point / "sync", flags | os.O_DSYNC, 0o600)
            stack.callback(os.close, side)

        if name == "random":
            side = os.open(point / "side", flags | os.O_DIRECT, 0o600)
            stack.callback(os.close, side)

        def writer():
            samples = []
            with mmap.mmap(-1, MIB) as data:
                start.wait(timeout=30)
                while (i := next(offsets)) < size:
                    data[:] = pattern(i + (size if rewrite else 0), MIB)
                    begin = monotonic_ns()
                    require(os.pwrite(fd, data, i*MIB) == MIB, "short stream write")
                    samples.append(monotonic_ns() - begin)
                    if next(finished) == min(size, 1024):
                        first.append(monotonic_ns())
                    if name == "random":
                        data[:4096] = pattern(i, 4096)
                        at = (i * 7919 % (1 << 18)) * 4096
                        require(os.pwrite(side, memoryview(data)[:4096], at) == 4096, "short side write")
            return samples

        def synchronous():
            samples = []
            while not stop.is_set():
                page = pattern(len(samples), 4096)
                begin = monotonic_ns()
                require(os.pwrite(side, page, 0) == len(page), "short O_DSYNC")
                samples.append(monotonic_ns() - begin)
            return samples

        with ThreadPoolExecutor(max_workers=DEPTH+1) as pool:
            jobs = [pool.submit(writer) for _ in range(DEPTH)]
            begin = monotonic_ns()
            start.wait(timeout=30)
            if mixed:
                sync = pool.submit(synchronous)
            try:
                writes = [latency for job in jobs for latency in job.result()]
            finally:
                stop.set()
            sync_start = monotonic_ns()
            if sequence or rewrite:
                os.fsync(fd)
            else:
                os.fdatasync(fd)
            end = monotonic_ns()
            seconds = (end - begin) / 1e9
            require(len(writes) == size, "missing stream writes")
            print(f"{name} {size/seconds:.2f} MiB/s through sync, write p50/p99/max ms {percentiles(writes)}")
            if sequence or rewrite:
                print(f"first {min(size, 1024)} MiB {(first[0]-begin)/1e6:.1f} ms,"
                      f" fsync {(end-sync_start)/1e6:.1f} ms,"
                      f" over 200 ms {sum(t > 200_000_000 for t in writes)}", flush=True)
                return max(writes)
            if mixed:
                waits = sync.result()
                require(waits, "no concurrent sync")
                print(f"O_DSYNC n={len(waits)} p50/p99/max ms {percentiles(waits)}")
                return len(waits)


def verify(point, name, size, rewrite=False, owners=None, patched=False):
    patches = [pattern(2*size + worker, 4096) for worker in range(64)] if owners is not None else []
    with (point / name).open("rb") as src:
        for i in range(size):
            expected = pattern(i + (size if rewrite else 0), MIB)
            if owners is not None:
                expected = bytearray(expected)
                for page, owner in enumerate(owners[i*256:(i+1)*256]):
                    if owner:
                        expected[page*4096:(page+1)*4096] = patches[owner-1]
                if not i and patched:
                    expected[4089:4112] = b"x" * 23
            require(src.read(MIB) == expected, ("wrong stream data", name, i))
        require(not src.read(1), "long stream")


def prepare(bindir, root, size, logged, rewrite=False, fragmented=False, sequence=False, funded=False):
    cli, fs = bindir / "shora", bindir / "shorafs"
    members = [root / name for name in "abcd"]
    zones = max(8, (3*size + 511)//512 + 4)

    def run(*args):
        subprocess.run(list(map(str, args)), check=True, stdout=subprocess.DEVNULL, timeout=180)

    for disk in members:
        run(cli, "native-member-create", disk, 256, zones + 4, 8192 if funded else 4096 if rewrite or sequence else 512, 4096)
    run(cli, "native-array-create", "raid10", "test", zones, "--format", 9, "--stripe-unit-kib", 64, *members)
    run(cli, "native-volume-create", "files", zones, *members)
    arena = 1048576 if funded else 393216 if fragmented else 655360 if rewrite else 65536 if sequence else 8192
    run(fs, "mkfs", "files", "--format", 3, "--metadata-pages", arena, *members)
    return members, bind_log(cli, members, 3, logged, size=4 << 30, legs=1)


def sequence(bindir, root, size, name):
    fs = bindir / "shorafs"
    point = root / "mnt"
    point.mkdir()
    members, logs = prepare(bindir, root, size, True, sequence=True)
    report = root / "stats"
    with (report.open("wb") as output,
          mounted(fs, members, point, *logs, "--workers", "16", "--path-stats",
                  "--kernel-cache", "--parallel-direct-writes", stats=output, shutdown_timeout=300)):
        if name == "churn":
            for i in range(5000):
                path = point / str(i)
                with path.open("xb", buffering=0) as dst:
                    require(dst.write(pattern(i, 4096)) == 4096, "short create")
                    require(os.pwrite(dst.fileno(), pattern(i+1, 4096), 0) == 4096, "short rewrite")
                path.rename(point / f"new{i}")
            for i in range(5000):
                (point / f"new{i}").unlink()
        stream(point, name, size)
        fd = os.open(point / name, os.O_RDONLY | os.O_DIRECT)
        try:
            with mmap.mmap(-1, MIB) as data:
                begin = monotonic_ns()
                for i in range(size):
                    require(os.preadv(fd, [data], i*MIB) == MIB, "short direct read")
                print(f"scan {size*1e9/(monotonic_ns()-begin):.2f} MiB/s", flush=True)
        finally:
            os.close(fd)
    stats, = [json.loads(line) for line in report.read_bytes().splitlines() if line.startswith(b"{")]
    print({k: v for k, v in stats.items() if k.startswith(("request_write", "log_", "path_write"))})
    require(not stats["request_write_errors"] and stats["request_write_count"] >= size, "missing writes")
    with mounted(fs, members, point, *logs, "--read-only", startup_timeout=300, shutdown_timeout=300):
        verify(point, name, size)
        if name == "churn":
            require(not any(point.glob("new*")), "deleted file returned")
        if name == "random":
            with (point / "side").open("rb", buffering=0) as src:
                for i in range(size):
                    at = (i * 7919 % (1 << 18)) * 4096
                    require(os.pread(src.fileno(), 4096, at) == pattern(i, 4096), "lost side write")


def backlog(bindir, root, size, requests, fragmented, group_stop=False):
    fs = bindir / "shorafs"
    point = root / "mnt"
    point.mkdir()
    path = point / "rewrite"
    # One owner per page. Both rounds use disjoint offsets.
    owners = bytearray(size * 256) if group_stop else None
    members, logs = prepare(bindir, root, size, True, rewrite=True, fragmented=fragmented)
    with mounted(fs, members, point, *logs, "--workers", "32", "--drain-log", shutdown_timeout=300):
        stream(point, path.name, size)
        if fragmented:
            (point / "sync").write_bytes(pattern(0, 4096))

    def stats():
        return json.loads(subprocess.check_output([fs, "cache", "stats", path]))

    with mounted(fs, members, point, *logs, "--workers", "32", shutdown_timeout=300):
        with ExitStack() as stack:
            fd = os.open(path, os.O_WRONLY | os.O_DIRECT)
            stack.callback(os.close, fd)
            if fragmented:
                side = os.open(point / "sync", os.O_WRONLY | os.O_DSYNC)
                stack.callback(os.close, side)
            waits = []

            def random_writes(worker):
                with mmap.mmap(-1, 4096) as data:
                    data[:] = pattern(2*size + worker, 4096)
                    pages = size * MIB // 4096
                    # Disjoint random samples across both phases. No
                    # replacement can hide a page from the installer.
                    if fragmented:
                        phase, lane = divmod(worker, 32)
                        rng = Random(47011 + lane)
                        both = rng.sample(range(lane, pages, 32), 2*requests)
                        positions = both[phase*requests:(phase+1)*requests]
                    else:
                        rng = Random(47011 + worker)
                        positions = (rng.randrange(pages) for _ in range(requests))
                    for i, pos in enumerate(positions):
                        offset = pos * 4096
                        require(os.pwrite(fd, data, offset) == 4096, "short random write")
                        if owners is not None:
                            owners[pos] = worker + 1
                        if fragmented and worker % 32 == 0 and i % 256 == 0:
                            value = pattern(len(waits) + 1, 4096)
                            start_sync = monotonic_ns()
                            require(os.pwrite(side, value, 0) == 4096, "short sync write")
                            waits.append(monotonic_ns() - start_sync)
                    if fragmented:
                        require(os.pread(check_fd, 4096, offset) == data[:], "lost random write")

            if fragmented:
                check_fd = os.open(path, os.O_RDONLY)
                stack.callback(os.close, check_fd)
            with ThreadPoolExecutor(max_workers=32) as pool:
                for n, phase in enumerate(("fill", "sustained")):
                    before = stats()
                    start = monotonic_ns()
                    list(pool.map(random_writes, range(n*32, (n+1)*32)))
                    seconds = (monotonic_ns() - start) / 1e9
                    after = stats()
                    pages = after["log_pages"] - before["log_pages"]
                    batches = after["log_batches"] - before["log_batches"]
                    dirty = after["log_dirty_bytes"]
                    occupied = 100*after["log_occupied_bytes"]/after["log_capacity_bytes"]
                    print(f"{phase} {32*requests/seconds:.1f} writes/s, {pages/seconds:.1f} placed pages/s,"
                          f" {pages/max(1, batches):.1f} pages/batch,"
                          f" {dirty/MIB:.1f} MiB dirty, {occupied:.1f}% occupied", flush=True)
            require(dirty > 0 and pages > 0, "missing active backlog")
            if fragmented:
                print(f"O_DSYNC n={len(waits)} p50/p99/max ms {percentiles(waits)}", flush=True)
                if group_stop:
                    # An idle drive takes smaller groups while the log is nearly empty.
                    require(dirty > 16*MIB and pages > 512*batches, "no large group left at shutdown")
                else:
                    require(after["log_pages"] >= 1200000, "short fragmented run")
                    require(batches and pages > 4096*batches, "no sustained grouping of 16 MiB packs")
        if not group_stop:
            longest = stream(point, path.name, size, rewrite=True)
        stop = monotonic_ns()
    unmount = monotonic_ns() - stop
    print(f"unmount {unmount/1e6:.1f} ms", flush=True)
    with mounted(fs, members, point, *logs, "--read-only", shutdown_timeout=180):
        verify(point, path.name, size, rewrite=not group_stop, owners=owners)
        if fragmented:
            require((point / "sync").read_bytes() == pattern(len(waits), 4096), "lost sync write")
    require(not fragmented or unmount < 1_000_000_000, "slow unmount")
    if group_stop:
        # Leave the acknowledged suffix in place for offline validation.
        # A partial overwrite across two old pages must survive conversion
        # to an ordinary volume, including both unchanged ends.
        cli = bindir / "shora"

        def offline(operation):
            subprocess.run([cli, "fs", operation, "files", "--single", logs[1], *members],
                           check=True, timeout=600)

        offline("log-repair")
        with mounted(fs, members, point, *logs, "--drain-log", shutdown_timeout=600):
            with path.open("r+b", buffering=0) as dst:
                require(os.pwrite(dst.fileno(), b"x" * 23, 4089) == 23, "short cross-page write")
                os.fsync(dst.fileno())
            side = point / "temporary"
            side.write_bytes(pattern(31, 16384))
            side.rename(point / "kept")
            with (point / "kept").open("ab", buffering=0) as dst:
                require(dst.write(pattern(32, 65536)) == 65536, "short append")
                dst.truncate(32771)
                os.fsync(dst.fileno())
            side.write_bytes(pattern(33, 16384))
            side.unlink()
        expected = pattern(31, 16384) + pattern(32, 65536)[:16387]
        with mounted(fs, members, point, *logs, "--read-only", shutdown_timeout=180):
            require((point / "kept").read_bytes() == expected and not side.exists(), "lost mixed edit")
        offline("log-repair")
        offline("log-detach")
        with mounted(fs, members, point, "--read-only", shutdown_timeout=180):
            require((point / "kept").read_bytes() == expected and not side.exists(), "lost detached edit")
            verify(point, path.name, size, owners=owners, patched=True)
    else:
        require(longest <= 2_000_000_000, "rewrite stalled behind the backlog")


def writeback(bindir, root, case):
    """One dense file, with a duplicate lane only in the eight-job burst."""
    size = 32768
    lanes, writes = {"burst": (8, 645000), "single": (32, 580000),
                     "stream": (32, 734016), "drain": (32, 786432)}[case]
    fs = bindir / "shorafs"
    point = root / "mnt"
    point.mkdir()
    path = point / "rewrite"
    members, logs = prepare(bindir, root, size, True, rewrite=True, funded=True)
    options = [*logs, "--workers", "32", "--parallel-reads", "--kernel-cache", "--no-open"]
    with mounted(fs, members, point, *options, "--drain-log", shutdown_timeout=900):
        stream(point, path.name, size)

    def stats():
        return json.loads(subprocess.check_output([fs, "cache", "stats", path]))

    owners = bytearray(size * 256)
    report = root / "stats"
    if case == "drain":
        options.append("--drain-log")
    with (report.open("wb") as output,
          mounted(fs, members, point, *options, stats=output, startup_timeout=300, shutdown_timeout=900)):
        fd = os.open(path, os.O_WRONLY | os.O_DIRECT)
        try:
            def scatter(i):
                lane = 0 if case == "burst" and i == 1 else i
                positions = Random(47011 + lane).sample(range(lane, size * 256, lanes), writes // lanes)
                with mmap.mmap(-1, 4096) as data:
                    data[:] = pattern(2*size + lane, 4096)
                    for pos in positions:
                        require(os.pwrite(fd, data, pos * 4096) == 4096, "short scatter")
                        owners[pos] = lane + 1

            begin = monotonic_ns()
            with ThreadPoolExecutor(max_workers=lanes) as pool:
                list(pool.map(scatter, range(lanes)))
            os.fsync(fd)
        finally:
            os.close(fd)
        start = monotonic_ns()
        before = stats()
        dirty = before["log_dirty_bytes"]
        require(dirty > 16*MIB, "no backlog left to test")
        print(case, writes, "writes", round((start-begin)/1e9, 2), "s", dirty//MIB, "MiB dirty", flush=True)
        if case == "stream":
            stream(point, path.name, size, rewrite=True)
            after = stats()
            require(after["log_pages"] - before["log_pages"] < dirty // 8192, "placed most of the overlap")
        elif case != "drain":
            while stats()["log_dirty_bytes"]:
                require(monotonic_ns() - start < 900_000_000_000, "idle drain timed out")
                sleep(.5)
        stop = monotonic_ns()
    end = monotonic_ns()
    lines = report.read_bytes().splitlines()
    for line in lines:
        if line.startswith((b"log turn ", b"log wait ", b"shorafs: draining")):
            print(line.decode())
    final, = [json.loads(line) for line in lines if line.startswith(b"{")]
    print("service_s", (stop-start)/1e9, "unmount_s", (end-stop)/1e9,
          {k: v for k, v in final.items() if k.startswith("log_")}, flush=True)
    require(not final["log_dirty_bytes"], "backlog survived")
    if case != "stream":
        turns = final["log_turn_sizes"]
        require(turns["64"] < 100 and turns["16384"] + turns["8192"], "no wide retirement")
    with mounted(fs, members, point, *logs, "--read-only", startup_timeout=600, shutdown_timeout=300):
        verify(point, path.name, size, rewrite=case == "stream", owners=None if case == "stream" else owners)


def exercise(bindir, root, size, logged):
    fs = bindir / "shorafs"
    point = root / "mnt"
    point.mkdir()
    members, logs = prepare(bindir, root, size, logged)
    options = logs or ["--pipeline-writes", "--stage", root / "stage", str(64*MIB),
                       "--append-window-mib", "8", "--defer-band-close"]
    print("log" if logged else "stage", flush=True)
    with mounted(fs, members, point, *options, "--kernel-cache", "--workers", "32",
                 "--parallel-reads", shutdown_timeout=300):
        for name in ("direct", "buffered", "mixed"):
            syncs = stream(point, name, size)
    with mounted(fs, members, point, *logs, "--read-only", shutdown_timeout=180):
        for name in ("direct", "buffered", "mixed"):
            verify(point, name, size)
        require((point / "sync").read_bytes() == pattern(syncs - 1, 4096), "lost O_DSYNC")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--mib", type=int, default=512)
    parser.add_argument("--writeback", choices=("burst", "single", "stream", "drain"),
                        help="32 GiB dense overwrite with a 4 GiB log and a fully funded arena")
    parser.add_argument("--sequence", choices=("clean", "churn", "random"),
                        help="one direct stream, final fsync, direct scan and remount on a single log")
    parser.add_argument("--rewrite", type=int, metavar="WRITES_PER_WORKER",
                        help="two rounds of 32 random writers, then overwrite the same file at QD16")
    parser.add_argument("--fragmented", action="store_true",
                        help="use 393216 metadata pages and distinct random offsets with concurrent O_DSYNC")
    parser.add_argument("--group-stop", action="store_true",
                        help="unmount with grouped overwrites outstanding and check every page on restart")
    args = parser.parse_args()
    require(64 <= args.mib <= 32768, "expected 64..32768 MiB")
    require(not args.fragmented or (args.mib == 32768 and args.rewrite == 32768),
            "--fragmented needs --mib 32768 --rewrite 32768")
    require(not args.group_stop or (args.rewrite and not args.fragmented and args.rewrite <= 4*args.mib),
            "--group-stop needs --rewrite with disjoint samples and excludes --fragmented")
    if args.writeback:
        require(not args.sequence and not args.rewrite, "--writeback runs a separate workload")
        with tempfile.TemporaryDirectory(prefix="shorafs-writeback-") as tmp:
            writeback(args.bindir.resolve(), Path(tmp), args.writeback)
    elif args.sequence:
        require(args.rewrite is None, "--sequence excludes --rewrite")
        with tempfile.TemporaryDirectory(prefix="shorafs-stream-") as tmp:
            sequence(args.bindir.resolve(), Path(tmp), args.mib, args.sequence)
    elif args.rewrite is not None:
        require(args.rewrite > 0 and args.mib >= 4096, "expected a positive count and at least 4096 MiB")
        with tempfile.TemporaryDirectory(prefix="shorafs-stream-") as tmp:
            backlog(args.bindir.resolve(), Path(tmp), args.mib, args.rewrite,
                    args.fragmented or args.group_stop, args.group_stop)
    else:
        for logged in (False, True):
            with tempfile.TemporaryDirectory(prefix="shorafs-stream-") as tmp:
                exercise(args.bindir.resolve(), Path(tmp), args.mib, logged)
    print("PASS QD16 write, sync and remount")
