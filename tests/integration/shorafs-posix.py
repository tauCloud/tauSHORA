#!/usr/bin/env python3
"""Linux syscall checks in a temporary directory or a private Format 3 or 4 mount."""
import argparse
import ctypes
import errno
import fcntl
import mmap
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile

from shorafs import bind_log, format_option, mounted, native_options, require

LIBC = ctypes.CDLL(None, use_errno=True)
PAGE = 4096
KEEP, PUNCH, ZERO = 1, 2, 16
NOREPLACE, EXCHANGE = 1, 2
AT_FDCWD = -100


def call(fn, *args):
    if fn(*args) < 0:
        code = ctypes.get_errno()
        raise OSError(code, os.strerror(code), fn.__name__)


def allocate(fd, flags, offset, length):
    call(LIBC.fallocate, fd, flags, ctypes.c_int64(offset), ctypes.c_int64(length))


def rename(src, dest, flags):
    call(LIBC.renameat2, AT_FDCWD, os.fsencode(src), AT_FDCWD, os.fsencode(dest), flags)


def rejected(code, fn, *args):
    try:
        fn(*args)
    except OSError as exc:
        require(exc.errno == code, f"{fn.__name__} expected {errno.errorcode[code]}, got {exc}")
    else:
        raise RuntimeError(f"{fn.__name__} accepted {args}")


def sparse(root, baseline):
    path = root / "ranges"
    copy = root / "copy"
    data = b"x" * (6 * PAGE)
    with path.open("x+b", buffering=0) as f, copy.open("x+b", buffering=0) as other:
        fd, out = f.fileno(), other.fileno()
        rejected(errno.ENXIO, os.lseek, fd, 0, os.SEEK_HOLE)
        os.ftruncate(fd, 8 * PAGE)
        rejected(errno.ENXIO, os.lseek, fd, 0, os.SEEK_DATA)
        require(os.pwrite(fd, data, PAGE) == len(data), "short sparse write")
        os.fsync(fd)
        require(os.lseek(fd, 0, os.SEEK_DATA) == PAGE, "leading hole")
        require(os.lseek(fd, PAGE + 5, os.SEEK_HOLE) == 7 * PAGE, "end of data")
        require(os.lseek(fd, 7 * PAGE, os.SEEK_HOLE) == 7 * PAGE, "trailing hole")
        rejected(errno.ENXIO, os.lseek, fd, 8 * PAGE, os.SEEK_DATA)
        rejected(errno.ENXIO, os.lseek, fd, 8 * PAGE, os.SEEK_HOLE)
        blocks = os.fstat(fd).st_blocks
        # Prime the mount's per-handle read window across the next edit.
        for i in (1, 2):
            require(os.pread(fd, PAGE, i * PAGE) == b"x" * PAGE, "prime read window")
        allocate(fd, KEEP | PUNCH, 3 * PAGE, 2 * PAGE)
        require(os.pread(fd, PAGE, 3 * PAGE) == bytes(PAGE), "stale read after punch")
        require(os.fstat(fd).st_blocks < blocks and os.fstat(fd).st_size == 8 * PAGE, "punch allocation")
        require(os.lseek(fd, PAGE, os.SEEK_HOLE) == 3 * PAGE, "punched hole")
        require(os.lseek(fd, 3 * PAGE, os.SEEK_DATA) == 5 * PAGE, "data after punch")
        allocate(fd, KEEP | PUNCH, 2 * PAGE - 3, 3 * PAGE + 10)
        expected = bytes(PAGE) + b"x" * (PAGE - 3) + bytes(3 * PAGE + 10) + b"x" * (2 * PAGE - 7) + bytes(PAGE)
        require(os.pread(fd, 9 * PAGE, 0) == expected, "unaligned punch damaged edges")
        allocate(fd, ZERO | KEEP, 3 * PAGE, PAGE)
        allocate(fd, ZERO, 8 * PAGE - 5, 17)
        expected += bytes(12)
        require(os.pread(fd, 9 * PAGE, 0) == expected, "zero range or extension")
        if not baseline:
            for flags in (0, KEEP, 8, 32, 64):
                rejected(errno.EOPNOTSUPP, allocate, fd, flags, PAGE, PAGE)
            rejected(errno.EOPNOTSUPP, allocate, fd, ZERO | KEEP, len(expected), PAGE)
        rejected(errno.EINVAL, os.copy_file_range, fd, fd, PAGE, 0, 5)
        require(os.copy_file_range(fd, out, 7, len(expected), 0) == 0, "copy at EOF")
        done = 0
        while done < len(expected):
            count = os.copy_file_range(fd, out, len(expected) + 1, done, 9 + done)
            require(count > 0, "copy made no progress")
            done += count
        require(done == len(expected) and os.pread(out, 9 * PAGE, 0) == bytes(9) + expected, "copy data")
        os.fdatasync(out)
        os.fsync(fd)
    return expected


def namespace(root, baseline):
    before = os.statvfs(root)
    require(0 <= before.f_bavail <= before.f_bfree <= before.f_blocks and before.f_namemax == 255,
            "statfs block counts or name limit")
    require(0 < before.f_ffree <= before.f_files, "statfs inode counts")
    path = root / ("x" * 255)
    os.mknod(path, stat.S_IFREG | 0o600)
    require(path.is_file() and path.stat().st_nlink == 1, "regular mknod")
    if not baseline:
        require(os.statvfs(root).f_ffree < before.f_ffree, "statfs ignored inode allocation")
    long = root / ("x" * 256)
    rejected(errno.ENAMETOOLONG, os.stat, long)
    rejected(errno.ENAMETOOLONG, os.mkdir, long)
    rejected(errno.ENAMETOOLONG, os.open, long, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o600)
    rejected(errno.ENAMETOOLONG, os.rename, path, long)
    link, sym, fifo = root / "link", root / "sym", root / "fifo"
    if baseline:
        os.link(path, link)
        os.symlink(path.name, sym)
        os.mkfifo(fifo)
        os.setxattr(path, "user.test", b"data")
        require(sym.samefile(link) and fifo.is_fifo() and os.getxattr(path, "user.test") == b"data", "baseline types")
        with os.fdopen(os.open(root, os.O_TMPFILE | os.O_RDWR, 0o600), "w+b") as tmp:
            require(os.fstat(tmp.fileno()).st_nlink == 0, "named temporary inode")
    else:
        rejected(errno.EPERM, os.link, path, link)
        rejected(errno.EPERM, os.symlink, path.name, sym)
        rejected(errno.EOPNOTSUPP, os.mkfifo, fifo)
        rejected(errno.EOPNOTSUPP, os.setxattr, path, "user.test", b"data")
        rejected(errno.EOPNOTSUPP, os.getxattr, path, "user.test")
        rejected(errno.EOPNOTSUPP, os.removexattr, path, "user.test")
        rejected(errno.EOPNOTSUPP, os.open, root, os.O_TMPFILE | os.O_RDWR, 0o600)
    folder = root / "sticky"
    folder.mkdir()
    folder.chmod(0o1700)
    require(folder.stat().st_mode & stat.S_ISVTX, "sticky bit lost")
    target = folder / "target"
    target.mkdir()
    (target / "child").touch()
    rejected(errno.EEXIST, rename, path, target, NOREPLACE)
    rejected(errno.ENOENT, rename, path, folder / "absent", EXCHANGE)
    rejected(errno.EINVAL, rename, path, target, NOREPLACE | EXCHANGE)
    with path.open("rb") as held:
        rename(path, target, EXCHANGE)
        require((path / "child").is_file() and target.stat().st_ino == os.fstat(held.fileno()).st_ino,
                "exchange lost subtree or open inode")
    rename(target, folder / "moved", NOREPLACE)
    rename(folder / "moved", target, NOREPLACE)
    for parent in (folder, root):
        fd = os.open(parent, os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)


def metadata(root, baseline):
    path = root / "metadata"
    with path.open("x+b", buffering=0) as f:
        fd = f.fileno()
        os.fchmod(fd, 0o6750)
        os.write(fd, b"a" * PAGE)
        if not baseline or os.geteuid():
            require(stat.S_IMODE(os.fstat(fd).st_mode) == 0o750, "write retained set-ID")
        os.fchmod(fd, 0o6750)
        os.fchown(fd, os.geteuid(), os.getegid())
        require(stat.S_IMODE(os.fstat(fd).st_mode) == 0o750, "chown retained set-ID")
        stamp = (-123456789, 1_600_000_000_123_456_789)
        os.utime(fd, ns=stamp)
        st = os.fstat(fd)
        require((st.st_atime_ns, st.st_mtime_ns) == stamp, "explicit nanoseconds")
        # timespec[2] on 64-bit Linux. Preserve atime and set mtime to now.
        times = (ctypes.c_long * 4)(0, (1 << 30) - 2, 0, (1 << 30) - 1)
        call(LIBC.utimensat, AT_FDCWD, os.fsencode(path), times, 0)
        st = os.fstat(fd)
        require(st.st_atime_ns == stamp[0] and st.st_mtime_ns > stamp[1], "UTIME_OMIT or UTIME_NOW")
        os.fsync(fd)
        with mmap.mmap(fd, PAGE, flags=mmap.MAP_PRIVATE) as view:
            view[0] = 66
            require(os.pread(fd, 1, 0) == b"a", "private map changed file")
        if baseline:
            with mmap.mmap(fd, PAGE, flags=mmap.MAP_SHARED) as view:
                view[0] = 67
                view.flush()
        else:
            rejected(errno.ENODEV, mmap.mmap, fd, PAGE, mmap.MAP_SHARED)
        # A new open description in another process must conflict with both locks.
        for lock in (fcntl.lockf, fcntl.flock):
            lock(fd, fcntl.LOCK_EX)
            pid = os.fork()
            if not pid:
                try:
                    with path.open("r+b") as child:
                        lock(child, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except OSError as exc:
                    os._exit(0 if exc.errno in (errno.EAGAIN, errno.EACCES) else 2)
                os._exit(1)
            require(os.waitpid(pid, 0)[1] == 0, "conflicting lock succeeded")
            lock(fd, fcntl.LOCK_UN)
    fd = os.open(path, os.O_RDONLY | os.O_DIRECT)
    try:
        with mmap.mmap(-1, PAGE) as buf:
            require(os.preadv(fd, [buf], 0) == PAGE and buf[1:] == b"a" * (PAGE - 1), "direct read")
    finally:
        os.close(fd)


def directory(root, baseline):
    folder = root / "listing"
    folder.mkdir()
    names = [f"{i:03}" + "z" * 252 for i in range(160)]
    for name in names:
        (folder / name).touch()
    with os.scandir(folder) as entries:
        first = next(entries).name
        (folder / names[-1]).unlink()
        (folder / "added").touch()
        seen = [first] + [entry.name for entry in entries]
    if not baseline:
        require(seen == names, "open directory changed after mutation")
    require(set(os.listdir(folder)) == set(names[:-1] + ["added"]), "stale new directory")


def exercise(root, baseline):
    expected = sparse(root, baseline)
    namespace(root, baseline)
    metadata(root, baseline)
    directory(root, baseline)
    return expected


def run(binary, version, logged):
    cli, fs = binary / "shora", binary / "shorafs"
    with tempfile.TemporaryDirectory(prefix="shorafs-posix-") as tmp:
        root = Path(tmp)
        point = root / "mount"
        point.mkdir()
        members = [root / f"disk-{i}" for i in range(4)]
        quiet = dict(check=True, stdout=subprocess.DEVNULL, timeout=60)
        for member in members:
            subprocess.run([cli, "native-member-create", member, "4", "8", "16"], **quiet)
        subprocess.run([cli, "native-array-create", "raid10", "prototype", "5", *native_options(version, logged), *members], **quiet)
        subprocess.run([cli, "native-volume-create", "files", "4" if version == 4 else "3", *members], **quiet)
        subprocess.run([fs, "mkfs", "files", "--format", str(version), *members], **quiet)
        logs = bind_log(cli, members, version, logged)
        with mounted(fs, members, point, *logs, "--read-ahead", "65536") as daemon:
            expected = exercise(point, False)
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "daemon kill")
        subprocess.run([fs, "check", "files", *logs, *members], **quiet)
        with mounted(fs, members[::-1], point, *logs, "--read-only", *(["--bounded"] if version == 3 and not logs else [])):
            require((point / "ranges").read_bytes() == expected, "range recovery")
            require((point / "copy").read_bytes() == bytes(9) + expected, "copy recovery")
            require((point / ("x" * 255) / "child").is_file() and (point / "sticky/target").is_file(),
                    "exchange recovery")
            with (point / "ranges").open("rb") as f:
                require(os.lseek(f.fileno(), 0, os.SEEK_DATA) == PAGE, "bounded seek")
    print("PASS mounted shoraFS Linux operations and recovery")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    where = parser.add_mutually_exclusive_group(required=True)
    where.add_argument("--baseline", type=Path, help="parent for a disposable local test directory")
    where.add_argument("--bin-dir", type=Path, help="directory containing shora and shorafs")
    parser.add_argument("--inside", action="store_true", help=argparse.SUPPRESS)
    format_option(parser)
    args = parser.parse_args()
    if args.baseline:
        with tempfile.TemporaryDirectory(dir=args.baseline, prefix="posix-") as tmp:
            exercise(Path(tmp), True)
        print("PASS local Linux baseline")
    elif not Path("/dev/fuse").is_char_device():
        sys.exit("mounted test requires /dev/fuse")
    elif not args.inside:
        # Only the invoking user is mapped. The host mount table is never modified.
        os.execvp("unshare", ["unshare", "--map-root-user", "--mount", "--propagation", "private",
                              sys.executable, __file__, "--inside", *(["--logged"] if args.logged else []), "--format", str(args.format), "--bin-dir", str(args.bin_dir.resolve())])
    else:
        run(args.bin_dir.resolve(), args.format, args.logged)
