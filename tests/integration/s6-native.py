#!/usr/bin/env python3
"""S6 compatibility and clean restart checks, only inside the marked file-backed QEMU lab."""
import argparse
import errno
import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import struct
import sys
import tempfile
import time

HERE = Path(__file__).resolve()
sys.path.insert(0, str(HERE.parents[2] / "benchmarks" / "hc620"))
import s6matrix as matrix

spec = importlib.util.spec_from_file_location("four_drive", HERE.with_name("native-four-drive.py"))
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)
MIB = 1 << 20
PAYLOAD = 32 * MIB
STACKS = ("raw", "xfs", "btrfs")


def require(ok, why):
    if not ok:
        raise RuntimeError(why)


def log(**row):
    print("S6 " + json.dumps(row, sort_keys=True, separators=(",", ":")), flush=True)


def preflight(binary, stacks):
    require(os.geteuid() == 0 and Path("/etc/taushora-disposable-vm").is_file()
            and Path("/sys/class/dmi/id/sys_vendor").read_text().strip() == "QEMU",
            "requires the disposable QEMU lab")
    missing = []
    for path in (binary / "shora", binary / "shora_ublk_lab"):
        if not path.is_file() or not os.access(path, os.X_OK):
            missing.append(str(path))
    for tool in ("fio", "blkzone", "mount", "umount"):
        if not shutil.which(tool):
            missing.append(tool)
    if not Path("/dev/ublk-control").is_char_device():
        missing.append("ublk_drv")
    for ident in (28, 29):
        for kind in ("b", "c"):
            require(not Path(f"/dev/ublk{kind}{ident}").exists(), "reserved ublk ID is already in use")
    versions = {}
    supported = Path("/proc/filesystems").read_text().split()
    for stack in stacks:
        if stack != "raw":
            if stack not in supported:
                missing.append(f"kernel module {stack}")
            tool = os.getenv("MKFS_XFS", "mkfs.xfs") if stack == "xfs" else "mkfs.btrfs"
            if shutil.which(tool):
                versions[stack] = subprocess.check_output(
                    [tool, "-V"], stderr=subprocess.STDOUT, timeout=10, text=True).strip()
            else:
                missing.append(tool)
    if shutil.which("fio"):
        versions["fio"] = lab.run("fio", "--version").strip()
    log(event="preflight", release=os.uname().release, stacks=stacks, tools=versions, missing=missing)
    require(not missing, "incomplete guest prerequisites")


def geometry(stack, layout, zones):
    queue = Path("/sys/class/block") / lab.DATA.name / "queue"
    length, capacity = lab.LAYOUTS[layout]
    limits = [int((queue / key).read_text()) for key in ("max_open_zones", "max_active_zones")]
    expected = 128 - 22 if stack == "xfs" else zones - 1
    require(limits == [expected, expected], f"unexpected advertised limits {limits}")
    require((queue / "zoned").read_text().strip() == "host-managed"
            and int((queue / "nr_zones").read_text()) == zones
            and int((queue / "chunk_sectors").read_text()) == length * MIB // 512
            and int(lab.run("blkzone", "capacity", "-c", "1", lab.DATA), 0) == capacity * MIB // 512
            and int((queue.parent / "size").read_text()) == zones * length * MIB // 512,
            "bad native geometry")
    require((queue / "write_cache").read_text().strip() == "write back"
            and (queue / "fua").read_text().strip() == "1", "unexpected export durability")
    if stack == "xfs":
        meta = queue.parent.parent / lab.META.name
        require((meta / "queue/zoned").read_text().strip() == "none"
                and int((meta / "size").read_text()) == 512 * MIB // 512, "invalid XFS metadata pair")
    log(event="geometry", layout=layout, stack=stack, zones=zones, limits=limits,
        length_mib=length, capacity_mib=capacity)


def raw_pointer():
    report = lab.run("blkzone", "report", "-c", "1", lab.DATA)
    match = re.search(r"\bwptr\s+(0x[0-9a-fA-F]+)", report)
    require(match and "SEQ_WRITE_REQUIRED" in report, f"missing sequential write pointer {report}")
    return int(match[1], 16) * 512


def digest(path, stack):
    if path != lab.DATA:
        require(path.is_file() and path.stat().st_size == PAYLOAD, "unexpected benchmark file length")
    else:
        require(raw_pointer() == PAYLOAD, "wrong raw WP after the bounded seed write")
    h = hashlib.sha256()
    remaining = PAYLOAD
    with path.open("rb", buffering=0) as stream:
        if stack == "xfs":
            # Linux FS_IOC_FSGETXATTR on x86-64. The payload inode must
            # actually use the zoned realtime volume of the protected pair.
            flags, = struct.unpack_from("=I", fcntl.ioctl(stream, 0x801C581F, bytes(28)))
            require(flags & 1, "XFS payload has no FS_XFLAG_REALTIME")
        while remaining:
            part = stream.read(min(MIB, remaining))
            require(part, "short recovery read")
            remaining -= len(part)
            h.update(part)
    require(h.digest() != hashlib.sha256(bytes(PAYLOAD)).digest(), "unexpected all-zero payload")
    return h.hexdigest()


def preallocation(directory):
    scratch = directory / "allocation-probe"
    with scratch.open("xb") as file:
        try:
            os.posix_fallocate(file.fileno(), 0, MIB)
            os.fdatasync(file.fileno())
            outcome = "accepted"
        except OSError as exc:
            if exc.errno not in (errno.EOPNOTSUPP, errno.EINVAL, errno.ENOSYS):
                raise
            outcome = errno.errorcode[exc.errno]
    scratch.unlink()
    return outcome


def run_job(job, path, root):
    raw = job["stack"] == "raw"
    options = job["options"]
    write = job["op"] == "write"
    require(options["rw"] == job["op"] and options["ioengine"] == "libaio"
            and options["direct"] == "1", "unexpected fio operation or I/O engine")
    require((path == lab.DATA) == raw and (raw or path == root / "mnt" / "payload"),
            "unexpected fio target")
    if raw:
        require(job["op"] in ("write", "read", "randread") and options["zonemode"] == "zbd"
                and options["read_beyond_wp"] == "0" and options["offset"] == "0"
                and (not write or options["io_size"] == "32M")
                and raw_pointer() == (0 if write else PAYLOAD),
                "refusing an unprepared or overwriting raw job")
    elif not write:
        require(path.stat().st_size == PAYLOAD, "missing initial file")
    if write:
        require(options["end_fsync"] == "1" and options["fallocate"] == "none",
                "sequential seed requires no preallocation and a final sync")
    output = root / f"{job['name']}.json"
    argv = matrix.fio_args(job, path, output)
    start = time.monotonic_ns()
    result = subprocess.run(argv, timeout=300, text=True, capture_output=True)
    wall = (time.monotonic_ns() - start) / 1e6
    require(result.returncode == 0, f"fio {job['name']}: {result.stdout} {result.stderr}")
    sync = None
    if job["op"] == "randwrite":
        with path.open("r+b", buffering=0) as file:
            before = time.monotonic_ns()
            os.fdatasync(file.fileno())
            sync = (time.monotonic_ns() - before) / 1e6
    document = output.read_text()
    try:
        row = matrix.parse(job, json.loads(document), wall_ms=wall, post_sync_ms=sync)
    except Exception:
        print(document[:15000], flush=True)
        raise
    if raw:
        require(raw_pointer() == PAYLOAD, "raw task changed the established write pointer")
    log(event="fio", **row)


def exercise(binaries, layout, stack, root):
    cli, daemon = binaries / "shora", binaries / "shora_ublk_lab"
    paired = stack == "xfs"
    zones = 130 if paired else 32
    total = zones + (22 if paired else 0)
    members = [root / f"member-{i}" for i in range(4)]
    (root / "mnt").mkdir()
    for member in members:
        lab.run(cli, "native-member-create", member, "32", str(total + 4), "192")
    lab.run(cli, "native-array-create", layout, "smoke", str(total), "--format", "9",
            "--stripe-unit-kib", "64", *members)
    lab.run(cli, "native-volume-create", "data", str(zones), *members)
    if paired:
        lab.run(cli, "native-volume-create", "meta", "22", *members)
        lab.run(cli, "block-create", "meta", "131072", *members)
    jobs = matrix.jobs(layout, stack, 1, smoke=True, raw_zone_bytes=32 * MIB)
    require(len(jobs) == (4 if stack == "raw" else 6), "unexpected job matrix")
    counters = {}
    with lab.export(daemon, members, stack, counters, finite=not paired):
        geometry(stack, layout, zones)
        with lab.mount(stack, root, create=True, require_dup=stack == "btrfs") as path:
            for job in jobs:
                run_job(job, path, root)
            expected = digest(path, stack)
    with lab.export(daemon, members[::-1], stack, {}, finite=not paired):
        geometry(stack, layout, zones)
        with lab.mount(stack, root) as path:
            require(digest(path, stack) == expected, "reassembly payload mismatch")
            alloc = preallocation(path.parent) if stack != "raw" else None
    lab.run(cli, "native-scrub", *members, timeout=300)
    if paired:
        lab.run(cli, "block-scrub", "meta", *members, timeout=300)
    log(event="recovered", layout=layout, stack=stack, jobs=len(jobs), bytes=PAYLOAD, sha256=expected,
        posix_fallocate=alloc, scrub=True, realtime=paired, flush_waits=counters["flush_waits"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("--layout", choices=lab.LAYOUTS, action="append")
    parser.add_argument("--stack", choices=STACKS, action="append")
    parser.add_argument("--preflight", action="store_true", help="only check the loaded guest and userspace tools")
    args = parser.parse_args()
    binaries = args.binaries.resolve(strict=True)
    stacks = args.stack or STACKS
    preflight(binaries, stacks)
    if args.preflight:
        return
    for layout in args.layout or lab.LAYOUTS:
        for stack in stacks:
            root = Path(tempfile.mkdtemp(prefix="s6-"))
            log(event="start", layout=layout, stack=stack)
            exercise(binaries, layout, stack, root)
            # Keep a failed guest intact. Never recurse into an active filesystem.
            require(not os.path.ismount(root / "mnt"), "mount still active")
            shutil.rmtree(root)


if __name__ == "__main__":
    main()
