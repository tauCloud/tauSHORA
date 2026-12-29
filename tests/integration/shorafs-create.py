#!/usr/bin/env python3
"""Time small files on disposable RAID10 members. Use --dispatch without /dev/fuse."""

import argparse
from importlib import import_module
import io
import json
import os
from pathlib import Path
import stat
from struct import pack, unpack_from
import subprocess
import tarfile
import tempfile
import time

from shorafs import mounted, require

protocol = import_module("shorafs-kernel-cache")
prepare = import_module("shorafs-sync").prepare
COUNT = 1024


def archive():
    stream = io.BytesIO()
    with tarfile.open(fileobj=stream, mode="w") as tar:
        for i in range(16):
            folder = tarfile.TarInfo(f"d{i}")
            folder.type = tarfile.DIRTYPE
            folder.mode = 0o700
            tar.addfile(folder)
            for j in range(16):
                item = tarfile.TarInfo(f"d{i}/f{j}")
                item.size = (512, 4096, 8192, 16384)[j % 4]
                tar.addfile(item, io.BytesIO(bytes([16 * i + j]) * item.size))
    return stream.getvalue()


def exercise(binary, root, args):
    members = prepare(binary, root, "raid10")
    options = ["--kernel-cache", "--path-stats"]
    if args.stage:
        options.extend(["--stage", root / "stage", "4194304"])
    if args.pipeline_writes:
        options.append("--pipeline-writes")
    files = {f"file-{i}": bytes([i % 251]) * 16384 for i in range(COUNT)}
    tree = archive()
    with tarfile.open(fileobj=io.BytesIO(tree)) as tar:
        expected = {**files, **{e.name: tar.extractfile(e).read() for e in tar if e.isfile()}}
    result = {}

    def measure(name, operations, start):
        result[name + "_us_per_file"] = (time.perf_counter_ns() - start) / 1000 / operations

    if args.dispatch:
        fs = binary / "shorafs_dispatch"
        trace = bytearray()
        with protocol.dispatch(fs, members, *options, trace=trace) as send:
            protocol.initialize(send)

            def create(parent, name, data):
                request = pack("IIII", os.O_WRONLY, stat.S_IFREG | 0o600, 0, 0)
                entry = send(35, parent, request + name.encode() + b"\0")
                ino = unpack_from("Q", entry)[0]
                fh = unpack_from("Q", entry, 128)[0]
                written = send(16, ino, pack("QQIIQII", fh, 0, len(data), 0, 0, os.O_WRONLY, 0) + data)
                require(unpack_from("I", written)[0] == len(data), "short WRITE")
                send(18, ino, pack("QIIQ", fh, os.O_WRONLY, 0, 0))

            start = time.perf_counter_ns()
            for name, data in files.items():
                create(1, name, data)
            measure("flat", COUNT, start)
            start = time.perf_counter_ns()
            folders = {}
            with tarfile.open(fileobj=io.BytesIO(tree)) as tar:
                for item in tar:
                    if item.isdir():
                        reply = send(9, 1, pack("II", 0o700, 0) + item.name.encode() + b"\0")
                        folders[item.name] = unpack_from("Q", reply)[0]
                    else:
                        parent, name = item.name.split("/")
                        create(folders[parent], name, tar.extractfile(item).read())
            measure("tree", len(expected) - COUNT, start)
            send(30, 1, bytes(16))  # FSYNCDIR
        counts = json.loads(trace.splitlines()[-1])
        n = counts["request_write_count"]
        require(n == len(expected) and not counts["request_write_errors"], "write count")
        for field in ("wait_ns", "hold_ns", "path_submit_ns", "path_install_ns", "path_close_ns"):
            result[field[:-3] + "_us_per_write"] = counts["request_write_" + field] / n / 1000
        with protocol.dispatch(fs, members, "--kernel-cache", "--read-only") as send:
            protocol.initialize(send)
            for name, data in expected.items():
                ino = 1
                for part in name.split("/"):
                    ino = unpack_from("Q", send(1, ino, part.encode() + b"\0"))[0]
                read = pack("QQIIQII", 0, 0, len(data) + 1, 0, 0, 0, 0)
                require(send(15, ino, read) == data, f"recovered {name}")
    else:
        fs = binary / "shorafs"
        point = root / "mnt"
        point.mkdir()
        with mounted(fs, members, point, *options) as daemon:
            start = time.perf_counter_ns()
            for name, data in files.items():
                with (point / name).open("xb", buffering=0) as out:
                    require(out.write(data) == len(data), "short write")
            measure("flat", COUNT, start)
            start = time.perf_counter_ns()
            with tarfile.open(fileobj=io.BytesIO(tree)) as tar:
                tar.extractall(point, filter="data")
            measure("tree", len(expected) - COUNT, start)
            require((point / "file-17").read_bytes() == files["file-17"], "read before sync")
            fd = os.open(point, os.O_DIRECTORY)
            try:
                os.fsync(fd)
                daemon.kill()
                require(daemon.wait(timeout=10) == -9, "daemon did not stop")
            finally:
                os.close(fd)
        with mounted(fs, members, point, "--read-only"):
            for name, data in expected.items():
                require((point / name).read_bytes() == data, f"recovered {name}")
    subprocess.run([binary / "shorafs", "check", "files", *members], check=True, stdout=subprocess.DEVNULL)
    print(json.dumps(result))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--dispatch", action="store_true")
    parser.add_argument("--stage", action="store_true")
    parser.add_argument("--pipeline-writes", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="shorafs-create-") as scratch:
        exercise(args.directory.resolve(), Path(scratch), args)
