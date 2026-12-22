#!/usr/bin/env python3
"""Exercise mounted shoraFS using fresh, disposable regular-file members only."""
import argparse
import errno
from contextlib import contextmanager
import os
from pathlib import Path
import shutil
import subprocess
import time
import tempfile


def require(ok, what):
    if not ok:
        raise RuntimeError(what)


@contextmanager
def mounted(binary, members, point):
    daemon = subprocess.Popen([binary, "mount", "files", point, *members])
    stopped = False
    try:
        for _ in range(300):
            if os.path.ismount(point):
                break
            require(daemon.poll() is None, "mount exited")
            time.sleep(.1)
        require(os.path.ismount(point), "mount timeout")
        yield daemon
        stopped = daemon.returncode == -9
    finally:
        try:
            if os.geteuid():
                subprocess.run(["fusermount3", "-u", point], check=True)
            else:
                subprocess.run(["umount", point], check=True)
            require(daemon.wait(timeout=30) == (-9 if stopped else 0), "mount loop failed")
        finally:
            if daemon.poll() is None:
                daemon.kill()
                daemon.wait()


def run(directory, layout):
    cli, fs = directory / "shora", directory / "shorafs"
    root = Path(tempfile.mkdtemp(prefix="shorafs-"))
    point = root / "mount"
    point.mkdir()
    members = [root / f"disk-{i}" for i in range(4)]
    for member in members:
        subprocess.run([cli, "native-member-create", member, "1", "8", "16"], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([cli, "native-array-create", layout, "prototype", "5", *members], check=True)
    subprocess.run([cli, "native-volume-create", "files", "3", *members], check=True)
    subprocess.run([fs, "mkfs", "files", *members], check=True)
    expected = bytearray(bytes(range(256))*800)
    temp, dest = point / "temp", point / "saved"
    with mounted(fs, members, point) as daemon:
        dest.write_bytes(b"old target")
        temp.write_bytes(expected)
        with temp.open("ab", buffering=0) as f:
            f.write(b"appended")
            expected.extend(b"appended")
        with temp.open("r+b", buffering=0) as f:
            os.pwrite(f.fileno(), b"cross-page", 4094)
            expected[4094:4104] = b"cross-page"
            os.fsync(f.fileno())
        os.replace(temp, dest)
        fd = os.open(point, os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
        require(os.listdir(point) == ["saved"] and dest.read_bytes() == expected, "rename or data mismatch")
        daemon.kill()
        require(daemon.wait(timeout=10) == -9, "daemon did not stop")
    subprocess.run([fs, "check", "files", *members], check=True)
    with mounted(fs, members, point):
        require(dest.read_bytes() == expected and not temp.exists(), "remount mismatch")
        with dest.open("rb") as busy:
            try:
                dest.unlink()
            except OSError as exc:
                require(exc.errno == errno.EBUSY, "unexpected busy unlink error")
            else:
                raise RuntimeError("open inode removed")
            require(busy.read() == expected, "busy inode changed")
        dest.write_bytes(b"short")
        require(dest.read_bytes() == b"short", "truncate leaked old bytes")
        dest.unlink()
        require(not os.listdir(point), "unlink failed")
    subprocess.run([fs, "check", "files", *members], check=True)
    require(not os.path.ismount(point), "still mounted")
    shutil.rmtree(root)
    print(f"PASS {layout} FUSE create, append, overwrite, fsync, replace, fsyncdir, SIGKILL, check, remount, truncate, unlink")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    args = parser.parse_args()
    for layout in ("raid0", "raid10", "raid5", "raid6"):
        run(args.bin.resolve(strict=True), layout)
