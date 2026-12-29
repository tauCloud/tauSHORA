#!/usr/bin/env python3
"""Format 3 or 4 permission and timestamp checks with disposable file members."""
import argparse
import errno
import json
import os
from pathlib import Path
import stat
import subprocess
import tempfile

from shorafs import bind_log, format_option, mounted, native_options, require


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


def pending_write(fs, root, members, point, logs):
    path = point / "pending"
    moved = point / "moved"
    scratch = root / "staged"
    size = 128 * 1024
    options = logs or ["--pipeline-writes", "--append-window-mib", "2", "--stage", scratch, str(4 << 20)]
    with mounted(fs, members, point, *options):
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
    if not logs:
        scratch.unlink()
    with mounted(fs, members[::-1], point, *logs, "--read-only"):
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


def bounded_export(cli, fs, members, point):
    folder = point / "export"
    name = b'recover-"\n-\xff'
    target = folder / os.fsdecode(name)
    high = (1 << 32) + 73
    data = bytes(range(256)) * 4100
    tail = b"high\0payload"
    with mounted(fs, members, point):
        folder.mkdir()
        with target.open("xb", buffering=0) as f:
            require(f.write(data) == len(data), "short export fixture")
            require(os.pwrite(f.fileno(), tail, high) == len(tail), "short sparse tail")
            os.fchmod(f.fileno(), 0o640)
            os.fsync(f.fileno())
        expected = snapshot(target)

    def offline(*args, paths=members, ok=True, stdout=subprocess.PIPE):
        result = subprocess.run([cli, "fs", *map(str, args), *paths[::-1]], stdout=stdout,
                                stderr=subprocess.PIPE, timeout=60)
        require(result.returncode == (0 if ok else 1), f"offline {args}: {result.stderr!r}")
        if not ok and stdout == subprocess.PIPE:
            require(not result.stdout, "output for an invalid range")
        return result.stdout

    raw = offline("list", "files")
    entries = [json.loads(line) for line in raw.splitlines()]
    require(entries[0]["ino"] == 1 and entries[0]["directory"], "missing format 3 root")
    parent, = (row for row in entries if row["name_hex"] == b"export".hex())
    entry, = (row for row in entries if row["name_hex"] == name.hex())
    require(parent["directory"] and not entry["directory"] and entry["parent"] == parent["ino"]
            and entry["size"] == high + len(tail), "wrong parent, size or type")
    fields = ("uid", "gid", "mode", "atime_ns", "mtime_ns", "ctime_ns")
    require(tuple(entry[k] for k in fields) == expected, "export changed the file attributes")
    ino = entry["ino"]
    require(offline("read", "files", ino, 0, len(data) + 13) == data + bytes(13), "chunk or hole mismatch")
    require(offline("read", "files", ino, high - 9, 9 + len(tail), paths=members[1:]) == bytes(9) + tail,
            "degraded read at a high offset")
    require(offline("read", "files", ino, entry["size"], 0) == b"", "zero byte read at EOF")
    for args in ((parent["ino"], 0, 0), (1, 0, 0), (0, 0, 0), (ino, high, len(tail) + 1),
                 (ino, entry["size"] + 1, 0), (ino, (1 << 64) - 1, 2), (ino, 1, (1 << 64) - 1)):
        offline("read", "files", *args, ok=False)
    if Path("/dev/full").is_char_device():
        with open("/dev/full", "wb", buffering=0) as sink:
            offline("read", "files", ino, 0, 1, ok=False, stdout=sink)
            offline("list", "files", ok=False, stdout=sink)
    require(offline("list", "files") == raw, "offline reads changed metadata")
    print("PASS streaming Format 3 metadata and exact sparse ranges without caches")
    damaged = members[0].with_name("unused-tier")
    for options in ([], ["--read-only", "--bounded"], ["--cache-bytes", "65536", "--read-only"],
                    ["--read-only", "--manual-only"], ["--read-only", "--read-ahead", "65536"],
                    ["--read-only", "--tier", damaged], ["--read-only", "--stage", damaged, "2097152"]):
        denied = subprocess.run([fs, "mount", "files", point, "--bounded", *options, *members],
                                capture_output=True, timeout=15)
        require(denied.returncode == 1 and not damaged.exists(), "unexpected bounded mount or scratch write")

    report_path = members[0].with_name("bounded.log")
    with report_path.open("xb") as output, mounted(fs, members[::-1], point, "--read-only", "--bounded",
                                                  "--workers", "4", "--request-stats", stats=output):
        original = point / "directory-cookies"
        tree, = (r for r in entries if r["name_hex"] == original.name.encode().hex())
        items = [(bytes.fromhex(r["name_hex"]), r["ino"], r["directory"]) for r in entries
                 if r["parent"] == tree["ino"]]
        require(len(items) == 261, "expected multiple getdents buffers")

        def remaining(it):
            return [(os.fsencode(row.name), row.inode(), row.is_dir(follow_symlinks=False)) for row in it]

        with os.scandir(original) as a, os.scandir(original) as b:
            first = remaining([next(a)])
            require(remaining(b) == items, "bounded enumeration altered another handle")
            require(first + remaining(a) == items, "bounded directory continuation")
        require(snapshot(target) == expected, "bounded file attributes")
        with target.open("rb", buffering=0) as source:
            fd = source.fileno()
            require(os.pread(fd, len(data), 0) == data, "bounded content")
            require(os.pread(fd, 2 << 20, high - (1 << 20)) == bytes(1 << 20) + tail, "bounded EOF")
            os.fsync(fd)
        require(snapshot(target) == expected, "bounded reads altered times")
        require(not (folder / "missing").exists(), "bounded lookup invented an inode")
        require(os.statvfs(point).f_flag & os.ST_RDONLY, "bounded mount writable")
        try:
            target.unlink()
        except OSError as error:
            require(error.errno == errno.EROFS, "unexpected read-only refusal")
        else:
            raise RuntimeError("bounded mount accepted unlink")
    stats = json.loads(report_path.read_text().splitlines()[-1])
    require(stats["bounded"] == 1 and stats["workers"] == 4, "missing bounded mount state")
    require(offline("list", "files") == raw, "bounded mount altered metadata")
    print("PASS bounded mount, sparse reads, independent directory handles and deactivation")



def run(directory, version, logged):
    cli, fs = directory / "shora", directory / "shorafs"
    with tempfile.TemporaryDirectory(prefix="shorafs-attrs-") as tmp:
        root = Path(tmp)
        point = root / "mount"
        point.mkdir()
        members = [root / f"disk-{i}" for i in range(4)]
        for member in members:
            subprocess.run([cli, "native-member-create", member, "4", "8", "16"], check=True,
                           stdout=subprocess.DEVNULL)
        subprocess.run([cli, "native-array-create", "raid10", "prototype", "5", *native_options(version, logged), *members], check=True)
        subprocess.run([cli, "native-volume-create", "files", "4" if version == 4 else "3", *members], check=True)
        subprocess.run([fs, "mkfs", "files", "--format", str(version), *members], check=True)
        logs = bind_log(cli, members, version, logged)
        with mounted(fs, members, point, *logs) as daemon:
            directory_snapshots(point)
            expected = exercise(point)
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "expected daemon kill")
        subprocess.run([fs, "check", "files", *logs, *members], check=True)
        final = point / "target" / "renamed"
        with mounted(fs, members[::-1], point, *logs, "--read-only"):
            for path, attrs in expected.items():
                require(snapshot(path) == attrs, f"attributes changed on remount for {path}")
            require(final.read_bytes() == b"payl", "remount content")
            with final.open("rb") as source:
                os.fsync(source.fileno())
            directory_fd = os.open(final.parent, os.O_RDONLY | os.O_DIRECTORY)
            try:
                os.fsync(directory_fd)
            finally:
                os.close(directory_fd)
            require(snapshot(final) == expected[final], "read-only mount advanced atime")
            try:
                final.chmod(0o600)
            except OSError as exc:
                require(exc.errno == errno.EROFS, "wrong error changing read-only metadata")
            else:
                raise RuntimeError("chmod on read-only mount succeeded")
        with mounted(fs, members[::-1], point, *logs):
            require(snapshot(final) == expected[final], "metadata changed after read-only mount")
            require(final.read_bytes() == b"payl", "read-write remount content")
        if version == 3:
            pending_write(fs, root, members, point, logs)
            if not logs:
                bounded_export(cli, fs, members, point)
    print(f"shoraFS Format {version} FUSE attributes passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--bin-dir", type=Path, required=True)
    format_option(parser)
    args = parser.parse_args()
    run(args.bin_dir.resolve(), args.format, args.logged)
