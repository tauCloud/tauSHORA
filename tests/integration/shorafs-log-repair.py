#!/usr/bin/env python3
"""Read repair with a mirrored write log on disposable regular files."""
import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
from random import Random
from runpy import run_path
import socket
import subprocess
import tempfile
import time

from shorafs import bind_log, mounted, require

packets = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
PAGE = 4096


def exercise(binary, root, layout, dispatch):
    cli, fs = binary / "shora", binary / "shorafs"
    members = [root / name for name in "abcd"]
    point = root / "mount"
    point.mkdir()

    def run(*args):
        return subprocess.run(list(map(str, args)), check=True, capture_output=True, timeout=60).stdout

    for member in members:
        run(cli, "native-member-create", member, 1, 16, 16, PAGE)
    run(cli, "native-array-create", layout, "pool", 8, "--format", 9, "--stripe-unit-kib", 4, *members)
    run(cli, "native-volume-create", "files", 6, *members)
    run(fs, "mkfs", "files", "--format", 3, "--metadata-pages", 128, *members)
    logs = bind_log(cli, members, 3, True)
    expected = bytearray(Random(531).randbytes(12 * PAGE))
    stats = {}

    @contextmanager
    def mount(*opts, barrier=None):
        options = [*logs, "--workers", "4", "--cache-bytes", "0", *opts]
        trace = bytearray()
        if dispatch:
            with packets["dispatch"](binary / "shorafs_dispatch", members, *options,
                                     trace=trace, barrier=barrier) as send:
                packets["initialize"](send)
                yield send
        else:
            with tempfile.TemporaryFile() as report:
                with mounted(fs, members, point, *options, stats=report):
                    yield None
                report.seek(0)
                trace.extend(report.read())
        stats.clear()
        if logs:  # Ordinary mounts do not report after the detach.
            stats.update(json.loads(trace.splitlines()[-1]))

    path = point / "file"
    with mount("--drain-log") as send:
        if send:
            packets["write"](send, packets["create"](send), 0, expected)
        else:
            path.write_bytes(expected)

    first = members[0]
    image = first.read_bytes()
    at = image.rfind(expected[:PAGE])
    require(at >= 16 << 20, "no sealed data shard")
    with first.open("r+b") as f:
        f.seek(at)
        f.write(bytes([image[at] ^ 1]))

    def compare(send):
        if send:
            packets["compare"](send, packets["opened"](send), expected)
        else:
            require(path.read_bytes() == expected, "wrong file bytes")

    def checkpoint():
        with first.open("rb") as f:
            f.seek(2 * PAGE)  # emulator labels
            return f.read(2 * (256 << 10))

    before = checkpoint()
    with mount("--read-only") as send:
        compare(send)
    result = stats["read_repair"]
    member = result["members"][0]
    require(checkpoint() == before and member["dropped"] and not member["queued"], result)

    # Keep one page in the log before the read so the relatime update
    # cannot trigger a separate metadata-only checkpoint.
    link = root / "hold"
    parent, child = socket.socketpair()
    parent.settimeout(15)
    flags = os.O_RDWR | os.O_DSYNC
    with parent, child, mount(barrier=(link, child)) as send:
        handle = packets["opened"](send, flags=flags) if send else os.open(path, flags)

        def write(pos, data):
            if send:
                packets["write"](send, handle, pos, data, flags=flags)
                packets["sync"](send, handle)
            else:
                require(os.pwrite(handle, data, pos) == len(data), "short overwrite")
                os.fsync(handle)
            expected[pos:pos + len(data)] = data

        try:
            write(len(expected) - PAGE, b"Z" * PAGE)
            if send:
                link.symlink_to(first)
            compare(send)
            if send:
                require(parent.recv(1) == b"B", "missing repair barrier")
            # Both O_DSYNC and fsync must finish before releasing the HDD.
            write(0, b"N" * PAGE)
            compare(send)
            if send:
                link.unlink()
                parent.sendall(b"R")
            deadline = time.monotonic() + 15
            while checkpoint() == before:
                require(time.monotonic() < deadline, "no background repair publication")
                time.sleep(.02)
        finally:
            if not send:
                os.close(handle)
    result = stats["read_repair"]
    member = result["members"][0]
    require(not result["depth"] and result["limit"] == 16 and result["kib_per_second"] == 16384, result)
    require(len(result["members"]) == 4 and member["findings"] and member["queued"] == member["repaired"] == 1
            and not (member["dropped"] or member["unrepairable"] or member["failing"]), result)
    require(stats["log_dirty_bytes"] == 2 * PAGE and not stats["log_batches"], stats)

    with mount("--read-only") as send:
        compare(send)
    with mount("--drain-log") as send:
        compare(send)
    run(cli, "fs", "log-detach", "files", *logs[1::2], *members)
    require(not json.loads(run(cli, "native-scrub", *members))["errors"], "unclean detached array")
    logs.clear()
    with mount("--read-only") as send:
        compare(send)
    print("PASS", layout, "read repair, sync, replay, detach and scrub", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("--dispatch", action="store_true")
    args = parser.parse_args()
    for raid in ("raid10", "raid5", "raid6"):
        with tempfile.TemporaryDirectory(prefix="log-repair-") as tmp:
            exercise(args.bin.resolve(), Path(tmp), raid, args.dispatch)
