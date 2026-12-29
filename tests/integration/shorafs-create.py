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

from shorafs import format_option, mounted, require

protocol = import_module("shorafs-kernel-cache")
prepare = import_module("shorafs-sync").prepare


def prepare_large(binary, root, version):
    members = [root / f"disk-{i}" for i in range(4)]

    def run(*args):
        subprocess.run(args, check=True, stdout=subprocess.DEVNULL, timeout=120)

    for member in members:
        run(binary / "shora", "native-member-create", member, "16", "12", "128", "4096")
    run(binary / "shora", "native-array-create", "raid10", "small", "8",
        "--format", "9", "--stripe-unit-kib", "64", *members)
    run(binary / "shora", "native-volume-create", "files", "8", *members)
    run(binary / "shorafs", "mkfs", "files", "--format", str(version), "--metadata-pages", "8192", *members)
    return members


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
    if args.burst:
        count, size = 20000, 4096
        members = prepare_large(binary, root, args.format)
        options = ["--path-stats"]
    else:
        count, size = 1024, 16384
        members = prepare(binary, root, "raid10", args.format)
        options = ["--kernel-cache", "--path-stats"]
    if args.stage:
        options.extend(["--stage", root / "stage", "4194304"])
    if args.pipeline_writes:
        options.append("--pipeline-writes")
    files = {f"file-{i}": bytes([i % 251]) * size for i in range(count)}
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
            measure("flat", count, start)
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
            measure("tree", len(expected) - count, start)
            send(30, 1, bytes(16))  # FSYNCDIR
        counts = json.loads(trace.splitlines()[-1])
        n = counts["request_write_count"]
        require(n == len(expected) and not counts["request_write_errors"], "write count")
        if args.burst:
            require(not counts["budget_waits"] and counts["journal_transactions"] == 1, "early commit")
            require(counts["commit_hard_bytes"] == 8 << 20, "large ring budget")
            packets = {}
            for line in trace.splitlines():
                if line.startswith(b"packet "):
                    _, op, total, *_ = line.split()
                    packets[int(op)] = int(total)
            require(packets[35] == packets[16] == packets[18] == n and packets[30] == 1, "packet totals")
        else:
            require(counts["commit_hard_bytes"] == 4 << 20, "small ring budget changed")
        require(counts["request_create_count"] == counts["request_release_count"] == n, "metadata counts")
        require(counts["inline_tails"] > n // 2, "resident tail extensions went through the queue")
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
                    if name == "file-17":
                        # A second process can read the complete first write before close or sync.
                        require(subprocess.check_output(["cat", point / name]) == data, "invisible write")
            measure("flat", count, start)
            start = time.perf_counter_ns()
            with tarfile.open(fileobj=io.BytesIO(tree)) as tar:
                tar.extractall(point, filter="data")
            measure("tree", len(expected) - count, start)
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
    format_option(parser)
    parser.add_argument("--dispatch", action="store_true")
    parser.add_argument("--burst", action="store_true", help="20,000 direct 4 KiB writes on a large ring")
    parser.add_argument("--stage", action="store_true")
    parser.add_argument("--pipeline-writes", action="store_true")
    args = parser.parse_args()
    if args.format == 4 and (args.stage or args.pipeline_writes):
        parser.error("Format 4 requires ordinary writes")
    if args.dispatch and args.burst:
        os.environ["SHORAFS_DISPATCH_PROFILE"] = "1"
    with tempfile.TemporaryDirectory(prefix="shorafs-create-") as scratch:
        exercise(args.directory.resolve(), Path(scratch), args)
