#!/usr/bin/env python3
"""Test file and directory sync across FUSE workers on disposable regular files."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import tempfile
import threading

from shorafs import bind_log, format_option, mounted, require

PAGE = 4096
DATA_MEMBERS = {"raid0": 4, "raid10": 2, "raid5": 3, "raid6": 2}


def prepare(directory, root, layout, version):
    cli, fs = directory / "shora", directory / "shorafs"
    members = [root / f"disk-{i}" for i in range(4)]

    def call(*args):
        subprocess.run(args, check=True, stdout=subprocess.DEVNULL, timeout=90)

    for member in members:
        call(cli, "native-member-create", member, "4", "12", "64", "4096")
    call(cli, "native-array-create", layout, "sync", "8", "--format", "9", "--stripe-unit-kib", "64", *members)
    call(cli, "native-volume-create", "files", "8", *members)
    call(fs, "mkfs", "files", "--format", str(version), "--metadata-pages", "512", *members)
    return members


def appenders(point):
    ready = threading.Barrier(3, timeout=60)

    def writer(index):
        name = f"log-{index}"
        data = bytes([index + 1]) * PAGE
        with (point / name).open("ab", buffering=0) as log:
            for _ in range(8):
                require(log.write(data) == PAGE, "short append")
                ready.wait()
                os.fsync(log.fileno())
        return name, data * 8

    with ThreadPoolExecutor(3) as pool:
        return dict(pool.map(writer, range(3)))


def exercise(directory, layout, version, logged):
    fs = directory / "shorafs"
    with tempfile.TemporaryDirectory(prefix="shorafs-sync-") as work:
        root = Path(work)
        point = root / "mount"
        point.mkdir()
        members = prepare(directory, root, layout, version)
        logs = bind_log(directory / "shora", members, version, logged)
        expected = {}
        for barrier in ("file", "directory"):
            scratch = root / barrier
            stage = ["--stage", scratch, "1048576"] if version == 3 and not logs else []
            scheduling = logs or ["--checkpoint-page-target", "8", *stage]
            with mounted(fs, members, point, "--workers", "4", *scheduling) as daemon:
                if barrier == "file":
                    # Make the first sync checkpoint the namespace with a
                    # full stripe. Follow it with a tail-only journal commit.
                    for i in range(128):
                        (point / f"entry-{i}").touch()
                    stripe = b"S" * (65536 * DATA_MEMBERS[layout])
                    with (point / "large").open("xb", buffering=0) as large:
                        for data in (stripe, b"T" * PAGE):
                            require(large.write(data) == len(data), "short write")
                            os.fsync(large.fileno())
                    expected["large"] = stripe + b"T" * PAGE
                    expected.update(appenders(point))
                else:
                    with (point / "pending").open("xb", buffering=0) as pending:
                        require(pending.write(b"N" * PAGE) == PAGE, "short create")
                        os.fsync(pending.fileno())
                    os.rename(point / "pending", point / "published")
                    expected["published"] = b"N" * PAGE

                # Neither dirty file receives its own sync. Kill the
                # daemon before closing them or allowing a clean unmount.
                with (point / "log-0").open("r+b", buffering=0) as a, (point / "log-1").open("r+b", buffering=0) as b:
                    for index, handle in enumerate((a, b)):
                        data = bytes([11 + index if barrier == "file" else 21 + index]) * PAGE
                        require(os.pwrite(handle.fileno(), data, 0) == PAGE, "short overwrite")
                        name = f"log-{index}"
                        expected[name] = data + expected[name][PAGE:]
                    fd = os.open(point / "entry-0", os.O_RDWR) if barrier == "file" else os.open(point, os.O_DIRECTORY)
                    try:
                        os.fsync(fd)
                        daemon.kill()
                        require(daemon.wait(timeout=10) == -9, "writer did not exit")
                    finally:
                        os.close(fd)
            if stage:
                scratch.unlink()
            subprocess.run([fs, "check", "files", *logs, *members], check=True, timeout=90)
            with mounted(fs, members, point, *logs, "--read-only"):
                require(not (point / "pending").exists(), "old name survived directory sync")
                for name, data in expected.items():
                    require((point / name).read_bytes() == data, f"{layout} {barrier} sync lost {name}")
            print("PASS", layout, barrier, "sync after daemon loss")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    format_option(parser)
    args = parser.parse_args()
    for raid in DATA_MEMBERS:
        exercise(args.directory.resolve(), raid, args.format, args.logged)
