#!/usr/bin/env python3
"""Crash a disposable FUSE writer and test offline operations against its final journal group."""

import argparse
import hashlib
import json
import mmap
import os
from pathlib import Path
import struct
import subprocess
import tempfile

from shorafs import mounted, require


def last_group(members):
    """Find the most recent journal copies in the empty test array with a known payload."""
    records = {}
    for path in members:
        with path.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as image:
            pos = image.find(b"TSJRNL01")
            while pos >= 0:
                require(pos % 4096 == 0, "unexpected journal header offset")
                epoch_lsn = struct.unpack_from("<QQ", image, pos + 32)
                records.setdefault(epoch_lsn, []).append((path, pos))
                pos = image.find(b"TSJRNL01", pos + 4096)
    require(records, "no journal group")
    copies = records[max(records)]
    require(len(copies) == len({p for p, _ in copies}) == 2, "expected two RAID5 copies")
    return copies


def toggle_header(path, offset):
    with path.open("r+b", buffering=0) as f:
        f.seek(offset)
        value = f.read(1)
        require(value in (b"T", b"t"), "unexpected fixture header")
        f.seek(offset)
        f.write(bytes([value[0] ^ 32]))
        os.fsync(f.fileno())


def snapshot(members):
    result = []
    for path in members:
        with path.open("rb") as f:
            result.append(hashlib.file_digest(f, "sha256").digest())
    return result


def exercise(bindir, native, version):
    cli, fs = bindir / "shora", bindir / "shorafs"
    with tempfile.TemporaryDirectory(prefix="shorafs-history-") as workspace:
        root = Path(workspace)
        point = root / "mount"
        point.mkdir()
        members = [root / f"disk-{i}" for i in range(4)]

        def call(*args, fail=False):
            proc = subprocess.run(list(map(str, args)), capture_output=True, timeout=120)
            require(proc.returncode == int(fail), f"unexpected exit for {args[1:3]} {proc.stderr!r}")
            return proc

        for path in members:
            call(cli, "native-member-create", path, 1, 16, 32, 4096)
        call(cli, "native-array-create", "raid5", "history", 8, "--format", native, *members)
        call(cli, "native-volume-create", "files", 5, *members)
        call(cli, "native-volume-create", "blank", 1, *members)
        call(fs, "mkfs", "files", "--format", version, "--metadata-pages", 96, *members)
        data = b"A" * 4096
        with mounted(fs, members, point) as daemon:
            with (point / "record").open("xb", buffering=0) as f:
                require(f.write(data) == len(data), "short write")
                os.fsync(f.fileno())
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "writer did not exit")

        copies = last_group(members)
        grow = (cli, "fs", "grow", "files", "--metadata-pages", 128)
        require(json.loads(call(*grow, *members).stdout)["changed"], "growth should be possible")
        require(json.loads(call(cli, "fs", "media", *members).stdout)["clean"], "expected healthy replay")
        operations = [(cli, "fs", "fsck", "files", "--repair"), grow, (*grow, "--apply"),
                      (fs, "grow", "files", "--metadata-pages", 128), (fs, "mkfs", "blank")]
        if version == 2:
            operations.append((fs, "upgrade", "files"))
        if native == 8:
            operations.append((cli, "native-migrate-v9", root / "migrated"))

        for index, location in enumerate(copies):
            toggle_header(*location)
            before = snapshot(members)
            report = json.loads(call(cli, "fs", "media", *members, fail=True).stdout)
            require(report["journal_errors"] and bool(report["uncorrectable"]) == bool(index),
                    "expected repairable copy loss followed by uncertain suffix")
            for operation in operations:
                refused = call(*operation, *reversed(members), fail=True)
                require(b"uncertain or damaged native journal" in refused.stderr, f"wrong refusal {operation}")
            if index:
                call(cli, "fs", "media", "--repair", *members, fail=True)
            require(not (root / "migrated").exists() and snapshot(members) == before,
                    "offline refusal changed history")

        # Restore one known-good copy in this test fixture. The normal
        # explicit repair then has a valid source for the second copy.
        toggle_header(*copies[-1])
        repair = json.loads(call(cli, "fs", "media", "--repair", *members).stdout)
        require(repair["clean"] and repair["verified"], "expected verified repair")
        require(json.loads(call(*grow, "--apply", *members).stdout)["applied"], "retry failed")
        with mounted(fs, members[::-1], point, "--read-only"):
            require((point / "record").read_bytes() == data, "acknowledged bytes lost")
        print(f"PASS v{native} Format {version} offline history check, {2 * len(operations)} refusals, "
              "repair, growth and cold read")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    args = parser.parse_args()
    for native, version in ((8, 2), (9, 3)):
        exercise(args.bindir.resolve(), native, version)
