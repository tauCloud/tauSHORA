#!/usr/bin/env python3
"""Cold mounts and data damage on disposable regular-file RAID10 members."""
import argparse
import errno
import hashlib
import json
import mmap
import os
from pathlib import Path
from random import Random
from runpy import run_path
from struct import pack, unpack_from
import subprocess
import tempfile

from shorafs import bind_log, mounted, require

packets = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
fixture = run_path(str(Path(__file__).with_name("shorafs-version-history.py")))["fixture"]
PAGE = 4096


def exercise(binary, root, dispatch):
    fs, members = fixture(binary, root)
    subprocess.run([fs, "mkfs", "files", "--format", "3", "--metadata-pages", "1024", *members],
                   check=True, timeout=90)
    point = root / "mnt"
    point.mkdir()
    expected = bytearray(16 << 20)
    rng = Random(7123)

    def changes(logged):
        if logged:
            yield 47 * PAGE, b"L" * PAGE
            return
        for pos in range(0, len(expected), 65536):
            yield pos, bytes([pos // 65536]) * 65536
        for i in rng.sample(range(256, len(expected) // PAGE), 3072):
            yield i * PAGE, rng.randbytes(PAGE)

    def image():
        def digest(path):
            with open(path, "rb") as f:
                return hashlib.file_digest(f, "sha256").digest()
        return [digest(path) for path in [*members, *logs[1::2]]]

    for logged in (False, True):
        logs = bind_log(binary / "shora", members, 3, logged)
        for readonly in (False, True):
            paths = members[::-1] if readonly else members
            opts = logs or ["--index-cache-pages", "2"]
            if readonly:
                opts = [*opts, "--read-only"]
                before = image()
            if dispatch:
                with packets["dispatch"](binary / "shorafs_dispatch", paths, *opts) as send:
                    packets["initialize"](send)
                    if readonly:
                        packets["compare"](send, packets["opened"](send), expected)
                    else:
                        handle = packets["opened"](send, flags=os.O_RDWR) if logged else packets["create"](send)
                        for pos, data in changes(logged):
                            packets["write"](send, handle, pos, data)
                            expected[pos:pos+len(data)] = data
                        packets["sync"](send, handle)
            else:
                with mounted(fs, paths, point, *opts):
                    path = point / "file"
                    if readonly:
                        require(path.read_bytes() == expected, "remount data mismatch")
                    else:
                        with path.open("r+b" if logged else "xb", buffering=0) as f:
                            for pos, data in changes(logged):
                                require(os.pwrite(f.fileno(), data, pos) == len(data), "short write")
                                expected[pos:pos+len(data)] = data
                            os.fsync(f.fileno())
            if readonly:
                require(image() == before, "read-only mount changed media")
        print("PASS", "logged" if logged else "ordinary", "fragmented remount")


def damage(binary, root, dispatch, version):
    root.mkdir()
    fs, members = fixture(binary, root)
    subprocess.run([fs, "mkfs", "files", "--format", str(version), *members], check=True, timeout=90)
    point = root / "mnt"
    point.mkdir()
    path = point / "file"
    daemon = binary / "shorafs_dispatch"
    data = Random(7100 + version).randbytes(128 << 10)
    if dispatch:
        with packets["dispatch"](daemon, members) as send:
            packets["initialize"](send)
            handle = packets["create"](send)
            packets["write"](send, handle, 0, data)
            packets["sync"](send, handle)
    else:
        with mounted(fs, members, point):
            with path.open("xb") as f:
                f.write(data)
                f.flush()
                os.fsync(f.fileno())

    # Locate the two physical copies by content, independent of band allocation.
    copies = []
    for member in members:
        with member.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as disk:
            pos = disk.find(data[:PAGE])
            if pos >= 0:
                require(disk.find(data[:PAGE], pos + 1) < 0, "ambiguous replica")
                copies.append((member, pos))
    require(len(copies) == 2, "missing sealed RAID10 copies")

    def probe(lost, *flags):
        opts = ["--read-only", *flags]
        if dispatch:
            with packets["dispatch"](daemon, members[::-1], *opts) as send:
                packets["initialize"](send)
                if "--kernel-cache" in flags and "--read-ahead" not in flags:
                    ino = unpack_from("Q", send(1, 1, b"file\0"))[0]
                    send(14, ino, bytes(8), errno.ENOSYS)
                    handle = ino, 0
                else:
                    handle = packets["opened"](send)
                if lost:
                    ino, fh = handle
                    send(15, ino, pack("QQIIQII", fh, 0, PAGE, 0, 0, 0, 0), errno.EIO)
                else:
                    packets["compare"](send, handle, data)
        else:
            with mounted(fs, members[::-1], point, *opts):
                require(path.stat().st_size == len(data), "mount lost the damaged file")
                if lost:
                    with path.open("rb", buffering=0) as f:
                        try:
                            os.pread(f.fileno(), PAGE, 0)
                        except OSError as exc:
                            require(exc.errno == errno.EIO, exc)
                        else:
                            raise RuntimeError("returned damaged bytes")
                else:
                    require(path.read_bytes() == data, "failed to reconstruct a bad copy")

    def diagnostic(damaged, *command):
        result = subprocess.run([*command, *members], capture_output=True, timeout=90)
        require(result.returncode == int(damaged == 2), result)
        report = json.loads(result.stderr.splitlines()[0])
        require(report["counts"]["data_shard"] == damaged and report["ranges"][0]["ino"] == 2, report)
        return result.stdout

    for damaged, (member, pos) in enumerate(copies, 1):
        with member.open("r+b", buffering=0) as f:
            require(os.pwrite(f.fileno(), bytes([data[0] ^ 1]), pos) == 1, "short damage write")
            os.fsync(f.fileno())
        lost = damaged == 2
        probe(lost)
        probe(lost, "--kernel-cache")
        diagnostic(damaged, fs, "check", "files")
        if version == 3:
            probe(lost, "--bounded", "--kernel-cache")
            diagnostic(damaged, fs, "check", "files", "--bounded")
        report = json.loads(diagnostic(damaged, binary / "shora", "fs", "fsck", "files"))
        require(report["clean"] == (not lost) and bool(report["findings"]) == lost, report)
    probe(True, "--kernel-cache", "--read-ahead", "65536")
    print("PASS Format", version, "read-only recovery, demand EIO and full checks")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--dispatch", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="shorafs-open-") as directory:
        exercise(args.bindir.resolve(), Path(directory), args.dispatch)
        for fmt in (3, 4):
            damage(args.bindir.resolve(), Path(directory) / str(fmt), args.dispatch, fmt)
