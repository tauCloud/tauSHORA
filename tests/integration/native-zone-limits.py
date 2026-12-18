#!/usr/bin/env python3
"""Check four-member native and paired ublk limits on fresh file members in the disposable VM."""
import argparse
from contextlib import contextmanager
import errno
import json
import mmap
import os
from pathlib import Path
import subprocess
import tempfile
import time

MIB = 1024 * 1024
DATA = Path("/dev/ublkb28")
META = Path("/dev/ublkb29")


@contextmanager
def export(daemon, members, paired):
    for ident in (28, 29):
        if any(Path(f"/dev/ublk{kind}{ident}").exists() for kind in ("b", "c")):
            raise RuntimeError(f"reserved lab ID {ident} is in use")
    mode = ["--xfs", "data", "meta"] if paired else ["--native", "data"]
    with tempfile.TemporaryFile(mode="w+") as log:
        process = subprocess.Popen([daemon, "--disposable-vm", "28", *mode, *members],
                                   stdout=log, stderr=subprocess.STDOUT)
        try:
            for _ in range(600):
                if process.poll() is not None:
                    raise RuntimeError("export exited during startup")
                log.seek(0)
                if (DATA.is_block_device() and (not paired or META.is_block_device())
                        and f"pid={process.pid}\n" in log.read()):
                    break
                time.sleep(.1)
            else:
                raise TimeoutError("ublk export startup")
            yield
            process.terminate()
            if process.wait(timeout=60):
                raise RuntimeError("unclean export shutdown")
        except BaseException:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=30)
            log.seek(0)
            print(log.read(), flush=True)
            raise


def write_metadata():
    # All advertised realtime slots are in use. The paired device must still make progress.
    fd = os.open(META, os.O_RDWR | os.O_DIRECT)
    try:
        with mmap.mmap(-1, 4096) as buf:
            buf[:] = bytes([57]) * 4096
            if os.pwrite(fd, buf, 0) != 4096:
                raise AssertionError("short metadata write")
            os.fsync(fd)
    finally:
        os.close(fd)


def write_zone(size, length):
    payload = bytes([size]) * MIB
    fd = os.open(DATA, os.O_RDWR | os.O_DIRECT)
    try:
        with mmap.mmap(-1, MIB) as buf:
            buf[:] = payload
            for part in range(size):
                if os.pwrite(fd, buf, part * MIB) != MIB:
                    raise AssertionError("short data write")
            os.fsync(fd)
            if length > size:
                try:
                    os.pwrite(fd, buf, size * MIB)
                except OSError as exc:
                    if exc.errno not in (errno.EIO, errno.EINVAL, errno.ENOSPC):
                        raise
                else:
                    raise AssertionError("write succeeded inside the zone's padding")
    finally:
        os.close(fd)
    return payload * size


def main():
    if not __debug__:
        raise SystemExit("requires Python assertions")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("daemon", type=Path)
    args = parser.parse_args()
    if (os.geteuid() or not Path("/etc/taushora-disposable-vm").exists()
            or Path("/sys/class/dmi/id/sys_vendor").read_text().strip() != "QEMU"):
        raise SystemExit("requires the designated disposable QEMU VM")
    subprocess.run(["modprobe", "ublk_drv"], check=True)
    cli = args.binary.resolve(strict=True)
    daemon = args.daemon.resolve(strict=True)
    queue = Path("/sys/class/block") / DATA.name / "queue"
    for layout, capacity, length in [("raid0", 4, 4), ("raid10", 2, 2), ("raid5", 3, 4), ("raid6", 2, 2)]:
        with tempfile.TemporaryDirectory(prefix="taushora-zone-limits-") as root:
            members = [Path(root) / f"member-{i}" for i in range(4)]

            def run(*args):
                return subprocess.check_output([cli, *map(str, args), *members], timeout=90)

            for member in members:
                subprocess.check_output([cli, "native-member-create", member, "1", "138", "128"], timeout=90)
            # 130 data zones exceed the stored 128-slot limit. Pairing reserves five more
            # slots for the translated metadata volume. File members have no physical cap.
            run("native-array-create", layout, "scratch", 135)
            run("native-volume-create", "data", 130)
            run("native-volume-create", "meta", 5)
            run("block-create", "meta", 64)
            state = json.loads(run("native-inspect"))
            assert state["logical_max_open"] == state["logical_max_active"] == 128
            assert state["checkpoint_budget"]["replacement_bytes"] == (0 if layout == "raid0" else 4096)
            data = next(v for v in state["volumes"] if v["id"] == "data")
            assert data["zone_blocks"] * state["block_size"] == length * MIB
            assert data["capacity_blocks"] * state["block_size"] == capacity * MIB
            for paired in (False, True):
                limit = 123 if paired else 128
                with export(daemon, members, paired):
                    assert int((queue / "chunk_sectors").read_text()) == length * MIB // 512
                    reported = subprocess.check_output(["blkzone", "capacity", "-c", "1", DATA], timeout=30)
                    assert int(reported, 0) == capacity * MIB // 512, reported
                    for attr in ("max_open_zones", "max_active_zones"):
                        assert int((queue / attr).read_text()) == limit, attr
                    subprocess.run(["blkzone", "open", "-c", str(limit), DATA], check=True, timeout=60)
                    if paired:
                        write_metadata()
                    else:
                        overflow = subprocess.run(["blkzone", "open", "-c", "1", "-o",
                                                   str(limit * length * MIB // 512), DATA],
                                                  capture_output=True, timeout=30)
                        assert overflow.returncode != 0
                    subprocess.run(["blkzone", "close", "-c", str(limit), DATA], check=True, timeout=60)
                    if paired:
                        expected = write_zone(capacity, length)
            blocks = MIB // state["block_size"]
            for part in range(capacity):
                assert run("native-read", "data", part * blocks, blocks) == expected[part * MIB:(part + 1) * MIB]
            assert run("block-read", "meta", 0, 1) == bytes([57]) * 4096
            print(f"PASS four-member {layout}: unlimited members, sysfs 128/128 native and 123/123 paired, "
                  f"last open, {capacity}/{length} MiB writable/length, data and metadata reopen", flush=True)


if __name__ == "__main__":
    main()
