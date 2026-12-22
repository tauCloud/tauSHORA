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
        subprocess.run([cli, "native-member-create", member, "4", "8", "16"], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([cli, "native-array-create", layout, "prototype", "5", *members], check=True)
    subprocess.run([cli, "native-volume-create", "files", "3", *members], check=True)
    arena = ["--metadata-pages", "512"] if layout == "raid10" else []
    subprocess.run([fs, "mkfs", "files", *arena, *members], check=True)
    expected = bytearray(bytes(range(256))*800)
    temp, dest = point / "temp", point / "saved"
    source = point / "incoming" / "sub"
    archive = point / "archive"
    tree = archive / "renamed"
    huge = tree / ("x" * 255)
    dense = bytearray(bytes(range(256)) * 16385)
    far = 2**32 + 4094
    names = [f"entry-{i:04d}" for i in range(96)]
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
        source.mkdir(parents=True)
        archive.mkdir()
        for name in names:
            (source / name).touch()
        staged = source / "large"
        staged.write_bytes(dense)
        with staged.open("r+b", buffering=0) as f:
            pos = 2**20 - 3
            require(os.pwrite(f.fileno(), b"boundary", pos) == 8, "short boundary write")
            dense[pos:pos + 8] = b"boundary"
            require(os.pwrite(f.fileno(), b"tail", far) == 4, "short sparse write")
            os.fsync(f.fileno())
        os.rename(source, tree)
        os.rename(tree / "large", huge)
        for path in (tree, archive, point / "incoming", point):
            fd = os.open(path, os.O_DIRECTORY)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
        daemon.kill()
        require(daemon.wait(timeout=10) == -9, "daemon did not stop")
    subprocess.run([fs, "check", "files", *members], check=True)
    with mounted(fs, members, point):
        require(dest.read_bytes() == expected and not temp.exists(), "remount mismatch")
        require(not source.exists() and set(os.listdir(tree)) == {*names, huge.name}, "tree recovery")
        require(huge.stat().st_size == far + 4 and huge.stat().st_blocks * 512 < 5 * 2**20, "sparse accounting")
        with huge.open("r+b", buffering=0) as f:
            require(os.pread(f.fileno(), len(dense), 0) == dense, "dense extent recovery")
            require(os.pread(f.fileno(), 16, far - 12) == bytes(12) + b"tail", "64-bit extent recovery")
            os.ftruncate(f.fileno(), 4101)
            os.ftruncate(f.fileno(), 16384)
            require(os.pread(f.fileno(), 16384, 0) == dense[:4101] + bytes(16384 - 4101), "truncated data revived")
        try:
            tree.rmdir()
        except OSError as exc:
            require(exc.errno == errno.ENOTEMPTY, "unexpected rmdir error")
        else:
            raise RuntimeError("nonempty directory removed")
        huge.unlink()
        for name in names:
            (tree / name).unlink()
        tree.rmdir()
        archive.rmdir()
        (point / "incoming").rmdir()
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
    print(f"PASS {layout} FUSE nested move, 96 siblings, 4 MiB+ dense, 4 GiB+ sparse, fsync, replace, fsyncdir, SIGKILL, check, remount, truncate, unlink")


def legacy_readonly(directory, old):
    cli, fs = directory / "shora", directory / "shorafs"
    with tempfile.TemporaryDirectory(prefix="shorafs-v1-") as work:
        root = Path(work)
        point = root / "mount"
        point.mkdir()
        members = [root / f"disk-{i}" for i in range(2)]
        for member in members:
            subprocess.run([cli, "native-member-create", member, "1", "8", "16"], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([cli, "native-array-create", "mirror", "legacy", "5", *members], check=True)
        subprocess.run([cli, "native-volume-create", "files", "3", *members], check=True)
        subprocess.run([old, "mkfs", "files", *members], check=True)
        expected = b"format one" * 500
        with mounted(old, members, point) as daemon:
            (point / "old").write_bytes(expected)
            fd = os.open(point, os.O_DIRECTORY)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "legacy daemon did not stop")
        before = {p: p.read_bytes() for p in root.iterdir() if p.is_file()}
        subprocess.run([fs, "check", "files", *members], check=True)
        with mounted(fs, members, point):
            require((point / "old").read_bytes() == expected, "v1 recovery failed")
            try:
                (point / "new").write_bytes(b"unexpected")
            except OSError as exc:
                require(exc.errno == errno.EROFS, "unexpected legacy error")
            else:
                raise RuntimeError("v1 accepted a write")
        require(before == {p: p.read_bytes() for p in root.iterdir() if p.is_file()}, "v1 members modified")
        print("PASS legacy v1 journal recovery, read-only mount, byte-identical members")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("--legacy", type=Path, help="optional format 1 shorafs executable")
    args = parser.parse_args()
    if args.legacy:
        legacy_readonly(args.bin.resolve(strict=True), args.legacy.resolve(strict=True))
    for layout in ("raid0", "raid10", "raid5", "raid6"):
        run(args.bin.resolve(strict=True), layout)
