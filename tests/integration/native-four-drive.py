#!/usr/bin/env python3
"""S1.5-B. Run only in the designated disposable QEMU guest with fresh sparse file members."""
import argparse
from contextlib import contextmanager
import json
import mmap
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import tempfile
import time

MIB = 1 << 20
SIZE = 64 * MIB
DATA = Path("/dev/ublkb28")
META = Path("/dev/ublkb29")
# (zone length, writable capacity), MiB, with 32 MiB physical zones.
LAYOUTS = {"raid0": (128, 128), "raid10": (64, 64), "raid5": (128, 96), "raid6": (64, 64)}


def run(*args, timeout=120):
    return subprocess.check_output(args, text=True, timeout=timeout)


def wait_for(condition, description):
    deadline = time.monotonic() + 60
    while not condition():
        if time.monotonic() >= deadline:
            raise TimeoutError(description)
        time.sleep(.05)


def teardown(daemon, ident):
    block = Path(f"/dev/ublkb{ident}")
    control = Path(f"/dev/ublkc{ident}")
    wait_for(lambda: not block.exists(), f"remove {block}")

    def removed():
        if not control.exists():
            return True
        result = subprocess.run([daemon, "--disposable-vm", str(ident), "--delete-dead"],
                                capture_output=True, text=True, timeout=10)
        if result.returncode and control.exists() and result.stderr.strip() != (
                "ublk lab: refusing to remove a live, initializing, quiesced or foreign device"):
            result.check_returncode()
        return not control.exists()

    wait_for(removed, f"delete DEAD {control}")


@contextmanager
def export(daemon, members, fs, metrics, crash=False, finite=False):
    paired = fs == "xfs"
    ids = (28, 29) if paired else (28,)
    for ident in ids:
        if any(Path(f"/dev/ublk{kind}{ident}").exists() for kind in ("b", "c")):
            raise RuntimeError(f"reserved lab ID {ident} is in use")
    mode = ["--xfs", "data", "meta"] if paired else ["--native", "data"]
    if finite:
        mode.insert(0, "--finite-zone-limits")
    with tempfile.TemporaryFile() as log:
        def output():
            return os.pread(log.fileno(), os.fstat(log.fileno()).st_size, 0).decode(errors="replace")

        process = subprocess.Popen([daemon, "--disposable-vm", "28", *mode, *members],
                                   stdout=log, stderr=subprocess.STDOUT)

        def ready():
            if process.poll() is not None:
                raise RuntimeError("export exited during startup")
            return (DATA.is_block_device() and (not paired or META.is_block_device())
                    and f"pid={process.pid}\n" in output())

        try:
            wait_for(ready, "ublk export startup")
            yield process, output
            if process.poll() is None:
                process.terminate()
            if process.wait(timeout=90) != (-signal.SIGKILL if crash else 0):
                raise RuntimeError("unexpected export exit")
            for ident in ids:
                teardown(daemon, ident)
            if not crash:
                line, = (line for line in output().splitlines() if line.startswith("native_metrics "))
                metrics.update((key, int(value)) for key, value in
                               (field.split("=") for field in line.split()[1:]))
        except BaseException:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=30)
            print(output(), flush=True)
            raise


@contextmanager
def mount(fs, root, create=False, require_dup=False):
    if fs == "raw":
        yield DATA
        return
    mnt = root / "mnt"
    if fs == "xfs":
        if create:
            run(os.getenv("MKFS_XFS", "mkfs.xfs"), "-f", "-r", f"rtdev={DATA},zoned=1", META)
        run("mount", "-t", fs, "-o", f"rtdev={DATA}", META, mnt)
    else:
        if create:
            output = run("mkfs.btrfs", "-f", "-O", "zoned", DATA)
            if require_dup and not all(re.search(rf"^\s*{key}:\s+DUP\b", output, re.M)
                                       for key in ("Metadata", "System")):
                raise AssertionError(f"expected default DUP metadata and system profiles: {output}")
        run("mount", "-t", fs, DATA, mnt)
    try:
        yield mnt / "payload"
    finally:
        run("umount", mnt)


def fio(path, op, size=SIZE, buffered=False):
    options = ["--zonemode=zbd", "--max_open_zones=8"] if path == DATA else [f"--size={size}"]
    options += (["--iodepth=1", "--ioengine=psync", "--direct=0"] if buffered
                else ["--iodepth=16", "--ioengine=libaio", "--direct=1"])
    if op == "write":
        options += ["--end_fsync=1", "--buffer_pattern=0x5a"]
    job, = json.loads(run("fio", "--name=seq", f"--filename={path}", f"--rw={op}", "--bs=1M",
                          f"--io_size={size}",
                          "--fallocate=none", "--eta=never", "--output-format=json", *options,
                          timeout=300))["jobs"]
    stats = job[op]
    if job["error"] or stats["io_bytes"] != size or stats["total_ios"] != size // MIB:
        raise RuntimeError(f"incomplete fio {op}: {job}")
    return {"bytes": stats["io_bytes"], "bw_bytes_s": stats["bw_bytes"], "iops": stats["iops"],
            "clat_p99_ns": stats["clat_ns"]["percentile"]["99.000000"],
            "depth16_pct": job["iodepth_level"]["16"]}


def verify(path, size=SIZE):
    expected = b"Z" * MIB
    with path.open("rb") as stream:
        for offset in range(size // MIB):
            if stream.read(MIB) != expected:
                raise AssertionError(f"data mismatch at MiB {offset}")
        if path != DATA and stream.read(1):
            raise AssertionError("unexpected file length")


def acknowledge(root):
    temporary = root / "mnt" / "new"
    with temporary.open("wb") as stream:
        stream.write(b"a" * 8192)
        stream.seek(4096)
        stream.write(b"b" * 4096)
        stream.flush()
        os.fsync(stream.fileno())
    temporary.rename(temporary.with_name("acked"))
    directory = os.open(temporary.parent, os.O_DIRECTORY)
    try:
        os.fsync(directory)
    finally:
        os.close(directory)


def rebuild(cli, daemon, members, fs, root):
    members[0] = root / "replacement"
    run(cli, "native-member-create", members[0], "32", "155", "128")
    run(cli, "native-replace", "0", *members)
    run(cli, "native-pause", *members)
    samples = []
    with export(daemon, members, fs, {}) as (process, output):
        with mount(fs, root) as path, mmap.mmap(-1, 4096) as buf:
            fd = os.open(path, os.O_RDONLY | os.O_DIRECT)
            try:
                start = time.monotonic_ns()
                process.send_signal(signal.SIGUSR2)
                while "native member rebuild completed" not in output():
                    if process.poll() is not None or "stopped" in output():
                        raise RuntimeError("online rebuild failed")
                    if time.monotonic_ns() - start > 300 * 10**9:
                        raise TimeoutError("online rebuild")
                    # Walk the payload in an odd stride. Measure only the direct read.
                    offset = len(samples) * 251 * 4096 % SIZE
                    before = time.monotonic_ns()
                    length = os.preadv(fd, [buf], offset)
                    samples.append(time.monotonic_ns() - before)
                    if length != 4096 or buf[:] != b"Z" * 4096:
                        raise AssertionError("corrupt read during replacement")
                    time.sleep(.02)
                elapsed = time.monotonic_ns() - start
            finally:
                os.close(fd)
    state = json.loads(run(cli, "native-inspect", *members))
    if not samples or state["rebuild"] is not None or not state["redundancy_restored"]:
        raise AssertionError("replacement did not restore redundancy under read load")
    return {"elapsed_ns": elapsed, "reads": len(samples),
            "read_4k_p99_ns": sorted(samples)[(99 * len(samples) - 1) // 100]}


def exercise(cli, daemon, layout, fs, root, small=None, finite=False):
    members = [root / f"member-{i}" for i in range(4)]
    (root / "mnt").mkdir()
    for member in members:
        run(cli, "native-member-create", member, "32", "155", "128")
    run(cli, "native-array-create", layout, "matrix", "152", *members)
    run(cli, "native-volume-create", "data", str(small or 130), *members)
    if fs == "xfs":
        run(cli, "native-volume-create", "meta", "22", *members)
        run(cli, "block-create", "meta", "131072", *members)
    length, capacity = LAYOUTS[layout]
    result = {"layout": layout, "target": fs, "members": 4, "zone_mib": length,
              "capacity_mib": capacity, "export": {}}
    queue = Path("/sys/class/block") / DATA.name / "queue"
    size = 16 * MIB if small else SIZE
    with export(daemon, members, fs, result["export"], finite=finite):
        if (int((queue / "chunk_sectors").read_text()) != length * MIB // 512
                or int(run("blkzone", "capacity", "-c", "1", DATA), 0) != capacity * MIB // 512):
            raise AssertionError("unexpected zone geometry")
        for name in ("max_open_zones", "max_active_zones", "write_cache", "fua"):
            result[name] = (queue / name).read_text().strip()
        expected = "106" if fs == "xfs" else "128"
        if small:
            expected = str(small - 1) if finite else "0"
            result.update(zones=small, metadata="DUP", system="DUP", kernel=os.uname().release)
        if (result["max_open_zones"] != expected or result["max_active_zones"] != expected
                or result["write_cache"] != "write back" or result["fua"] != "1"):
            raise AssertionError(f"unexpected write-back queue: {result}")
        with mount(fs, root, create=True, require_dup=bool(small)) as path:
            if small:
                print(f"Testing first buffered fsync with DUP and open/active={expected}", flush=True)
                result["buffered_write"] = fio(path.with_name("buffered"), "write", size, buffered=True)
            for op in ("write", "read"):
                result[op] = fio(path, op, size)
            if fs == "raw":
                # Make a separate synchronous write to the next zone after the fio window.
                fd = os.open(path, os.O_WRONLY | os.O_DIRECT | os.O_DSYNC)
                try:
                    with mmap.mmap(-1, 4096) as buf:
                        buf[:] = b"D" * 4096
                        if os.pwrite(fd, buf, length * MIB) != 4096:
                            raise AssertionError("short dsync write")
                finally:
                    os.close(fd)
    if fs != "raw":
        with export(daemon, members, fs, {}, crash=True, finite=finite) as (process, _):
            with mount(fs, root):
                acknowledge(root)
                process.kill()
                process.wait(timeout=30)
    start = time.monotonic_ns()
    with export(daemon, members, fs, {}, finite=finite):
        with mount(fs, root) as path:
            result["reopen_ns"] = time.monotonic_ns() - start
            verify(path, size)
            if small:
                verify(path.with_name("buffered"), size)
            if fs != "raw":
                if ((path.parent / "acked").read_bytes() != b"a" * 4096 + b"b" * 4096
                        or (path.parent / "new").exists()):
                    raise AssertionError("fsynced rename did not survive SIGKILL")
            else:
                with path.open("rb") as stream:
                    stream.seek(length * MIB)
                    if stream.read(4096) != b"D" * 4096:
                        raise AssertionError("lost dsync write")
    if layout != "raid0" and fs != "raw" and not small:
        result["rebuild"] = rebuild(cli, daemon, members, fs, root)
        with export(daemon, members, fs, {}):
            with mount(fs, root) as path:
                verify(path)
                if (path.parent / "acked").read_bytes() != b"a" * 4096 + b"b" * 4096:
                    raise AssertionError("lost fsynced file after replacement")
    result["restart"] = "clean" if fs == "raw" else "SIGKILL"
    print(json.dumps(result, sort_keys=True), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("--layout", choices=LAYOUTS, action="append")
    parser.add_argument("--target", choices=["raw", "xfs", "btrfs"], action="append")
    parser.add_argument("--small-btrfs", type=int, choices=[16, 32],
                        help="run the small zoned Btrfs fsync and restart regression only")
    parser.add_argument("--finite-zone-limits", action="store_true",
                        help="keep open/active limits below the small Btrfs volume's zone count")
    args = parser.parse_args()
    if args.small_btrfs and args.target:
        parser.error("--small-btrfs already selects Btrfs")
    if args.finite_zone_limits and not args.small_btrfs:
        parser.error("--finite-zone-limits requires --small-btrfs")
    if (os.geteuid() or not Path("/etc/taushora-disposable-vm").is_file()
            or Path("/sys/class/dmi/id/sys_vendor").read_text().strip() != "QEMU"):
        raise SystemExit("requires the designated disposable QEMU VM")
    run("modprobe", "ublk_drv")
    for layout in args.layout or LAYOUTS:
        for target in (["btrfs"] if args.small_btrfs else args.target or ("raw", "xfs", "btrfs")):
            root = Path(tempfile.mkdtemp(prefix="taushora-matrix-"))
            print(f"Testing {layout} {target} in {root}", flush=True)
            exercise(args.binary.resolve(strict=True), args.daemon.resolve(strict=True), layout, target, root,
                     args.small_btrfs, args.finite_zone_limits)
            # Leave failed cases intact, including any mount that could not be unmounted.
            shutil.rmtree(root)


if __name__ == "__main__":
    main()
