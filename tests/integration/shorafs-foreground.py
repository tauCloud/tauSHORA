#!/usr/bin/env python3
"""4 KiB logged foreground bursts. Put temporary members on tmpfs and optionally move the log."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import errno
import json
import mmap
import os
from pathlib import Path
from random import Random
from runpy import run_path
import socket
from statistics import median
from threading import Barrier
from struct import pack, unpack_from
import subprocess
import tempfile
import time
from unittest.mock import patch

from shorafs import mounted, require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
PAGE = 4096
FLAGS = os.O_DIRECT | os.O_RDWR
now = time.monotonic_ns


@contextmanager
def volume(binary, directory, candidate):
    with tempfile.TemporaryDirectory() as tmp, tempfile.TemporaryDirectory(dir=directory) as logs:
        cli = binary / "shora"
        members = [Path(tmp) / name for name in "abcd"]
        log = Path(logs) / "leg"

        def call(*args):
            subprocess.run(list(map(str, args)), check=True, stdout=subprocess.DEVNULL, timeout=120)

        for path in members:
            call(cli, "native-member-create", path, 64, 16, 256, 4096)
        call(cli, "native-array-create", "raid10", "test", 8, "--format", 9, *members)
        call(cli, "native-volume-create", "files", 6, *members)
        call(binary / "shorafs", "mkfs", "files", "--format", 3, "--metadata-pages", 32768, *members)
        size = 128 << 20
        if candidate:
            call(cli, "fs", "log-create", "--preallocate", log, size)
        else:
            # Give the old daemon the same mapped and already written extents.
            call(cli, "fs", "log-create", log, size)
            with log.open("r+b", buffering=0) as f:
                os.posix_fallocate(f.fileno(), 8192, size)
                zero = bytes(1 << 20)
                for start in range(8192, size + 8192, len(zero)):
                    require(os.pwrite(f.fileno(), zero, start) == len(zero), "short initialization")
                os.fsync(f.fileno())
        call(cli, "fs", "log-bind", "files", "--log-block", 512, "--single", log, *members)
        point = Path(tmp) / "mnt"
        point.mkdir()
        yield members, log, point


def report(name, depth, elapsed, samples, cpu):
    print(name, depth, len(samples), round(1e9 * len(samples) / elapsed, 2),
          round(median(samples)/1000, 2), round(sorted(samples)[len(samples)*99//100]/1000, 2), round(cpu/1000/len(samples), 2), flush=True)


def packets(send, handle, name, depth, positions, pages, requests):
    ino, fh = handle
    read = name.startswith("read")
    pending = {}
    samples = []

    def complete():
        buf = send.receive()
        length, err, seq = unpack_from("IiQ", buf)
        pos, start, sync = pending.pop(seq)
        require(err == (-errno.ENOSYS if name == "null" else 0), (name, err))
        if name == "null":
            require(length == 16, "bad null reply")
        elif read:
            require(buf[16:] == pages[pos], ("wrong page", pos))
        elif sync:
            require(length == 16, "bad FSYNC")
        else:
            require(length == 24 and unpack_from("I", buf, 16)[0] == PAGE, "short WRITE")
            if name == "sync":
                seq = send(20, ino, pack("QII", fh, 1, 0), wait=False)
                if requests is not None:
                    requests[seq] = ("fsync", depth)
                pending[seq] = pos, start, True
                return
        samples.append(now() - start)

    cpu = driver["daemon_clock"](send.pid)
    start_cpu = cpu()
    begin = now()
    for pos in positions:
        while len(pending) == depth:
            complete()
        start = now()
        if name == "null":
            # Same input size as WRITE. libfuse returns ENOSYS without a filesystem callback.
            seq = send(21, ino, pack("II", PAGE, 0) + b"x"*31 + b"\0" + pages[pos], wait=False)
        elif read:
            seq = send(15, ino, pack("QQIIQII", fh, pos*PAGE, PAGE, 0, 0, FLAGS, 0), wait=False)
        else:
            seq = driver["write"](send, handle, pos*PAGE, pages[pos], flags=FLAGS, wait=False)
        pending[seq] = pos, start, False
        if requests is not None:
            requests[seq] = (name, depth)
    while pending:
        complete()
    report(name, depth, now() - begin, samples, cpu() - start_cpu)


def syscalls(fd, pid, name, depth, positions, pages):
    def lane(i):
        samples = []
        with mmap.mmap(-1, PAGE) as buf:
            for pos in positions[i::depth]:
                if name.startswith("read"):
                    start = now()
                    require(os.preadv(fd, [buf], pos*PAGE) == PAGE and buf[:] == pages[pos], ("wrong read", pos))
                else:
                    buf[:] = pages[pos]
                    start = now()
                    require(os.pwrite(fd, buf, pos*PAGE) == PAGE, "short direct write")
                    if name == "sync":
                        os.fdatasync(fd)
                samples.append(now() - start)
        return samples

    cpu = driver["daemon_clock"](pid)
    with ThreadPoolExecutor(depth) as pool:
        start_cpu = cpu()
        begin = now()
        times = [ns for part in pool.map(lane, range(depth)) for ns in part]
        report(name, depth, now() - begin, times, cpu() - start_cpu)


def trial(binary, directory, args):
    rng = Random(47)
    count = args.count
    pages = [pack("Q", i + 1) * (PAGE // 8) for i in range(count)]
    order = list(range(count))
    candidate = binary == args.binary.resolve()
    with volume(binary, directory, candidate) as (members, log, point):
        print("trial", binary.name, "file" if directory else "tmp", flush=True)
        fs = binary / "shorafs_dispatch"
        logs = ("--write-log", log)
        with driver["dispatch"](fs, members, *logs, "--drain-log") as send:
            driver["initialize"](send)
            file = driver["create"](send)
            start = now()
            for i in range(0, count, 32):
                driver["write"](send, file, i*PAGE, bytes(32*PAGE))
            driver["sync"](send, file)
            print("seed_MiB_s", round(count*PAGE*1e9/(now()-start)/(1 << 20), 2), flush=True)
        options = [*logs, "--workers", "32", "--cache-bytes", "0", "--kernel-cache", "--no-open"]
        if not args.no_stats:
            options.append("--request-stats")
        if args.direct and directory and candidate:
            options.append("--log-direct")
        if args.clone_fd and candidate:
            options.append("--clone-fd")
        if args.uring:
            options += ["--fuse-uring-depth", str(args.uring)]
        path = point / "file"
        trace = bytearray()
        requests = {} if args.profile else None

        @contextmanager
        def run(readonly):
            start = now()

            def sample(pid):
                if readonly:
                    print("reopen_ms", round((now() - start)/1e6, 2), flush=True)
                else:
                    high = next(s for s in Path(f"/proc/{pid}/status").read_text().splitlines() if s.startswith("VmHWM:"))
                    print("writable_peak_KiB", high.split()[1], flush=True)

            opts = options + (["--read-only"] if readonly else [])
            if args.mounted:
                with tempfile.TemporaryFile() as stats:
                    with mounted(fs, members, point, *opts, stats=stats, shutdown_timeout=180,
                                 pass_fds=(child.fileno(),) if not readonly else ()) as daemon:
                        fd = os.open(path, os.O_RDONLY | os.O_DIRECT if readonly else FLAGS)
                        try:
                            if readonly:
                                sample(daemon.pid)
                            yield lambda *args: syscalls(fd, daemon.pid, *args, pages), lambda: os.fdatasync(fd)
                            if not readonly:
                                sample(daemon.pid)
                        finally:
                            os.close(fd)
                    stats.seek(0)
                    trace.extend(stats.read())
            else:
                with driver["dispatch"](fs, members, *opts, trace=trace, pass_fds=(child.fileno(),) if not readonly else ()) as send:
                    driver["initialize"](send)
                    ino = unpack_from("Q", send(1, 1, b"file\0"))[0]
                    file = ino, 0
                    if readonly:
                        sample(send.pid)
                    yield (lambda *args: packets(send, file, *args, pages, requests),
                           lambda: driver["sync"](send, file))
                    if not readonly:
                        sample(send.pid)
            if args.uring:
                counters = json.loads(trace.splitlines()[-1])
                for op in (("read",) if readonly else ("read", "write", "sync")):
                    key = f"request_{op}_"
                    print("ring", op, counters[key+"uring"], "of", counters[key+"count"], flush=True)

        # Keep the measured writes above the frozen cut. Release before clean shutdown.
        with tempfile.TemporaryDirectory() as work:
            link = Path(work) / "gate"
            parent, child = socket.socketpair()
            parent.settimeout(60)
            env = dict(SHORAFS_TEST_BARRIER=str(link), SHORAFS_TEST_SOCKET=str(child.fileno()))
            if args.profile:
                env["SHORAFS_DISPATCH_COST"] = "1"
            if args.mounted:
                env["SHORAFS_TEST_MOUNT"] = "1"
            with parent, child, patch.dict(os.environ, env), run(False) as (measure, sync):
                if not args.mounted:
                    for depth in (1, 32):
                        measure("null", depth, order)
                link.symlink_to(members[0])
                measure("warm", 1, order[:64])
                require(parent.recv(1) == b"B", "worker did not reach a member barrier")
                try:
                    for name, n in (("write", count), ("sync", args.syncs), ("read-hit", count)):
                        for depth in (1, 32):
                            rng.shuffle(order)
                            if name in ("write", "sync"):
                                for pos in order[:n]:
                                    pages[pos] = pack("QQ", pos, (100 if name == "sync" else 0) + depth) * (PAGE//16)
                            measure(name, depth, order[:n])
                            sync()
                finally:
                    link.unlink()
                    os.write(parent.fileno(), b"R" * 32)
        def profile():
            if not requests:
                return
            cpu = {}
            for row in trace.decode().splitlines():
                if row.startswith("cpu "):
                    _, seq, ns = row.split()
                    if int(seq) in requests:
                        cpu.setdefault(requests[int(seq)], []).append(int(ns))
            for key, values in cpu.items():
                print("packet_cpu_us", *key, round(median(values)/1000, 2), flush=True)
            requests.clear()

        profile()
        stats = json.loads(trace.splitlines()[-1])
        require(not stats["log_pacing_waits"] and not stats["log_retries"], stats)
        if not args.no_stats:
            print("held_us", *(round(stats["request_"+k+"_hold_ns"]/max(1, stats["request_"+k+"_count"])/1000, 2)
                                for k in ("write", "sync", "read")), "pages_installed", stats["log_pages"], flush=True)
        require(stats["log_pages"] == 64, "backlog changed before cold reads")
        env = {"SHORAFS_TEST_MOUNT": "1"} if args.mounted else {}
        if args.profile:
            env["SHORAFS_DISPATCH_COST"] = "1"
        for depth in (1, 32):
            trace.clear()
            with patch.dict(os.environ, env), run(True) as (measure, _):
                rng.shuffle(order)
                measure("read-reopen", depth, order)
            profile()


def concurrent_sync(root, pages):
    # Each lane owns one page in a shared file and one private file.
    ready = Barrier(len(pages), timeout=60)

    def lane(i):
        with mmap.mmap(-1, PAGE) as buf:
            buf[:] = pages[i]
            for name, off in (("shared", i * PAGE), (str(i), 0)):
                fd = os.open(root / name, FLAGS)
                try:
                    ready.wait()
                    require(os.pwrite(fd, buf, off) == PAGE, "short concurrent write")
                    os.fdatasync(fd)
                finally:
                    os.close(fd)

    with ThreadPoolExecutor(max_workers=len(pages)) as clients:
        list(clients.map(lane, range(len(pages))))


def seed_sync(send, count):
    shared = driver["create"](send, b"shared")
    for i in range(count):
        driver["write"](send, shared, i * PAGE, bytes(PAGE))
        driver["write"](send, driver["create"](send, str(i).encode()), 0, bytes(PAGE))


def mounted_recovery(binary, args):
    opts = ["--workers", "32", "--kernel-cache", "--no-open", "--cache-bytes", "0"]
    if args.clone_fd:
        opts.append("--clone-fd")
    if args.uring:
        opts.extend(["--fuse-uring-depth", str(args.uring)])
    pages = [bytes([i + 1]) * PAGE for i in range(32)]
    for legs in (1, 2):
        for unit in (512, 4096):
            with driver["volume"](binary, legs=legs, log_block=unit) as (mount, member, detach):
                with mount("--drain-log") as send:
                    file = driver["create"](send)
                    driver["write"](send, file, 0, bytes(2 * PAGE))
                    seed_sync(send, len(pages))
                path = member.parent / "mnt" / "file"
                content = Random(unit + legs).randbytes(2 * PAGE)
                with mount(*opts, "--parallel-reads", kernel=True) as daemon, mmap.mmap(-1, PAGE) as data:
                    fd = os.open(path, FLAGS)
                    try:
                        for off in (PAGE, 0):
                            data[:] = content[off:off+PAGE]
                            require(os.pwrite(fd, data, off) == PAGE, "short mounted write")
                            os.fdatasync(fd)
                        concurrent_sync(path.parent, pages)
                        daemon.kill()
                        require(daemon.wait(timeout=30) == -9, "expected daemon loss")
                    finally:
                        try:
                            os.close(fd)
                        except OSError as error:
                            # Closing can issue FLUSH on a disconnected mount.
                            if daemon.returncode != -9 or error.errno not in (errno.ENOTCONN, errno.EIO):
                                raise
                with mount(*opts, "--read-only", kernel=True), mmap.mmap(-1, PAGE) as data:
                    fd = os.open(path, os.O_RDONLY | os.O_DIRECT)
                    try:
                        for off in (0, PAGE, 0):
                            require(os.preadv(fd, [data], off) == PAGE and data[:] == content[off:off+PAGE],
                                    "lost synced data after daemon exit")
                    finally:
                        os.close(fd)
                with mount("--drain-log") as send:
                    driver["compare"](send, driver["opened"](send), content)
                    driver["compare"](send, driver["opened"](send, b"shared"), b"".join(pages))
                    for i, page in enumerate(pages):
                        driver["compare"](send, driver["opened"](send, str(i).encode()), page)
                detach()
                print("PASS mounted fdatasync, daemon loss, replay and detach", legs, unit, flush=True)


def regression(binary):
    for legs in (1, 2):
        for unit in (512, 4096):
            with driver["volume"](binary, legs=legs, log_block=unit) as (mount, member, detach):
                old, new = b"x" * PAGE, b"y" * PAGE
                flags = FLAGS | os.O_DSYNC
                with mount("--drain-log") as send:
                    driver["create"](send)
                trace = bytearray()
                with patch.dict(os.environ, SHORAFS_TRACE_TRANSFERS="1"), mount(trace=trace) as send:
                    handle = driver["opened"](send, flags=flags)
                    driver["write"](send, handle, 0, old, flags=flags)
                    driver["write"](send, handle, PAGE, old, flags=flags)
                    driver["sync"](send, handle)
                for i in range(legs):
                    leg = member.with_name(f"write-log-{i}")
                    calls = [line.split()[3:] for line in trace.decode().splitlines()
                             if line.startswith("transfer ") and int(line.split()[2]) == leg.stat().st_ino]
                    # No old head probes, body or head comparisons, or write for a covered sync.
                    last = next(j for j, call in enumerate(calls) if call[0] in ("W", "D"))
                    calls = calls[last:]
                    expected = ([PAGE + unit, 2 * unit] if unit == 512 else [PAGE + unit, unit, unit]) * 2
                    require([int(call[2]) for call in calls] == expected and all(c[0] == "D" for c in calls), calls)
                parent, child = socket.socketpair()
                parent.settimeout(10)
                link = member.with_name("gate")
                env = dict(SHORAFS_TEST_LOG_READ=str(link), SHORAFS_TEST_SOCKET=str(child.fileno()))
                with parent, child, patch.dict(os.environ, env), mount(
                        "--workers", "4", crash=True, pass_fds=(child.fileno(),)) as send:
                    handle = driver["opened"](send, flags=flags)
                    link.symlink_to(member.with_name("write-log-0"))
                    seq = send(15, handle[0], pack("QQIIQII", handle[1], 0, PAGE, 0, 0, flags, 0), wait=False)
                    require(parent.recv(1) == b"B", "missing held log fetch")
                    link.unlink()
                    driver["write"](send, handle, 0, new, flags=flags)
                    require(driver["read"](send, handle, 0, PAGE) == new, "missed concurrent overwrite")
                    os.write(parent.fileno(), b"R")
                    buf = send.receive()
                    require(unpack_from("=iQ", buf, 4) == (0, seq) and buf[16:] == new, "stale log completion")
                with mount("--drain-log") as send:
                    driver["compare"](send, driver["opened"](send), new + old)
                detach()
                print("PASS range sync, held log read, daemon loss and detach", legs, unit, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--profile", action="store_true")
    parser.add_argument("--no-stats", action="store_true")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--before", type=Path)
    parser.add_argument("--disk", type=Path)
    parser.add_argument("--direct", action="store_true", help="use --log-direct on the candidate disk file")
    parser.add_argument("--count", type=int, default=1536)
    parser.add_argument("--syncs", type=int, default=128)
    parser.add_argument("--runs", type=int, default=1)
    parser.add_argument("--mounted", action="store_true")
    parser.add_argument("--clone-fd", action="store_true")
    parser.add_argument("--uring", type=int)
    args = parser.parse_args()
    require(128 <= args.count <= 4096 and args.count % 32 == 0 and 32 <= args.syncs <= args.count, "invalid counts")
    require(64 + 2*(args.count + args.syncs) <= 4094, "keep the full burst in the image cache")
    require(not (args.no_stats and args.uring), "ring verification needs statistics")
    require(not (args.profile and args.mounted), "packet profiling requires pipes")
    require(args.runs > 0 and not (args.uring and args.clone_fd), "invalid runs or transport")
    require(not args.direct or args.disk, "--direct needs a directory for disk trials")
    require(args.mounted or not (args.uring or args.clone_fd), "transport options need --mounted")
    if args.check:
        require(not (args.disk or args.before or args.profile), "--check uses disposable log fixtures")
        if args.mounted:
            mounted_recovery(args.binary.resolve(), args)
        else:
            regression(args.binary.resolve())
        raise SystemExit
    print("case depth operations iops p50_us p99_us daemon_cpu_us", flush=True)
    for i in range(args.runs):
        for target in ([None, args.disk] if args.disk else [None]):
            pair = [args.before, args.binary] if args.before else [args.binary]
            for exe in pair[::(-1 if i % 2 else 1)]:
                trial(exe.resolve(), target, args)
