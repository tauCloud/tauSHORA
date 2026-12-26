#!/usr/bin/env python3
"""Compare fresh native ublk and shoraFS in the disposable QEMU guest."""
import argparse
from contextlib import contextmanager
import json
import mmap
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import time

MIB = 1 << 20
IO = 128 << 10
SYNC = 64 * MIB
TAIL = 16 * MIB
PROFILES = {
    "raw": (),
    "fuse": (),
    "prefetch": ("--read-ahead", str(MIB)),
    "workers": ("--workers", "4"),
    "ahead": ("--workers", "4", "--read-ahead", str(MIB)),
}


def require(ok, why):
    if not ok:
        raise RuntimeError(why)


def payload(index):
    # Unique per 512-byte sector, including sectors within a stripe.
    data = bytearray((index + 1).to_bytes(8, "little") * (IO // 8))
    data[8::512] = bytes(range(IO // 512))
    return data


def measure(fd, phase, size):
    writing = phase == "write"
    start = size - TAIL if phase == "tail" else 0
    calls, syncs = [], []
    with mmap.mmap(-1, IO) as buf:
        begin = time.monotonic_ns()
        for offset in range(start, size, IO):
            expected = payload(offset // IO)
            if writing:
                buf[:] = expected
            t = time.monotonic_ns()
            n = os.pwritev(fd, [buf], offset) if writing else os.preadv(fd, [buf], offset)
            calls.append(time.monotonic_ns() - t)
            require(n == IO, f"short {phase} at {offset}")
            if writing:
                if (offset + IO) % SYNC == 0 or offset + IO == size:
                    t = time.monotonic_ns()
                    os.fsync(fd)
                    syncs.append(time.monotonic_ns() - t)
            else:
                require(buf[:] == expected, f"mismatch at {offset}")
        elapsed = time.monotonic_ns() - begin
    return dict(phase=phase, bytes=size - start, verified=0 if writing else size - start,
                elapsed_ns=elapsed, calls=calls, syncs=syncs)


@contextmanager
def mounted(guest, binary, point, members, profile, metrics):
    if profile == "raw":
        with guest["export"](binary / "shora_ublk_lab", members, "raw", metrics) as (process, output):
            yield guest["DATA"]
            # Read the native cache counters before export closes its temporary log.
            process.terminate()
            require(process.wait(timeout=90) == 0, "native export failed")
            line, = (s for s in output().splitlines() if s.startswith("native_read "))
            metrics.update((k, int(v)) for k, v in (item.split("=") for item in line.split()[1:]))
        return
    cmd = [binary / "shorafs", "mount", "data", point, "--pipeline-writes",
           "--manual-only", *PROFILES[profile], *members]
    with tempfile.TemporaryFile() as log:
        process = subprocess.Popen(cmd, stderr=log)
        try:
            # Format 2 verifies the entire payload before accepting requests.
            deadline = time.monotonic() + 300
            while not os.path.ismount(point):
                require(process.poll() is None, "mount exited")
                require(time.monotonic() < deadline, "mount timeout")
                time.sleep(.05)
            try:
                yield point / "payload"
            finally:
                guest["run"]("umount", point)
            require(process.wait(timeout=120) == 0, "FUSE loop failed")
            log.seek(0)
            row, = (json.loads(line) for line in log if line.startswith(b'{') and b'"gc_reads":' in line)
            require(all(row[k] == 0 for k in ("dirty", "failures", "tier_errors", "tier_corrupt")),
                    "dirty or failed I/O")
            metrics.update(row)
        except BaseException:
            if process.poll() is None:
                process.kill()
                process.wait()
            log.seek(0)
            print(log.read().decode(errors="replace"))
            raise


def run_case(guest, binary, profile, size, layout, root):
    members = [root / f"member-{i}" for i in range(4)]
    point = root / "mount"
    point.mkdir()
    zones = (size + SYNC - 1) // SYNC + 4
    raw = profile == "raw"
    run, cli, fs = guest["run"], binary / "shora", binary / "shorafs"
    for member in members:
        run(cli, "native-member-create", member, "32", str(zones + 4), "128")
    run(cli, "native-array-create", layout, "matrix", str(zones + 1),
        "--stripe-unit-kib", "64", *members)
    run(cli, "native-volume-create", "data", str(zones), *members)
    if not raw:
        run(fs, "mkfs", "data", *members)
    metrics = {}
    rows = []
    for key, phases in (("writer", ("write",)), ("reader", ("cold", "warm", "tail"))):
        metrics[key] = {}
        with mounted(guest, binary, point, members, profile, metrics[key]) as path:
            writing = key == "writer"
            flags = os.O_RDWR if writing else os.O_RDONLY
            if raw:
                flags |= os.O_DIRECT
            elif writing:
                flags |= os.O_CREAT | os.O_EXCL
            fd = os.open(path, flags)
            try:
                if not raw and not writing:
                    require(os.fstat(fd).st_size == size, "file length after remount")
                for phase in phases:
                    row = measure(fd, phase, size)
                    print(profile, phase, round(row["elapsed_ns"] / 1e9, 3), flush=True)
                    rows.append(row)
            finally:
                os.close(fd)
    if not raw:
        run(fs, "check", "data", *members, timeout=300)
    info = json.loads(run(cli, "native-inspect", *members))
    volume, = info["volumes"]
    require(info["redundancy_restored"] and volume["zones"] == zones and
            volume["capacity_blocks"] * info["block_size"] == SYNC, "volume geometry")
    return dict(profile=profile, layout=layout, kernel=os.uname().release, size=size, io_bytes=IO, sync_bytes=SYNC,
                volume_bytes=zones * SYNC, member_zone_bytes=32 * MIB, member_zones=zones + 4,
                member_metadata_bytes=128 * MIB, metrics=metrics, phases=rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("helper", type=Path, help="tests/integration/native-four-drive.py")
    parser.add_argument("--layout", choices=("raid10", "raid6"), default="raid10")
    parser.add_argument("--mib", type=int, default=512)
    parser.add_argument("--profiles", nargs="+", choices=PROFILES, default=list(PROFILES))
    args = parser.parse_args()
    require(os.geteuid() == 0 and Path("/etc/taushora-disposable-vm").is_file() and
            Path("/sys/class/dmi/id/sys_vendor").read_text().strip() == "QEMU",
            "requires the designated disposable QEMU VM")
    require(16 <= args.mib <= 4096, "expected 16..4096 MiB")
    guest = runpy.run_path(str(args.helper))
    guest["run"]("modprobe", "ublk_drv")
    for profile in args.profiles:
        print("starting", profile, flush=True)
        with tempfile.TemporaryDirectory(prefix="seq-", dir="/tmp") as d:
            result = run_case(guest, args.bin.resolve(), profile, args.mib * MIB, args.layout, Path(d))
        print("S4SEQ", json.dumps(result, separators=(",", ":")), flush=True)


if __name__ == "__main__":
    main()
