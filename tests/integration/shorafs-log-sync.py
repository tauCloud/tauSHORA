#!/usr/bin/env python3
"""Small synchronous writes over dispatch pipes or on an existing test mount."""
import argparse
import json
import mmap
import os
from pathlib import Path
from runpy import run_path
from struct import pack, unpack_from
import subprocess
import tempfile
import time

from shorafs import require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
PAGE = 4096
# Threads, files, fdatasync on every write (1) or every other write (2).
CASES = [(1, 1, 1), (4, 1, 1), (32, 1, 1), (32, 32, 1), (32, 1, 2)]


def report(name, operation, count):
    samples = []
    begin = time.perf_counter_ns()
    for i in range(count):
        start = time.perf_counter_ns()
        operation(i)
        samples.append((time.perf_counter_ns() - start) / 1000)
    rate = count * 1e9 / (time.perf_counter_ns() - begin)
    samples.sort()
    print(name, round(rate), round(samples[count // 2], 2), round(samples[count * 99 // 100], 2), flush=True)


def packets(args, binary):
    print(binary.name, "threads files sync_mode ops/s p50_us p99_us", flush=True)
    client = args.binary.resolve() / "shorafs_stress"
    names = [f"file{i}".encode() for i in range(33)]
    with driver["volume"](binary, legs=args.legs, size=32 << 20, large=True, direct=args.direct) as (mount, _, _):
        with mount("--drain-log") as send:
            for i, name in enumerate(names):
                handle = driver["create"](send, name)
                driver["write"](send, handle, 64 * PAGE, bytes(PAGE if i else 32 * PAGE))
                send(18, handle[0], pack("QIIQ", handle[1], os.O_RDWR, 0, 0))
        with mount("--kernel-cache", "--no-open", "--workers", "32", "--parallel-reads") as send:
            ids = [unpack_from("Q", send(1, 1, name + b"\0"))[0] for name in names]
            require(ids[1:] == list(range(ids[1], ids[1] + 32)), "nonconsecutive inode numbers")
            for jobs, files, sync in CASES:
                ino = ids[int(files > 1)]
                params = [ino, jobs, jobs, args.count, sync, 0, 32 // files, files]
                result = subprocess.run([client, *map(str, params)], stdin=send.pipes[0], stdout=send.pipes[1],
                                        stderr=subprocess.PIPE, text=True, timeout=300)
                require(result.returncode == 0, result.stderr)
                print(jobs, files, sync, result.stderr.strip(), flush=True)
                driver["sync"](send, (ino, 0))

            def append(i):
                driver["write"](send, (ids[0], 0), 96 * PAGE + i * 512, bytes([i % 256]) * 512,
                                flags=os.O_RDWR | os.O_DIRECT)
                driver["sync"](send, (ids[0], 0))

            def create(i):
                handle = driver["create"](send, str(i).encode())
                driver["write"](send, handle, 0, bytes(PAGE))
                driver["sync"](send, handle)
                send(18, handle[0], pack("QIIQ", handle[1], os.O_RDWR, 0, 0))

            report("append512", append, args.count)
            report("create4k", create, args.count)
        with mount("--read-only") as send:
            for i, name in enumerate(names):
                handle = driver["opened"](send, name)
                for pos in range(1 if i else 32):
                    require(driver["read"](send, handle, (64 + pos) * PAGE, PAGE) == bytes([1 + pos]) * PAGE,
                            "lost overwrite")
            handle = driver["opened"](send, names[0])
            for i in range(args.count):
                require(driver["read"](send, handle, 96 * PAGE + i * 512, 512) == bytes([i % 256]) * 512,
                        "lost append")
                driver["compare"](send, driver["opened"](send, str(i).encode()), bytes(PAGE))


def mounted(args, root):
    # Use fresh files only. Keep total data near the single-file size.
    for files in (1, 32):
        paths = [root / str(i) for i in range(files)]
        size = args.size_mib // files
        with mmap.mmap(-1, 1 << 20) as data:
            for path in paths:
                with path.open("xb", buffering=0) as fp:
                    for _ in range(size):
                        require(fp.write(data) == len(data), "short seed")
                    os.fsync(fp)
        for jobs, nfiles, sync in CASES:
            if nfiles != files:
                continue
            command = ["fio", "--output-format=json", "--ioengine=libaio", "--thread", "--direct=1",
                       "--iodepth=1", "--rw=randwrite", "--bs=4k", "--norandommap", "--time_based",
                       "--allow_file_create=0", f"--runtime={args.seconds}", f"--size={size}M"]
            for i in range(jobs):
                command += [f"--name=w{i}", f"--filename={paths[i % files]}", f"--fdatasync={int(i % sync == 0)}"]
            out = subprocess.check_output(command, text=True)
            rows = json.loads(out[out.index("{"):])["jobs"]
            require(len(rows) == jobs and not any(row["error"] for row in rows), "fio job failed")
            for i, row in enumerate(rows):
                writes = row["write"]["total_ios"]
                samples = row["sync"]["lat_ns"]["N"]
                require(writes and (abs(samples - writes) <= 1 and samples if i % sync == 0 else not samples),
                        ("unexpected sync count", i, samples, writes))
            for offset in range(sync):
                part = rows[offset::sync]
                p99 = max(row["sync"]["lat_ns"]["percentile"]["99.000000"] for row in part) / 1000 if not offset else "-"
                print(jobs, files, "plain" if offset else "sync", "ops/s", round(sum(r["write"]["iops"] for r in part)),
                      "worst_job_sync_p99_us", p99, flush=True)
        for path in paths:
            path.unlink()
    fd = os.open(root / "append", os.O_CREAT | os.O_EXCL | os.O_WRONLY | os.O_DIRECT, 0o600)
    try:
        with mmap.mmap(-1, PAGE) as data:
            def append(i):
                require(os.write(fd, memoryview(data)[:512]) == 512, "short append")
                os.fsync(fd)

            report("append512", append, args.count)
    finally:
        os.close(fd)

    def create(i):
        with (root / str(i)).open("xb", buffering=0) as fp:
            require(fp.write(bytes(PAGE)) == PAGE, "short create")
            os.fsync(fp)

    report("create4k", create, args.count)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--before", type=Path, help="old daemon directory, use the current stress client for both")
    mode.add_argument("--mount", type=Path, help="existing disposable shoraFS mount for fio")
    parser.add_argument("--direct", action="store_true", help="preallocate dispatch logs and use direct log I/O")
    parser.add_argument("--legs", type=int, choices=[1, 2], default=1)
    parser.add_argument("--count", type=int, default=128)
    parser.add_argument("--seconds", type=int, default=30)
    parser.add_argument("--size-mib", type=int, default=32768)
    args = parser.parse_args()
    require(args.count > 0 and args.count % 32 == 0 and args.size_mib >= 32, "invalid count or size")
    if args.mount:
        require(args.mount.is_mount(), "expected mounted directory")
        with tempfile.TemporaryDirectory(dir=args.mount) as tmp:
            mounted(args, Path(tmp))
    else:
        if args.before:
            packets(args, args.before.resolve())
        packets(args, args.binary.resolve())
