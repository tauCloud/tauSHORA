#!/usr/bin/env python3
"""Offline native v8 to v9 copy, verification and safe retry on disposable file arrays."""
import argparse
from contextlib import ExitStack
import fcntl
import json
import os
from pathlib import Path
import resource
import shutil
import signal
import subprocess
import tempfile

from shorafs import mounted, require


def run(*args, reject=False, **kwargs):
    result = subprocess.run([str(a) for a in args], capture_output=True, timeout=120, **kwargs)
    require(result.returncode > 0 if reject else result.returncode == 0,
            f"{args[1]} exit={result.returncode} {result.stderr.decode(errors='replace')}")
    return result.stdout


def compare(first, second):
    with first.open("rb") as a, second.open("rb") as b:
        while True:
            data = a.read(1024 * 1024)
            require(data == b.read(1024 * 1024), "migration modified a source member")
            if not data:
                return


def limit_output():
    # A deterministic process cut during private file creation, before publication.
    resource.setrlimit(resource.RLIMIT_FSIZE, (1024, 1024))
    signal.signal(signal.SIGXFSZ, signal.SIG_DFL)


def cut_and_corrupt(cli, root, dest, members):
    command = [cli, "native-migrate-v9", dest, *members]
    cut = subprocess.run(command, preexec_fn=limit_output, capture_output=True, timeout=60)
    require(cut.returncode == -signal.SIGXFSZ and not dest.exists(), "partial output published on process cut")
    require(any(root.glob(".shora-v9-*/member-0")), "interrupted output missing")
    bad = root / "bad"
    shutil.copyfile(members[0], bad)
    with bad.open("r+b") as file:
        # The first append allocated the first band. This is a sealed member shard.
        position = bad.stat().st_size - 14 * 1024 * 1024
        file.seek(position)
        damaged = file.read(1)[0] ^ 1
        file.seek(position)
        file.write(bytes([damaged]))
    run(cli, "native-migrate-v9", dest, bad, *members[1:], reject=True)
    require(not dest.exists(), "corrupt source was published")
    print("raid10 private creation cut and damaged shard rejected before retry", flush=True)


def file_snapshot(path):
    st = path.stat()
    return (st.st_ino, st.st_size, st.st_mode, st.st_uid, st.st_gid,
            st.st_atime_ns, st.st_mtime_ns, st.st_ctime_ns)


def exercise(directory, root, layout, use_fuse):
    cli, fs = directory / "shora", directory / "shorafs"
    members = [root / f"source-{i}" for i in range(4)]
    for member in members:
        run(cli, "native-member-create", member, 1, 14, 32)
    create = "native-array-create-rotating" if layout == "raid5" else "native-array-create"
    run(cli, create, layout, "example", 11, "--format", 8, "--stripe-unit-kib", 16, *members)
    # Interleaved ownership makes naive recreation in name order incorrect.
    run(cli, "native-volume-create", "files", 3, *members)
    run(cli, "native-volume-create", "alpha", 1, *members)
    run(cli, "native-grow-volume", "files", 1, *members)
    run(cli, "native-grow-volume", "alpha", 1, *members)
    run(cli, "native-volume-create", "disk", 4, *members)
    for name in ("files", "alpha"):
        run(cli, "native-reset", name, 0, *members)
    state = json.loads(run(cli, "native-inspect", *members))
    zones = {v["id"]: v for v in state["volumes"]}
    require(state["format_version"] == 8, "expected v8 test source")
    span = zones["alpha"]["zone_blocks"]
    payload = root / "raw"
    data = bytes(range(256)) * 1026
    payload.write_bytes(data)
    run(cli, "native-write", "alpha", 0, payload, *members)
    payload.write_bytes(data[-512:])
    run(cli, "native-write", "alpha", span, payload, *members)
    run(cli, "block-create", "disk", 128, *members)
    payload.write_bytes(data[:16384])
    run(cli, "block-write", "disk", 113, payload, *members)
    version = 2 if layout in ("raid0", "raid5") else 3
    run(fs, "mkfs", "files", "--format", version, *members)
    point = root / "mnt"
    point.mkdir()
    item = point / "nested" / "payload"
    far = 2**32 + 4094
    if use_fuse:
        with mounted(fs, members, point):
            item.parent.mkdir()
            with item.open("xb", buffering=0) as out:
                out.write(data)
                require(os.pwrite(out.fileno(), b"tail", far) == 4, "short sparse write")
                os.fsync(out.fileno())
            if version == 3:
                os.chmod(item, 0o640)
                if os.geteuid() == 0:
                    os.chown(item, 12001, 12002)
                os.utime(item, ns=(1_655_000_000_111_111_111, 1_655_000_000_222_222_222))
            snapshot = file_snapshot(item)
    dest = root / "v9"
    with ExitStack() as locks:
        for member in members:
            fd = locks.enter_context(member.open("rb"))
            fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
            shutil.copyfile(member, member.with_suffix(".before"))
        run(cli, "native-migrate-v9", dest, *members[:-1], reject=True)
        run(cli, "native-migrate-v9", dest, *members[:-1], members[0], reject=True)
        require(not dest.exists(), "invalid set published")
        if layout == "raid10":
            cut_and_corrupt(cli, root, dest, members)
        result = json.loads(run(cli, "native-migrate-v9", dest, *reversed(members)))
        require(result["source_version"] == 8 and result["format_version"] == 9 and result["members"] == 4
                and result["zones"] == 11 and result["volumes"] == 3 and result["verified_bytes"] > len(data)
                and result["verified_index_entries"] >= 4, "incomplete migration")
        run(cli, "native-migrate-v9", dest, *members, reject=True)
        targets = [dest / f"member-{i}" for i in (2, 0, 3, 1)]
        run(cli, "native-migrate-v9", root / "repeat", *targets, reject=True)
        require(not (root / "repeat").exists(), "v9 accepted as v8")
        imported = json.loads(run(cli, "native-inspect", *targets))
        require(imported["format_version"] == 9 and imported["volumes"] == state["volumes"]
                and imported["pool"] == state["pool"] and imported["block_size"] == state["block_size"],
                "logical geometry changed")
        run(cli, "native-scrub", *targets)
        run(fs, "check", "files", *targets)
        require(run(cli, "native-read", "alpha", 0, len(data) // 512, *targets) == data, "data or tail")
        require(run(cli, "native-read", "alpha", span, 1, *targets) == data[-512:], "grown zone")
        require(run(cli, "block-read", "disk", 113, 4, *targets) == data[:16384], "block index")
        if use_fuse:
            with mounted(fs, targets, point, "--read-only"):
                require(file_snapshot(item) == snapshot, "inode attributes changed")
                with item.open("rb", buffering=0) as inp:
                    require(inp.read(len(data)) == data, "file extents changed")
                    require(os.pread(inp.fileno(), 4100, far - 4096) == bytes(4096) + b"tail", "sparse extent")
            with mounted(fs, targets, point):
                with item.open("r+b", buffering=0) as out:
                    out.write(b"v9")
                    os.fsync(out.fileno())
            with mounted(fs, targets[::-1], point, "--read-only"):
                with item.open("rb") as inp:
                    require(inp.read(4) == b"v9" + data[2:4], "destination update")
        run(cli, "native-write", "alpha", len(data) // 512, payload, *targets)
        require(run(cli, "native-read", "alpha", len(data) // 512, 32, *targets) == payload.read_bytes(),
                "append at original durable WP")
        for member in members:
            compare(member, member.with_suffix(".before"))
    print(f"{layout} fs={version} mounted={int(use_fuse)} verified={result['verified_bytes']} "
          f"entries={result['verified_index_entries']} source unchanged", flush=True)


def capacity(cli, root):
    source = [root / f"seed-{i}" for i in range(4)]
    for member in source:
        run(cli, "native-member-create", member, 1, 1032, 128)
    run(cli, "native-array-create", "raid10", "growth", 8, "--format", 8, "--stripe-unit-kib", 4, *source)
    run(cli, "native-volume-create", "data", 8, *source)
    payload = root / "data"
    payload.write_bytes(bytes([37]) * 512)
    run(cli, "native-write", "data", 0, payload, *source)
    target = root / "v9"
    run(cli, "native-migrate-v9", target, *source)
    moved = sorted(target.glob("member-*"))
    run(cli, "native-grow-pool", 1020, *moved)
    run(cli, "native-grow-volume", "data", 1020, *moved)
    state = json.loads(run(cli, "native-inspect", *moved))
    require(state["logical_zone_limit"] == state["volumes"][0]["zones"] == 1028
            and state["reserved_spares"] == 4, "v9 growth or reserve")
    run(cli, "native-grow-pool", 1, *moved, reject=True)
    last = 1027 * state["volumes"][0]["zone_blocks"]
    payload.write_bytes(bytes([91]) * 512)
    run(cli, "native-write", "data", last, payload, *moved)
    require(run(cli, "native-read", "data", last, 1, *moved) == payload.read_bytes(), "last zone")
    require(run(cli, "native-read", "data", 0, 1, *moved) == bytes([37]) * 512, "original zone")
    run(cli, "native-scrub", *moved)
    print("raid10 v9 growth 8 -> 1028, four spare bands, first and last zones verified", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("--mounted", action="store_true", help="also verify mounted files and sparse extents")
    parser.add_argument("--capacity", action="store_true", help="also grow a migrated volume beyond 1024 zones")
    args = parser.parse_args()
    for layout in ("raid0", "raid10", "raid5", "raid6"):
        with tempfile.TemporaryDirectory(prefix="migration-") as workspace:
            exercise(args.binaries.resolve(), Path(workspace), layout, args.mounted)
    if args.capacity:
        with tempfile.TemporaryDirectory(prefix="growth-") as workspace:
            capacity(args.binaries.resolve() / "shora", Path(workspace))
    print("native v8 -> v9 migration and failure retry passed")


if __name__ == "__main__":
    main()
