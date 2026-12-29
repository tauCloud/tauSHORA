#!/usr/bin/env python3
"""Exercise FIFO admission with libfuse and fresh regular-file members only."""
import argparse
import concurrent.futures
import json
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import tempfile
import time


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def unmount(point, lazy=False):
    if os.geteuid():
        command = ["fusermount3", "-uz" if lazy else "-u", point]
    else:
        command = ["umount", *(["-l"] if lazy else []), point]
    subprocess.run(command, check=True, timeout=30)


def interrupt_reader(daemon, path):
    # Stop the daemon only after the reader has opened its descriptor.
    # Kill the caller with a read outstanding, then let the mount drain
    # both that request and the mandatory release. The kernel may discard
    # the request before delivery. Queue cancellation is also unit tested.
    code = """
import os, sys
with open(sys.argv[1], 'rb', buffering=0) as f:
    print('ready', flush=True)
    sys.stdin.buffer.read(1)
    os.pread(f.fileno(), 1048576, 0)
"""
    p = subprocess.Popen([sys.executable, "-c", code, path],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    try:
        require(select.select([p.stdout], [], [], 30)[0] and p.stdout.readline() == b"ready\n",
                "reader did not open the file")
        daemon.send_signal(signal.SIGSTOP)
        try:
            p.stdin.write(b"r")
            p.stdin.flush()
            time.sleep(.1)
            require(p.poll() is None, "reader was not blocked")
            p.kill()
        finally:
            daemon.send_signal(signal.SIGCONT)
        require(p.wait(timeout=30) == -signal.SIGKILL, "interrupted reader did not exit")
    finally:
        if p.poll() is None:
            p.kill()
            p.wait(timeout=30)
        p.stdin.close()
        p.stdout.close()


def validate_stats(stats, kind, fair, profiled):
    def metric(name):
        return stats[f"request_{kind}_{name}"]

    for key in ("", "worst_"):
        require(metric(key + "wait_ns") == sum(metric(key + part + "_ns")
                                               for part in ("queue", "lock", "enroll")),
                f"{kind} admission breakdown is inconsistent")
    require(metric("total_max_ns") == metric("worst_wait_ns") + metric("worst_hold_ns"),
            f"{kind} worst callback mixes samples")
    for part in ("wait", "hold"):
        require(metric(part + "_ns") >= metric(part + "_max_ns") >= metric("worst_" + part + "_ns"),
                f"invalid {kind} maximum {part}")
        require(metric("count") >= metric("total_1s") >= metric(part + "_1s"),
                f"invalid {kind} slow count")
    require(metric("count") >= metric("errors") >= metric("interrupted"),
            f"invalid {kind} errors")
    require(metric("reply_errors") <= metric("count"), f"invalid {kind} reply errors")
    if not fair:
        require(metric("queue_ns") == 0, "FIFO time recorded without FIFO")
    if kind == "read":
        require(metric("enroll_ns") == 0, "read waited for write enrollment")
    if profiled:
        phases = ("publish", "read", "submit", "progress", "install", "close", "durable", "checkpoint")
        total = [metric(f"path_{p}_ns") for p in phases]
        worst = [metric(f"worst_path_{p}_ns") for p in phases]
        require(all(0 <= w <= t for w, t in zip(worst, total)), f"{kind} path counters lost a sample")
        require(sum(worst) <= metric("worst_hold_ns")
                and sum(total) - sum(worst) <= metric("hold_ns") - metric("worst_hold_ns"),
                f"{kind} overlapping path timers")
        require(0 <= metric("worst_intervening") <= metric("intervening"), f"{kind} lost guard acquisitions")
    else:
        require(f"request_{kind}_intervening" not in stats and f"request_{kind}_path_read_ns" not in stats,
                "path timing enabled by default")


def run(directory, prepare_only, layout="raid10"):
    cli = directory / "shora"
    fs = directory / "shorafs"
    with tempfile.TemporaryDirectory(prefix="shorafs-fair-") as tmp:
        root = Path(tmp)
        point = root / "mnt"
        point.mkdir()
        members = [root / f"member-{i}" for i in range(4)]

        def call(*args):
            subprocess.run(args, check=True, timeout=90, stdout=subprocess.DEVNULL)

        for disk in members:
            call(cli, "native-member-create", disk, "4", "12", "32", "4096")
        call(cli, "native-array-create", layout, "experiment", "8",
             "--format", "9", "--stripe-unit-kib", "64", *members)
        call(cli, "native-volume-create", "files", "8", *members)
        call(fs, "mkfs", "files", "--format", "3", *members)
        fair = "--fair-requests"
        for flags in ([fair], ["--workers", "1", fair], [fair, "--workers", "4", fair]):
            result = subprocess.run([fs, "mount", "files", point, *flags, *members],
                                    capture_output=True, timeout=15)
            require(result.returncode == 1 and fair.encode() in result.stderr and not point.is_mount(),
                    "invalid fair admission option accepted")
        adaptive = "--adaptive-requests"
        for flags in ([adaptive], ["--workers", "4", adaptive, adaptive],
                      ["--workers", "4", adaptive, fair], ["--workers", "4", fair, adaptive]):
            result = subprocess.run([fs, "mount", "files", point, *flags, *members],
                                    capture_output=True, timeout=15)
            require(result.returncode == 1 and adaptive.encode() in result.stderr and not point.is_mount(),
                    "invalid adaptive admission option accepted")
        metrics = "--request-stats"
        profile = "--path-stats"
        for args in (["mount", "files", point, metrics, metrics], ["check", "files", metrics],
                     ["mount", "files", point, metrics, profile], ["check", "files", profile]):
            result = subprocess.run([fs, *args, *members], capture_output=True, timeout=15)
            require(result.returncode == 1 and not point.is_mount(), "invalid request stats option accepted")
        call(fs, "check", "files", *members)
        if prepare_only:
            print("PASS fair admission CLI and fresh v9 / Format 3 preparation", layout)
            return

        mib = 1 << 20
        blocks = [bytes([i]) * mib for i in range(8)]
        path = point / "data"
        for phase, args in enumerate(([fair, "--workers", "4", "--pipeline-writes", metrics, "--trace-requests"],
                                      ["--workers", "4"],
                                      ["--workers", "4", fair, "--read-only", profile],
                                      ["--workers", "4", metrics],
                                      ["--workers", "4", adaptive, profile])):
            log = root / f"log-{phase}"
            trace = root / f"trace-{phase}"
            with log.open("xb") as err, trace.open("xb") as out:
                daemon = subprocess.Popen([fs, "mount", "files", point, *args, *members],
                                          stderr=err, stdout=out)
                try:
                    for _ in range(600):
                        if point.is_mount():
                            break
                        require(daemon.poll() is None, "mount failed: " + log.read_text())
                        time.sleep(.05)
                    require(point.is_mount(), "mount timeout")
                    if not phase:
                        with path.open("xb", buffering=0) as f:
                            for block in blocks:
                                require(f.write(block) == mib, "short append")
                            os.fsync(f.fileno())
                        interrupt_reader(daemon, path)
                    with path.open("rb", buffering=0) as f:
                        def read(i):
                            at = i % len(blocks)
                            require(os.pread(f.fileno(), mib, at * mib) == blocks[at], "bad concurrent read")

                        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as clients:
                            jobs = [clients.submit(read, i) for i in range(32)]
                            if phase == 2:
                                # Detach under load. Existing descriptors keep
                                # the mount alive until the final release.
                                unmount(point, lazy=True)
                            try:
                                for job in jobs:
                                    job.result(timeout=60)
                            except BaseException:
                                daemon.kill()
                                raise
                    if phase != 2:
                        unmount(point)
                    require(daemon.wait(timeout=60) == 0, "mount loop failed: " + log.read_text())
                finally:
                    if daemon.poll() is None:
                        daemon.kill()
                        daemon.wait(timeout=30)
                    if point.is_mount():
                        unmount(point, lazy=True)
            require(len(log.read_text().splitlines()) == 1, "expected one JSON report")
            stats = json.loads(log.read_text())
            require(stats["workers"] == 4, "wrong worker count")
            if fair in args:
                require(stats["fair_requests"] == 1 and 1 <= stats["request_queue_peak"] <= 4,
                        "FIFO queue inactive or exceeded worker count")
            else:
                require("fair_requests" not in stats, "fair admission enabled by default")
            if adaptive in args:
                require(stats["adaptive_requests"] == 1 and stats["request_grace_ms"] > 0
                        and stats["request_grace_passes"] >= 0 and 1 <= stats["request_queue_peak"] <= 4,
                        "missing adaptive admission diagnostics")
            else:
                require("adaptive_requests" not in stats, "adaptive admission enabled by default")
            if metrics in args or profile in args:
                for kind in ("read", "write", "sync"):
                    validate_stats(stats, kind, fair in args or adaptive in args, profile in args)
                require(stats["request_read_count"] >= 32, "missing direct reads")
                require(stats["request_read_hold_ns"] > 0, "missing read service time")
                if phase == 0:
                    require(stats["request_write_count"] >= 8 and stats["request_sync_count"] >= 1,
                            "missing write or fsync callbacks")
                else:
                    require(stats["request_write_count"] == 0, "phantom writes")
            else:
                require("request_read_count" not in stats, "request stats enabled by default")
            rows = [line.split() for line in trace.read_text().splitlines()]
            if "--trace-requests" in args:
                require(rows and all(len(row) == 11 and row[0] == "IO" and row[2] in ("W", "S") for row in rows),
                        "legacy trace format changed")
                for letter, kind in (("W", "write"), ("S", "sync")):
                    require(sum(row[2] == letter for row in rows) == stats[f"request_{kind}_count"],
                            "successful trace and callback counts diverged")
            else:
                require(not rows, "unexpected request logging")
            call(fs, "check", "files", *members)
        print("PASS four FUSE workers, fair and default, request stats, legacy trace, interrupt, busy detach, cold checks",
              layout)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--bin", type=Path, default=Path.cwd())
    parser.add_argument("--prepare-only", action="store_true")
    parser.add_argument("--layout", choices=("raid0", "raid10", "raid5", "raid6"), default="raid10")
    args = parser.parse_args()
    run(args.bin.resolve(strict=True), args.prepare_only, args.layout)
