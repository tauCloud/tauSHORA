#!/usr/bin/env python3
"""Format 4 library recovery and Format 3 live mounts on disposable members."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

from shorafs import mounted, require


def fixture(bindir, root):
    cli, fs = bindir / "shora", bindir / "shorafs"
    members = [root / f"disk-{i}" for i in range(4)]
    quiet = dict(check=True, stdout=subprocess.DEVNULL, timeout=240)
    for member in members:
        subprocess.run([cli, "native-member-create", member, "4", "16", "32", "4096"], **quiet)
    subprocess.run([cli, "native-array-create", "raid10", "versions", "8", "--format", "9", *members], **quiet)
    subprocess.run([cli, "native-volume-create", "files", "8", *members], **quiet)
    return fs, members


def sync(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def identity(path):
    st = path.stat()
    return st.st_ino, st.st_size, st.st_mode, st.st_mtime_ns, st.st_ctime_ns


def library(bindir, root):
    fs, members = fixture(bindir, root)
    helper = bindir / "shora_test_history"
    point = root / "mnt"
    point.mkdir()

    def image():
        def digest(path):
            with path.open("rb") as f:
                return hashlib.file_digest(f, "sha256").digest()
        return [digest(path) for path in members]

    subprocess.run([helper, "seed"], cwd=root, check=True, timeout=240)
    before = image()
    subprocess.run([helper, "verify"], cwd=root, check=True, timeout=240)
    subprocess.run([fs, "check", "files", *members[::-1]], check=True, timeout=240)
    for flags in ([], ["--read-only"], ["--pipeline-writes"]):
        probe = subprocess.run([fs, "mount", "files", point, *flags, *members],
                               capture_output=True, timeout=30)
        require(probe.returncode and b"unknown shoraFS format" in probe.stderr, probe.stderr)
        require(not point.is_mount(), "unexpected Format 4 mount")
    require(image() == before, "read-only verification or refused mount changed media")
    print("PASS Format 4 keep and release, restart, read-only check and mount refusal")


def exercise(bindir, root):
    fs, members = fixture(bindir, root)
    subprocess.run([fs, "mkfs", "files", "--format", "3", *members], check=True, timeout=240)
    point = root / "mnt"
    point.mkdir()
    old, new = point / "before", point / "after"
    page = 4096
    original = b"".join(i.to_bytes(4, "little") * 1024 for i in range(2048))
    expected = bytearray(original)
    with mounted(fs, members, point, "--pipeline-writes", "--cache-bytes", "0") as daemon:
        old.mkdir()
        path = old / "data"
        require(path.write_bytes(original) == len(original), "short fill")
        sync(path)
        offset = 1025 * page
        with path.open("r+b", buffering=0) as f:
            for value in (11, 22, 33):
                patch = bytes([value]) * page
                require(os.pwrite(f.fileno(), patch, offset) == page, "short overwrite")
                expected[offset:offset + page] = patch
            os.fsync(f.fileno())
            require(path.read_bytes() == expected, "middle overwrite damaged live edges")
            end = offset + page + 13
            os.ftruncate(f.fileno(), end)
            os.ftruncate(f.fileno(), len(original))
            expected[end:] = bytes(len(original) - end)
            os.fsync(f.fileno())
        path.chmod(0o640)
        old.rename(new)
        path = new / "data"
        before = identity(path)
        report = json.loads(subprocess.check_output([fs, "gc", path], timeout=240))
        require(report["resets"] and report["relocated"], "no live evacuation")
        require(identity(path) == before and path.read_bytes() == expected, "relocation changed live file")
        # Hold a replaced file and lose the daemon after
        # sync. The next mount must resolve the new occupant of its name.
        target = new / "saved"
        target.write_bytes(b"prior")
        with target.open("rb", buffering=0) as held:
            os.replace(path, target)
            require(held.read() == b"prior" and os.fstat(held.fileno()).st_nlink == 0, "wrong orphan")
            require(path.write_bytes(b"replacement") == 11, "short replacement")
            require(path.stat().st_ino != before[0], "reused inode")
            for entry in (path, target, new, point):
                sync(entry)
            durable = identity(target)
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "writer did not exit")
    subprocess.run([fs, "check", "files", *members], check=True, timeout=240)
    for options in (["--read-only", "--bounded"], []):
        with mounted(fs, members[::-1], point, *options):
            require(not old.exists() and sorted(os.listdir(new)) == ["data", "saved"], "stale name")
            require(identity(target) == durable and target.read_bytes() == expected, "wrong recovered version")
            require(path.read_bytes() == b"replacement", "wrong replacement")
    # Repeat the clipped-page case without a volatile append window.
    with mounted(fs, members, point):
        with target.open("r+b", buffering=0) as held:
            target.unlink()
            require(os.fstat(held.fileno()).st_nlink == 0, "linked orphan")
            marker = b"x" * page
            require(os.pwrite(held.fileno(), marker, 0) == page, "short orphan write")
            os.ftruncate(held.fileno(), 17)
            os.ftruncate(held.fileno(), page)
            os.fsync(held.fileno())
            require(held.read() == marker[:17] + bytes(page - 17), "stale bytes after growth")
        sync(new)
    # Reopen before measuring so a late orphan release cannot change
    # the free block count during collection.
    with mounted(fs, members, point):
        churn = new / "churn"
        churn.write_bytes(original)
        sync(churn)
        baseline = os.statvfs(point).f_bfree
        for value in (91, 92):
            with churn.open("r+b", buffering=0) as f:
                block = bytes([value]) * page
                require(os.pwrite(f.fileno(), block, page) == page, "short GC overwrite")
                os.fsync(f.fileno())
            subprocess.run([fs, "gc", churn], check=True, timeout=240)
            require(os.statvfs(point).f_bfree == baseline, "GC charged displaced pages")
        sync(new)
    with mounted(fs, members, point, "--read-only"):
        require(not target.exists() and path.read_bytes() == b"replacement", "orphan reappeared")
        require(churn.read_bytes() == original[:page] + block + original[2 * page:], "GC changed live bytes")
    print("PASS Format 3 live edges, GC, clipped tail, rename, name reuse and cold recovery")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--offline", action="store_true", help="skip Format 3 FUSE mounts")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="shorafs-versions-") as directory:
        library(args.bindir.resolve(), Path(directory))
    if not args.offline:
        with tempfile.TemporaryDirectory(prefix="shorafs-live-") as directory:
            exercise(args.bindir.resolve(), Path(directory))
