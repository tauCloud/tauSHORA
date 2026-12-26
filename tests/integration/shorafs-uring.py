#!/usr/bin/env python3
"""Check the actual FUSE transport on disposable file members. Never change kernel settings."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

from shorafs import mounted, require

PAGE = 4096
UNIT = 65536
DEPTH = ["--fuse-uring-depth", "4"]


def check_report(log, expected, operations):
    rows = [json.loads(line) for line in log.read_text().splitlines() if line.startswith("{")]
    require(len(rows) == 1, "missing mount report")
    stats = rows[0]
    if expected == "classic":
        require("fuse_uring_depth" not in stats and not any(k.endswith("_uring") for k in stats),
                "unexpected transport fields on a classic mount")
        return
    require(stats["fuse_uring_depth"] == 4, "wrong requested queue depth")
    for op in ("read", "write", "sync"):
        prefix = "request_" + op + "_"
        calls, rings, worst = (stats[prefix + k] for k in ("count", "uring", "worst_uring"))
        require(0 <= rings <= calls and worst in (0, 1) and worst <= rings, "bad transport counts")
        require(not calls or rings != calls or worst, "inconsistent worst callback")
        require(not any(stats[prefix + k] for k in ("errors", "interrupted", "reply_errors")),
                "failed filesystem request")
        if op in operations:
            require(calls > 0 and (rings > 0) == (expected == "ring"), f"unexpected {op} transport {rings}/{calls}")
        else:
            require(not calls, "unexpected request")
        print(expected, op, f"uring={rings}/{calls}", flush=True)


def run(directory, mode):
    cli, fs = directory / "shora", directory / "shorafs"
    with TemporaryDirectory(prefix="shorafs-uring-") as work:
        root = Path(work)
        point = root / "mount"
        point.mkdir()
        members = [root / f"disk{i}" for i in range(4)]
        stage, path = root / "scratch", point / "payload"
        invalid = [DEPTH * 2, *([DEPTH[0], n] for n in ("0", "33", "-1", "x", "4294967297"))]
        if mode == "unsupported":
            invalid.append(DEPTH)
        for flags in invalid:
            result = subprocess.run([fs, "mount", "files", point, *flags, "--stage", stage, "1048576", *members],
                                    capture_output=True, timeout=15)
            require(result.returncode == 1 and not stage.exists() and not point.is_mount(), "invalid depth")
            if mode == "unsupported":
                require(b"requires libfuse 3.18" in result.stderr, "wrong compatibility error")
            else:
                require(b"expected one --fuse-uring-depth" in result.stderr or
                        b"expected unsigned decimal" in result.stderr, "accepted bad depth before opening members")
        if mode == "unsupported":
            return

        def command(*args):
            subprocess.run(args, check=True, stdout=subprocess.DEVNULL)

        for member in members:
            command(cli, "native-member-create", member, "4", "12", "32")
        command(cli, "native-array-create", "raid10", "guest", "9", "--format", "9",
                "--stripe-unit-kib", "64", *members)
        command(cli, "native-volume-create", "files", "8", *members)
        command(fs, "mkfs", "files", "--format", "3", *members)
        flags = [*DEPTH, "--workers", "4", "--fair-requests"]
        data = bytearray(bytes(range(256)) * 16384)
        log = root / "write.log"
        with log.open("xb") as out, mounted(fs, members, point, *flags, "--parallel-reads", "--stage", stage,
                                           "1048576", "--pipeline-writes", stats=out):
            with path.open("w+b", buffering=0) as target:
                fd = target.fileno()
                for i in range(0, len(data), UNIT):
                    require(target.write(data[i:i + UNIT]) == UNIT, "short sequential write")
                os.fdatasync(fd)
                with ThreadPoolExecutor(4) as pool:
                    offsets = range(0, len(data), UNIT)
                    reads = [pool.submit(os.pread, fd, PAGE, i) for i in offsets]
                    for i, read in zip(offsets, reads, strict=True):
                        require(read.result() == data[i:i + PAGE], "bad parallel read")
                    writes = []
                    for i in offsets:
                        data[i:i + PAGE] = bytes([i // UNIT + 1]) * PAGE
                        writes.append(pool.submit(os.pwrite, fd, data[i:i + PAGE], i))
                    require(all(w.result() == PAGE for w in writes), "short staged write")
                os.fsync(fd)
                require(os.pread(fd, PAGE, 0) == data[:PAGE], "wrong staged data")
        check_report(log, mode, {"read", "write", "sync"})
        stage.unlink()
        members.reverse()
        command(fs, "check", "files", *members)
        # Kill a second daemon after its durability boundary. Recovery
        # must be independent of both the transport and the scratch file.
        with (root / "interrupted.log").open("xb") as out, mounted(
                fs, members, point, *DEPTH, "--stage", stage, "1048576", stats=out) as daemon:
            with path.open("r+b", buffering=0) as target:
                data[-PAGE:] = b"x" * PAGE
                require(os.pwrite(target.fileno(), data[-PAGE:], len(data) - PAGE) == PAGE, "short final write")
                os.fdatasync(target.fileno())
            daemon.kill()
            require(daemon.wait(timeout=15) == -9, "daemon did not terminate")
        stage.unlink()
        members.reverse()
        command(fs, "check", "files", *members)
        for name, options in ((mode, flags), ("classic", [])):
            log = root / (name + ".log")
            with log.open("xb") as out, mounted(fs, members, point, "--read-only", "--request-stats", *options,
                                               stats=out):
                require(path.read_bytes() == data, "read-only recovery mismatch without staging")
            check_report(log, name, {"read"})
        print("PASS post-fdatasync daemon loss, scratch loss and cold readback over both paths")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("--expect", choices=("unsupported", "fallback", "ring"), required=True)
    args = parser.parse_args()
    run(args.bin.resolve(strict=True), args.expect)
    print("PASS shoraFS FUSE transport", args.expect)
