#!/usr/bin/env python3
"""Reduced full-v9 fill, overwrites, path measurements and cache-free FUSE recovery."""

import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent / "../../benchmarks/hc620"))
import s6full as full
from s6full import MIB, require

DATA_MEMBERS = {"raid10": 2, "raid0": 4, "raid5": 3, "raid6": 2}


def check_paths(stats):
    for op in ("write", "sync"):
        for tag in ("", "worst_"):
            prefix = f"request_{op}_{tag}"
            elapsed = sum(v for k, v in stats.items() if k.startswith(prefix + "path_"))
            require(elapsed <= stats[prefix + "hold_ns"], "nonexclusive timing")
            # The slowest call can spend its time waiting for the guard and
            # then only stage a page, without entering any timed phase.
            require(tag or elapsed, "missing path timing")
    require(stats["request_write_path_submit_ns"] > 0, "missing native submissions")
    require(stats["request_sync_path_durable_ns"] > 0, "missing sync waits")


def run(binary, layout, crash=False, timings=False):
    cli = binary / "shora"
    fs = binary / "shorafs"
    with tempfile.TemporaryDirectory(prefix="s6full-") as tmp:
        root = Path(tmp).resolve()
        point = root / "mnt"
        point.mkdir()
        members = [root / f"drive-{i}" for i in range(4)]
        socket = root / "admin"
        stage, stripe, tier = (root / name for name in ("stage", "stripe", "tier"))
        capacity = 40 * 4 * MIB * DATA_MEMBERS[layout]

        def cmd(*args):
            return subprocess.check_output(args, timeout=180)

        # Leave room for both the native checksum index and the file
        # arena with its CoW reserve, including the wider RAID0 stripes.
        for path in members:
            cmd(cli, "native-member-create", path, "4", "44", "64", "4096")
        cmd(cli, "native-array-create", layout, "fullv9", "40", "--format", "9",
            "--stripe-unit-kib", "64", *members)
        cmd(cli, "native-volume-create", "data", "40", *members)
        cmd(fs, "mkfs", "data", "--format", "3", "--metadata-pages", "1024", *members)
        cmd(cli, "cache-file-create", tier, "64")
        flags = ["--workers", "4", "--admin", socket, "--pipeline-writes", "--defer-band-close",
                 "--align-append-window", "--append-window-mib", "8", "--fair-requests", "--path-stats",
                 "--stage", stage, str(16 * MIB), "--stage-tree-cache", "--stripe-stage", stripe, str(16 * MIB),
                 "--cache-bytes", str(16 * MIB), "--tier", tier, "--tier-direct", "--tier-random", "--pace-resets"]
        for bad in (["--checkpoint-page-target", "0"], ["--checkpoint-page-target", str(2**32)],
                    ["--checkpoint-page-target", "3", "--checkpoint-page-target", "3"],
                    ["--gc-audit-nodes", "255"], ["--gc-audit-nodes", "65537"], ["--request-stats"],
                    ["--path-stats"], ["--gc-audit-nodes", "256", "--gc-audit-nodes", "256"]):
            result = subprocess.run([fs, "mount", "data", point, *flags, *bad, *members], capture_output=True,
                                    timeout=15)
            require(result.returncode == 1 and not point.is_mount() and not stage.exists() and not stripe.exists(),
                    "unsafe option rejection")
        for option in ("--checkpoint-page-target", "--gc-audit-nodes"):
            result = subprocess.run([fs, "mount", "data", point, "--read-only", option, "256", *members],
                                    capture_output=True, timeout=15)
            require(result.returncode == 1 and not point.is_mount(), "writable option on a read-only mount")

        @contextmanager
        def mount(cold):
            args = ["--read-only", *members[::-1]] if cold else [
                *flags, "--gc-audit-nodes", "256", "--checkpoint-page-target", "16", *members]
            with (root / "daemon").open("w+") as log:
                proc = subprocess.Popen([fs, "mount", "data", point, *args], stderr=log)
                mounted = killed = False
                try:
                    deadline = time.monotonic() + 180
                    while not point.is_mount():
                        require(proc.poll() is None and time.monotonic() < deadline, "mount failed")
                        time.sleep(.1)
                    mounted = True
                    yield
                    if crash and not cold:
                        # The last fdatasync and accounting probes succeeded.
                        # Only stop this fixture's writable FUSE child.
                        proc.kill()
                        require(proc.wait(timeout=30) == -signal.SIGKILL, "daemon did not stop abruptly")
                        killed = True
                finally:
                    try:
                        # A disconnected FUSE mount can fail the stat in is_mount().
                        if mounted or point.is_mount():
                            if os.geteuid():
                                cmd("fusermount3", "-u", point)
                            else:
                                cmd("umount", point)
                        proc.wait(timeout=120)
                    finally:
                        if proc.poll() is None:
                            proc.kill()
                            proc.wait(timeout=20)
                    log.seek(0)
                    text = log.read()
                    require(proc.returncode == (-signal.SIGKILL if killed else 0), text)
                if not cold and not killed:
                    stats = json.loads(text)
                    require(stats["gc_audit_nodes"] == 256 and stats["checkpoint_page_target"] == 16
                            and stats["checkpoints"] >= 2, "lost budget or missing checkpoints")
                    require(stats["capacity"] == stats["stripe_capacity"] == 16 * MIB
                            and stats["staged"] == stats["drained"] + stats["replaced"]
                            and all(stats[k] == 0 for k in ("dirty", "failures", "tier_errors", "tier_corrupt",
                                    "stripe_stage_used_bytes", "stripe_stage_errors", "stripe_stage_corrupt")),
                            "stage drain or cache failure")

        intervals = []

        def record(phase, row):
            if timings:
                unit = full.PAGE if phase == "random" else full.CHUNK
                intervals.append(dict(phase=phase, bytes=row["calls"] * unit, **row))

        plan = dict(span=full.CHUNK, turns=2, batches=2, pages=64)
        with mount(False):
            def sample(*args):
                return json.loads(cmd(cli, "fs", "admin", socket, "requests", *args))

            sample("begin")
            with full.payload(point, True) as fd:
                size = full.fill(fd, capacity, record, interval=64 * MIB)
                full.churn(fd, size, record, **plan)
            result = sample()
            for _ in range(100):
                if not result["in_flight"]:
                    break
                time.sleep(.05)
                result = sample()
            require(not result["in_flight"] and not result["crossed"], "unsettled window")
            require(result["request_write_count"] == size // MIB + 16 + 128
                    and result["request_sync_count"] == (size + 64 * MIB - 1) // (64 * MIB) + 4,
                    "unexpected callback count")
            check_paths(result)
            space = json.loads(cmd(fs, "cache", "stats", point / "full-v9"))
            require(space["volume"] == capacity and space["live"] == size, "live accounting")
        for path in (stage, stripe, tier):
            path.unlink()
        with mount(True), full.payload(point, False) as fd:
            proof = full.verify(fd, size, samples=size // full.CHUNK, **plan)
            require(proof["checked_bytes"] == size, "partial reduced recovery")
            if timings:
                print("TIMINGS", json.dumps(dict(layout=layout, crash=crash, intervals=intervals, stats=result,
                                                 proof=proof), separators=(",", ":")), flush=True)
            print("PASS", layout, "95% mounted v9 fill, path metrics and reversed HDD-only recovery",
                  "after SIGKILL" if crash else "after clean unmount", proof, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", type=Path, required=True)
    parser.add_argument("--layout", choices=DATA_MEMBERS)
    parser.add_argument("--crash", action="store_true", help="kill the temporary FUSE daemon before unmount")
    parser.add_argument("--timings", action="store_true", help="emit caller and callback timings after full readback")
    args = parser.parse_args()
    for layout in ([args.layout] if args.layout else DATA_MEMBERS):
        run(args.bin.resolve(), layout, args.crash, args.timings)
