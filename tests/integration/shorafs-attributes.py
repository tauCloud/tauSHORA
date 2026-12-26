#!/usr/bin/env python3
"""Format 3 permission and timestamp checks with disposable file members."""
import argparse
import errno
import os
from pathlib import Path
import stat
import subprocess
import tempfile

from shorafs import mounted, require


def snapshot(path):
    result = path.stat()
    return (result.st_uid, result.st_gid, stat.S_IMODE(result.st_mode),
            result.st_atime_ns, result.st_mtime_ns, result.st_ctime_ns)


def denied(operation):
    try:
        operation()
    except PermissionError as exc:
        require(exc.errno in (errno.EACCES, errno.EPERM), "wrong permission error")
        return
    raise RuntimeError("permission check bypassed")


def pending_write(fs, root, members, point):
    path = point / "pending"
    moved = point / "moved"
    scratch = root / "staged"
    size = 128 * 1024
    with mounted(fs, members, point, "--pipeline-writes", "--append-window-mib", "2",
                 "--stage", scratch, str(4 << 20)):
        with path.open("xb", buffering=0) as f:
            fd = f.fileno()
            for count in (size, 4096):
                os.fchmod(fd, 0o6750)
                os.fsync(fd)
                require(snapshot(path)[2] == 0o6750, "expected set-ID bits before writing")
                require(os.pwrite(fd, bytes([count // 4096]) * count, 0) == count, "short overwrite")
                require(stat.S_IMODE(os.fstat(fd).st_mode) == snapshot(path)[2] == 0o750,
                        "visible write retained old mode before sync")
                os.fsync(fd)
                require(snapshot(path)[2] == 0o750, "sync restored old mode")
        path.rename(moved)
    scratch.unlink()
    with mounted(fs, members[::-1], point, "--read-only"):
        require(snapshot(moved)[2] == 0o750, "cache loss restored old mode")
        require(moved.read_bytes() == bytes([1]) * 4096 + bytes([32]) * (size - 4096),
                "cache loss changed overwritten content")


def directory_snapshots(point):
    folder = point / "directory-cookies"
    folder.mkdir()
    # More than one libc readdir buffer. Mutate names beyond its first read.
    names = [f"{i:03}" + "x" * 252 for i in range(260)]
    for name in names:
        (folder / name).touch()
    expected = [(name, (folder / name).stat().st_ino) for name in names]

    def pairs(entries):
        return [(entry.name, entry.inode()) for entry in entries]

    with os.scandir(folder) as first, os.scandir(folder) as second:
        begin = pairs([next(first)])
        other = pairs([next(second)])
        os.replace(folder / names[192], folder / names[256])
        (folder / names[192]).mkdir()
        (folder / names[193]).unlink()
        (folder / names[193]).touch()
        (folder / "new").touch()
        require(begin + pairs(first) == expected, "directory changed after rename or same-name reuse")
        require(other + pairs(second) == expected, "second directory snapshot changed")
    with os.scandir(folder) as entries:
        current = pairs(entries)
    require([name for name, _ in current] == names + ["new"], "fresh directory order")
    require(current[256][1] == expected[192][1] and current[192][1] != expected[192][1]
            and current[193][1] != expected[193][1], "stale inode after replacement")
    require((folder / names[192]).is_dir(), "stale type after replacement")


def exercise(point):
    uid, gid = os.geteuid(), os.getegid()
    require(snapshot(point)[:3] == (uid, gid, 0o700), "format owner and mode")
    folder = point / "source"
    target = point / "target"
    original = folder / "original"
    final = target / "renamed"
    previous = os.umask(0o027)
    try:
        folder.mkdir(mode=0o777)
        target.mkdir(mode=0o700)
        original.write_bytes(b"payload")
    finally:
        os.umask(previous)
    require(snapshot(folder)[:3] == (uid, gid, 0o750), "mkdir owner or umask")
    require(snapshot(original)[:3] == (uid, gid, 0o640), "create owner or umask")
    require(not os.access(original, os.X_OK), "execute check bypassed")
    original.chmod(0o750)
    require(os.access(original, os.X_OK), "chmod did not enable execute")
    original.chmod(0o400)
    if uid:
        denied(lambda: original.open("r+b"))
        denied(lambda: os.chown(original, 0, gid))
    original.chmod(0o600)
    with original.open("r+b", buffering=0) as handle:
        os.ftruncate(handle.fileno(), 4)
        os.fsync(handle.fileno())
    require(original.read_bytes() == b"payl", "truncate or read")
    stamp = (-123456789, 1_600_000_000_123_456_789)
    os.utime(original, ns=stamp)
    before = snapshot(original)
    require(before[3:5] == stamp and before[5] > stamp[1], "signed timestamp or ctime")
    require(original.read_bytes() == b"payl", "read after utimens")
    after = snapshot(original)
    require(after[3] > stamp[1] and after[4:] == before[4:], "relatime changed mtime or ctime")
    os.utime(original)
    require(snapshot(original)[4] > stamp[1], "utimens NOW")
    os.utime(folder, ns=stamp)
    os.utime(target, ns=stamp)
    os.rename(original, final)
    require(snapshot(folder)[4] > stamp[1] and snapshot(target)[4] > stamp[1], "rename parent timestamps")
    if uid == 0:
        os.chown(target, 0, 12345)
        target.chmod(0o2750)
        inherited = target / "child"
        inherited.mkdir()
        require(snapshot(inherited)[1] == 12345 and snapshot(inherited)[2] & stat.S_ISGID,
                "setgid directory inheritance")
        os.chown(final, 12345, 23456)
        require(snapshot(final)[:2] == (12345, 23456), "chown")
    else:
        os.chown(final, uid, gid)
    point.chmod(0o750)
    final.chmod(0o640)
    os.utime(final, ns=stamp)
    for path in (final, folder, target, point):
        fd = os.open(path, os.O_RDONLY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    return {p: snapshot(p) for p in (point, folder, target, final)}


def run(directory):
    cli, fs = directory / "shora", directory / "shorafs"
    with tempfile.TemporaryDirectory(prefix="shorafs-attrs-") as tmp:
        root = Path(tmp)
        point = root / "mount"
        point.mkdir()
        members = [root / f"disk-{i}" for i in range(4)]
        for member in members:
            subprocess.run([cli, "native-member-create", member, "4", "8", "16"], check=True,
                           stdout=subprocess.DEVNULL)
        subprocess.run([cli, "native-array-create", "raid10", "prototype", "5", *members], check=True)
        subprocess.run([cli, "native-volume-create", "files", "3", *members], check=True)
        subprocess.run([fs, "mkfs", "files", "--format", "3", *members], check=True)
        with mounted(fs, members, point) as daemon:
            directory_snapshots(point)
            expected = exercise(point)
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "expected daemon kill")
        subprocess.run([fs, "check", "files", *members], check=True)
        final = point / "target" / "renamed"
        with mounted(fs, members[::-1], point, "--read-only"):
            for path, attrs in expected.items():
                require(snapshot(path) == attrs, f"attributes changed on remount for {path}")
            require(final.read_bytes() == b"payl", "remount content")
            require(snapshot(final) == expected[final], "read-only mount advanced atime")
            try:
                final.chmod(0o600)
            except OSError as exc:
                require(exc.errno == errno.EROFS, "wrong error changing read-only metadata")
            else:
                raise RuntimeError("chmod on read-only mount succeeded")
        with mounted(fs, members[::-1], point):
            require(snapshot(final) == expected[final], "metadata changed after read-only mount")
            require(final.read_bytes() == b"payl", "read-write remount content")
        pending_write(fs, root, members, point)
    print("shoraFS Format 3 FUSE attributes passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--bin-dir", type=Path, required=True)
    run(parser.parse_args().bin_dir.resolve())
