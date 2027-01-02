#!/usr/bin/env python3
"""Mounted worker, reopen and same-inode direct-write comparisons on disposable files."""
import argparse
import errno
import json
import mmap
import os
from pathlib import Path
from runpy import run_path
import subprocess
from tempfile import TemporaryFile
import time

from shorafs import require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
PAGE = 4096
DIRECT = os.O_RDWR | os.O_DIRECT
MODES = {"no-open": ["--no-open"], "open": [], "parallel": ["--parallel-direct-writes"]}
# name, depth, jobs, fdatasync
CASES = [("w1", 1, 1, 0), ("w32", 32, 1, 0), ("threads", 1, 32, 0),
         ("s1", 1, 1, 1), ("s32", 32, 1, 1), ("sync-threads", 1, 32, 1)]
RATES = [("w1-1k", 1, 1, 0), ("w1-10k", 1, 1, 0), ("w1", 1, 1, 0), ("w32", 32, 1, 0), ("w8x4", 4, 8, 0),
         ("70r30w", 32, 1, 0), ("r1", 1, 1, 0), ("r32", 32, 1, 0)]


def handles(path):
    def switch(flags):
        # RELEASE may reach userspace after close returns.
        for _ in range(500):
            try:
                return os.open(path, flags)
            except OSError as e:
                if e.errno != errno.EBUSY:
                    raise
                time.sleep(.01)
        raise RuntimeError("previous handle did not retire")

    def busy(flags):
        try:
            os.close(os.open(path, flags))
        except OSError as e:
            require(e.errno == errno.EBUSY, e)
            return
        raise RuntimeError("conflicting descriptor accepted")

    cached = switch(os.O_RDWR)
    mapping = mmap.mmap(cached, PAGE, flags=mmap.MAP_SHARED)
    os.close(cached)
    with mapping:
        mapping[:] = b"x" * PAGE
        mapping.flush()
        busy(DIRECT)
    fd = switch(DIRECT)
    try:
        busy(os.O_RDONLY)
        try:
            mmap.mmap(fd, PAGE, flags=mmap.MAP_SHARED).close()
        except OSError as e:
            require(e.errno == errno.ENODEV, e)
        else:
            raise RuntimeError("shared direct mapping accepted")
        with mmap.mmap(-1, PAGE) as page:
            require(os.preadv(fd, [page], 0) == PAGE and page[:] == b"x" * PAGE, "mapped write lost")
            page[:] = b"y" * PAGE
            require(os.pwrite(fd, page, 0) == PAGE, "short direct write")
            os.fdatasync(fd)
    finally:
        os.close(fd)
    fd = switch(os.O_RDONLY)
    try:
        require(os.read(fd, PAGE) == b"y" * PAGE, "cached reopen saw stale data")
    finally:
        os.close(fd)
    print("PASS mapping exclusion and cached/direct transitions", flush=True)


def fio(path, case, args, pid):
    name, depth, jobs, sync = case
    engine = "libaio" if jobs == 1 or args.rate else "psync"
    mode = "randrw" if name == "70r30w" else "randread" if name.startswith("r") else "randwrite"
    if mode != "randwrite":
        # Direct page writes on this same mount. Allow real installation
        # before and during the probe, and report clean image hits at exit.
        with open(path, "r+b", buffering=0, opener=lambda p, f: os.open(p, f | os.O_DIRECT)) as f, mmap.mmap(-1, PAGE) as data:
            for i in range(args.size_mib * 256):
                data[:] = bytes([1 + i % 251]) * PAGE
                require(os.pwrite(f.fileno(), data, i*PAGE) == PAGE, "short seed")
            os.fdatasync(f.fileno())
    duration = [f"--io_size={128 // jobs}M"] if args.rate else ["--time_based", f"--runtime={args.seconds}"]
    if name in ("w1-1k", "w1-10k"):
        target = 1000 if name == "w1-1k" else 10000
        duration = ["--time_based", f"--runtime={args.seconds}", f"--rate_iops={target}"]
    command = ["fio", "--output-format=json", "--name=" + name, "--filename=" + str(path),
               "--direct=1", "--rw=" + mode, "--rwmixread=70", "--bs=4k", *duration, "--norandommap",
               "--group_reporting", "--allow_file_create=0", f"--size={args.size_mib}M",
               f"--ioengine={engine}", f"--iodepth={depth}",
               f"--numjobs={jobs}", f"--fdatasync={sync}"]
    cpu = driver["daemon_clock"](pid)
    user_clock = driver["daemon_user_clock"](pid)
    user = user_clock()
    start = cpu()
    result = subprocess.run(command, capture_output=True, text=True, timeout=120 + args.seconds)
    elapsed = cpu() - start
    user = user_clock() - user
    require(not result.returncode, result.stdout + result.stderr)
    row = json.loads(result.stdout[result.stdout.index("{"):])["jobs"][0]
    read, write = row["read"], row["write"]
    require(not row["error"] and (mode == "randread" or write["total_ios"] > 0)
            and (mode == "randwrite" or read["total_ios"] > 0), row)
    # fio 3.36 reports zero sync.total_ios even with populated latencies.
    sync_latency = row["sync"]["lat_ns"]
    if sync:
        require(sync_latency["N"] > 0, "fio did not issue syncs")
    sync_p50 = round(sync_latency["percentile"]["50.000000"] / 1000, 1) if sync else "-"
    def latency(op, percentile):
        return round(op["clat_ns"]["percentile"][f"{percentile:.6f}"] / 1000, 1) if op["total_ios"] else "-"

    total = read["total_ios"] + write["total_ios"]
    return (round(read["iops"] + write["iops"]), latency(read, 50), latency(read, 99), latency(write, 50), sync_p50,
            f"{sync_latency['N']}/{write['total_ios']}", round(user/total/1000, 2),
            round(elapsed/total/1000, 2), round(elapsed / (row["job_runtime"] * 10000), 1))


def run(args):
    binary = args.binary.resolve()
    modes = args.modes.split(",")
    workers = [int(n) for n in args.workers.split(",")]
    cases = [case for case in (RATES if args.rate else CASES) if not args.cases or case[0] in args.cases.split(",")]
    require(cases and set(modes) <= MODES.keys(), "unknown cases or mode")
    require(1 <= args.size_mib <= 512 and args.seconds > 0 and args.runs > 0, "invalid size or run length")
    transport = ["--fuse-uring-depth", str(args.uring)] if args.uring else []
    if args.classic:
        transport = ["--classic-loop"]
    if args.rate:
        transport.append("--parallel-reads")
    if args.receivers:
        transport.extend(["--log-receivers", str(args.receivers)])
    with driver["volume"](binary, legs=1, size=(4 if args.rate else 2) << 30, large=True, dirty=True) as (mount, member, _):
        with mount("--drain-log") as send:
            file = driver["create"](send)
            for i in range(args.size_mib):
                driver["write"](send, file, i << 20, bytes(1 << 20))
        path = member.parent / "mnt" / "file"
        if "parallel" in modes:
            with mount("--kernel-cache", *MODES["parallel"], "--workers", "4", "--drain-log",
                       *transport, kernel=True, shutdown_timeout=180):
                handles(path)
        print("run workers mode case iops read_p50_us read_p99_us write_p50_us sync_p50_us syncs/writes daemon_user_us "
              "daemon_cpu_us core_pct open_close_us pacing_waits retries installed_hits log_hits misses rejected "
              "ring_reads/total ring_writes/total",
              flush=True)
        order = [(w, mode, case) for w in workers for case in cases for mode in modes]
        for i in range(args.runs):
            for w, mode, case in order[::(-1 if i % 2 else 1)]:
                # Drain between cells. Flag any interval that reached pacing.
                with TemporaryFile() as stats:
                    with mount("--kernel-cache", *MODES[mode], "--workers", str(w), "--drain-log",
                               *transport, kernel=True, stats=stats, shutdown_timeout=180) as daemon:
                        os.close(os.open(path, DIRECT))
                        start = time.perf_counter_ns()
                        for _ in range(1000):
                            os.close(os.open(path, DIRECT))
                        cost = (time.perf_counter_ns() - start) / 1e6
                        result = fio(path, case, args, daemon.pid)
                    stats.seek(0)
                    report = json.loads(stats.read().splitlines()[-1])
                ring = [f"{report['request_'+op+'_uring']}/{report['request_'+op+'_count']}"
                        if args.uring else "-" for op in ("read", "write")]
                print(i + 1, w, mode, case[0], *result, round(cost, 2),
                      report["log_pacing_waits"], report["log_retries"], report.get("log_installed_hits", "-"),
                      report.get("log_installed_log_hits", "-"), report.get("log_installed_misses", "-"),
                      report.get("log_installed_rejected", "-"), *ring, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--workers", default="32")
    parser.add_argument("--modes", default="no-open,open,parallel")
    parser.add_argument("--cases", help="comma-separated " + ",".join(c[0] for c in CASES))
    parser.add_argument("--runs", type=int, default=1)
    parser.add_argument("--size-mib", type=int, default=512)
    parser.add_argument("--seconds", type=int, default=3)
    parser.add_argument("--rate", action="store_true", help="scheduled writes and 128 MiB libaio probes on a 4 GiB log")
    loop = parser.add_mutually_exclusive_group()
    loop.add_argument("--receivers", type=int, choices=(1, 2))
    loop.add_argument("--classic", action="store_true")
    loop.add_argument("--uring", type=int)
    run(parser.parse_args())
