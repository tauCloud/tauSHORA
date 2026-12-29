#!/usr/bin/env python3
"""Remove and replace open files on mounted Format 3 or 4 volumes.

Uses fresh, disposable regular-file members only.
"""
import argparse
import errno
import os
import subprocess
import tempfile
import threading
import time
from contextlib import contextmanager
from pathlib import Path

from shorafs import bind_log, format_option, native_options


def require(ok, what):
    if not ok:
        raise RuntimeError(what)


def rejected(code, call, *args):
    try:
        call(*args)
    except OSError as exc:
        require(exc.errno == code, f"expected {errno.errorcode[code]}, got {exc}")
    else:
        raise RuntimeError(f"missing {errno.errorcode[code]}")


def fsync(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


@contextmanager
def mounted(binary, members, point, *options, log):
    daemon = subprocess.Popen([binary, "mount", "files", point, *options, *members], stderr=log)
    try:
        deadline = time.monotonic() + 30
        while not os.path.ismount(point):
            require(daemon.poll() is None and time.monotonic() < deadline, "mount failed")
            time.sleep(.05)
        yield daemon
    finally:
        killed = daemon.poll() is not None
        # -z only detaches the dead mount of a daemon that was killed.
        subprocess.run(["fusermount3", "-u", *(["-z"] if killed else []), point], check=True, timeout=30)
        try:
            code = daemon.wait(timeout=30)
        except subprocess.TimeoutExpired:
            daemon.kill()
            daemon.wait()
            raise
        require(killed or code == 0, f"daemon exited with {code}")


def used(point):
    s = os.statvfs(point)
    return (s.f_blocks - s.f_bfree) * s.f_frsize


def settled(point, want):
    """RELEASE and FORGET are asynchronous after close()."""
    deadline = time.monotonic() + 15
    while used(point) != want:
        require(time.monotonic() < deadline, f"space not reclaimed: {used(point)} instead of {want}")
        time.sleep(.02)


def replace_open(point):
    ref, lock = point / "ref", point / "sub" / "ref.lock"
    lock.parent.mkdir(exist_ok=True)
    ref.write_bytes(b"old")
    base = used(point)
    with ref.open("r+b", buffering=0) as held:
        path_only = os.open(ref, os.O_PATH)
        lock.write_bytes(b"new")
        os.replace(lock, ref)
        require(ref.read_bytes() == b"new" and not lock.exists(), "replacement not visible")
        require(os.pread(held.fileno(), 3, 0) == b"old", "held file changed")
        os.pwrite(held.fileno(), b"OLD and longer", 0)
        require(ref.read_bytes() == b"new", "write through the old handle reached the new file")
        require(os.pread(held.fileno(), 64, 0) == b"OLD and longer", "old handle lost its write")
        old, new = os.fstat(held.fileno()), ref.stat()
        require(old.st_nlink == 0 and new.st_nlink == 1 and old.st_ino != new.st_ino, "link counts")
        os.fsync(held.fileno())
        os.fchmod(held.fileno(), 0o640)
        os.ftruncate(held.fileno(), 3)
    require(os.fstat(path_only).st_ino == old.st_ino, "O_PATH reference lost the replaced file")
    os.close(path_only)
    settled(point, base)
    ref.unlink()
    lock.parent.rmdir()


def unlink_open(point, payload):
    path = point / "other"
    base = used(point)
    path.write_bytes(payload)
    first, second = path.open("r+b", buffering=0), path.open("rb", buffering=0)
    path.unlink()
    require(not path.exists() and "other" not in os.listdir(point), "removed name still visible")
    path.write_bytes(b"after")
    require(os.fstat(first.fileno()).st_nlink == 0, "link count of an unlinked file")
    os.pwrite(first.fileno(), b"before", 0)
    first.close()
    expected = b"before" + payload[6:]
    require(os.pread(second.fileno(), len(expected), 0) == expected, "first close lost the file")
    require(path.read_bytes() == b"after", "new file changed")
    require(used(point) >= base + len(payload), "space freed while the file was open")
    path.unlink()
    second.close()
    settled(point, base)


def errors(point):
    (point / "full").mkdir()
    (point / "empty").mkdir()
    (point / "file").write_bytes(b"x")
    (point / "full" / "child").write_bytes(b"y")
    with (point / "file").open("rb") as held:
        rejected(errno.ENOTEMPTY, os.rmdir, point / "full")
        rejected(errno.ENOTEMPTY, os.rename, point / "empty", point / "full")
        rejected(errno.EISDIR, os.rename, point / "file", point / "empty")
        rejected(errno.ENOTDIR, os.rename, point / "empty", point / "file")
        rejected(errno.EISDIR, os.unlink, point / "empty")
        rejected(errno.ENOENT, os.unlink, point / "none")
        rejected(errno.EPERM, os.link, point / "file", point / "alias")
        rejected(errno.EEXIST, os.link, point / "file", point / "full" / "child")
        require(held.read() == b"x" and os.stat(point / "file").st_nlink == 1, "rejected call changed the file")
    require(sorted(os.listdir(point)) == ["empty", "file", "full"], "rejected call changed the directory")
    for path in ("full/child", "file"):
        (point / path).unlink()
    for path in ("full", "empty"):
        (point / path).rmdir()


def contend(point, seconds):
    """A path that always exists must never fail to open or mix versions."""
    ref = point / "busy"
    ref.write_bytes(b"0" * 4096)
    base = used(point)
    stop, failures, opens = threading.Event(), [], [0] * 4

    def reader(i):
        try:
            while not stop.is_set():
                with ref.open("rb", buffering=0) as f:
                    first = os.pread(f.fileno(), 2048, 0)
                    second = os.pread(f.fileno(), 2048, 2048)
                require(len(first) == 2048 and first == second and len(set(first)) == 1, "mixed file versions")
                opens[i] += 1
        except Exception as exc:
            failures.append(exc)

    threads = [threading.Thread(target=reader, args=(i,)) for i in range(len(opens))]
    for t in threads:
        t.start()
    replaced = 0
    deadline = time.monotonic() + seconds
    try:
        while time.monotonic() < deadline and not failures:
            lock = point / "busy.lock"
            lock.write_bytes(bytes([replaced % 251]) * 4096)
            os.replace(lock, ref)
            replaced += 1
    finally:
        stop.set()
        for t in threads:
            t.join()
    require(not failures, f"reader failed after {replaced} replacements: {failures[:1]}")
    require(replaced > 20 and min(opens) > 20, "no contention")
    settled(point, base)
    ref.unlink()
    return replaced, sum(opens)


def run(binaries, layout, options, seconds):
    cli, fs = binaries / "shora", binaries / "shorafs"
    with tempfile.TemporaryDirectory(prefix="shorafs-unlink-") as temporary:
        root = Path(temporary)
        point = root / "mount"
        point.mkdir()
        members = [root / f"disk-{i}" for i in range(4)]
        quiet = dict(check=True, stdout=subprocess.DEVNULL, timeout=60)
        for member in members:
            subprocess.run([cli, "native-member-create", member, "4", "12", "16"], **quiet)
        subprocess.run([cli, "native-array-create", layout, "prototype", "6", *native_options(options.format, options.logged), *members], **quiet)
        subprocess.run([cli, "native-volume-create", "files", "6", *members], **quiet)
        subprocess.run([fs, "mkfs", "files", "--format", str(options.format), *members], **quiet)

        logs = bind_log(cli, members, options.format, options.logged)

        def flags(n):
            stage = ["--pipeline-writes", "--stage", root / f"stage-{n}", "4194304"] if options.stage else []
            return logs + stage + ["--workers", str(options.workers)] + (["--fair-requests"] if options.fair else [])

        payload = os.urandom(3 * 2**20)
        with (root / "daemon.log").open("ab") as log:
            with mounted(fs, members, point, *flags(0), log=log) as daemon:
                replace_open(point)
                unlink_open(point, payload)
                errors(point)
                replaced, opens = contend(point, seconds)
                # Leave one removed and one replaced file open, make both
                # changes durable, then lose the process.
                keep = point / "keep"
                keep.write_bytes(b"first")
                fsync(keep)
                fsync(point)
                base = used(point)
                gone = point / "gone"
                gone.write_bytes(payload)
                held = [gone.open("rb"), keep.open("rb")]
                gone.unlink()
                (point / "next").write_bytes(b"other")
                fsync(point / "next")
                os.replace(point / "next", keep)
                fsync(point)
                require(used(point) >= base + len(payload), "missing unlinked data")
                daemon.kill()
                daemon.wait(timeout=10)
                for f in held:
                    f.close()
            subprocess.run([fs, "check", "files", *logs, *members], **quiet)
            modes = [[*logs, "--read-only"]]
            if options.format == 3 and not logs:
                subprocess.run([fs, "check", "files", "--bounded", *members], **quiet)
                modes.append(["--read-only", "--bounded"])
            for extra in modes:
                with mounted(fs, members, point, *extra, log=log):
                    require(os.listdir(point) == ["keep"] and keep.read_bytes() == b"other", "read-only recovery")
                    require(used(point) >= base + len(payload), "read-only mount changed the volume")
            for n in (1, 2):
                with mounted(fs, members, point, *flags(n), log=log):
                    require(os.listdir(point) == ["keep"] and keep.read_bytes() == b"other", "recovered names")
                    require(keep.stat().st_nlink == 1, "recovered link count")
                    settled(point, base)
        subprocess.run([fs, "check", "files", *logs, *members], **quiet)
        print(f"{layout}: {replaced} replacements against {opens} opens, unlinked files recovered", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", type=Path, required=True, help="directory with shora and shorafs")
    parser.add_argument("--layout", choices=["raid0", "raid10", "raid5", "raid6"], action="append")
    parser.add_argument("--stage", action="store_true")
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--fair", action="store_true", help="use the fair request queue")
    parser.add_argument("--seconds", type=float, default=4)
    format_option(parser)
    args = parser.parse_args()
    if args.logged and args.stage:
        parser.error("--stage cannot be used with --logged")
    for name in args.layout or ["raid10"]:
        run(args.bin.resolve(), name, args, args.seconds)
