#!/usr/bin/env python3
"""Cold small writes on disposable file members. Kill the daemon just after sync."""

import argparse
from contextlib import suppress
from importlib import import_module
import os
from pathlib import Path
import stat
from struct import pack, unpack_from
import subprocess
import tempfile
import time

from shorafs import mounted, require

fixture = import_module("shorafs-sync")
protocol = import_module("shorafs-kernel-cache")
PAGE = 4096
UNIT = 65536


def packets(binary, members, name, data, offset, create, datasync):
    with protocol.dispatch(binary, members, crash=True) as send:
        protocol.initialize(send)
        flags = os.O_RDWR
        key = name.encode() + b"\0"
        if create:
            entry = send(35, 1, pack("IIII", flags, stat.S_IFREG | 0o600, 0, 0) + key)
            ino = unpack_from("Q", entry)[0]
            fh = unpack_from("Q", entry, 128)[0]
        else:
            ino = unpack_from("Q", send(1, 1, key))[0]
            fh = unpack_from("Q", send(14, ino, pack("II", flags, 0)))[0]
        for pos in range(0, len(data), UNIT):
            part = data[pos:pos + UNIT]
            request = pack("QQIIQII", fh, offset + pos, len(part), 0, 0, flags, 0)
            require(unpack_from("I", send(16, ino, request + part))[0] == len(part), "short WRITE")
        send(20, ino, pack("QII", fh, datasync, 0))


def exercise(binary, layout, version, op, seal, dispatch):
    stripe = fixture.DATA_MEMBERS[layout] * UNIT
    end = stripe - (PAGE if seal else 0)
    size = end - (PAGE - 512 if op == "append" else 0)
    original = bytes(i // PAGE + 1 for i in range(size))
    data = b"\xe3" * (512 if op == "append" else PAGE)
    # Same interior pages as the seeded simulator.
    index = (23 if seal else 34) if layout == "raid5" else (4 if seal else 8)
    offset = size if op == "append" else index * PAGE if op == "overwrite" else 0
    name = "new" if op == "create" else "base"
    expected = {"base": original}
    if name == "base":
        expected[name] = original[:offset] + data + original[offset + len(data):]
    else:
        expected[name] = data

    with tempfile.TemporaryDirectory(prefix="shorafs-barriers-") as work:
        root = Path(work)
        point = root / "mnt"
        point.mkdir()
        members = fixture.prepare(binary, root, layout, version)
        fs = binary / "shorafs"

        def persist(file, content, pos, create, datasync):
            if dispatch:
                packets(binary / "shorafs_dispatch", members, file, content, pos, create, datasync)
                return
            with mounted(fs, members, point) as daemon:
                start = time.monotonic_ns()
                handle = (point / file).open("xb" if create else "r+b", buffering=0)
                try:
                    fd = handle.fileno()
                    if not create:
                        start = time.monotonic_ns()
                    require(os.pwrite(fd, content, pos) == len(content), "short write")
                    written = time.monotonic_ns()
                    (os.fdatasync if datasync else os.fsync)(fd)
                    done = time.monotonic_ns()
                    daemon.kill()
                    require(daemon.wait(timeout=10) == -9, "writer did not exit")
                finally:
                    # The kernel sends FLUSH on close to the dead daemon.
                    with suppress(OSError):
                        handle.close()
                return f"write_ms={(written-start)/1e6:.3f} sync_ms={(done-written)/1e6:.3f}"

        persist("base", original, 0, True, False)
        timing = persist(name, data, offset, op == "create", op != "create")
        subprocess.run([fs, "check", "files", *members], check=True, stdout=subprocess.DEVNULL, timeout=90)
        if dispatch:
            with protocol.dispatch(binary / "shorafs_dispatch", members, "--read-only") as send:
                protocol.initialize(send)
                for file, value in expected.items():
                    ino = unpack_from("Q", send(1, 1, file.encode() + b"\0"))[0]
                    fh = unpack_from("Q", send(14, ino, bytes(8)))[0]
                    request = pack("QQIIQII", fh, 0, len(value) + 1, 0, 0, 0, 0)
                    require(send(15, ino, request) == value, f"wrong recovered {file}")
        else:
            with mounted(fs, members, point, "--read-only"):
                for file, value in expected.items():
                    require((point / file).read_bytes() == value, f"wrong recovered {file}")
        print("PASS", version, layout, op, "seal" if seal else "tail", timing or "dispatch", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--format", type=int, choices=(3, 4), required=True)
    parser.add_argument("--dispatch", action="store_true", help="send libfuse packets over pipes")
    args = parser.parse_args()
    for raid in ("raid10", "raid5", "raid6"):
        for operation in ("overwrite", "append", "create"):
            for boundary in (False, True):
                exercise(args.directory.resolve(), raid, args.format, operation, boundary, args.dispatch)
