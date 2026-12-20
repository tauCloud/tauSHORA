#!/usr/bin/env python3
"""Measure reserve exhaustion on two 8 MiB append segments in a disposable VM."""
import argparse
import mmap
import os
from pathlib import Path
import subprocess
import tempfile
import time

from pool_matrix import check_writeback

BLOCK = Path("/dev/ublkb30")
PAGE = 4096


def wait(test, process):
    deadline = time.monotonic() + 90
    while not test():
        if process.poll() is not None or time.monotonic() > deadline:
            raise RuntimeError("export exited or sample timeout")
        time.sleep(.05)


def sample(path, process):
    def samples():
        return [s for s in path.read_text().splitlines() if s.startswith("block_sample ")]
    start = len(samples())
    wait(lambda: len(samples()) > start, process)
    return dict((k, int(v)) for k, v in (item.split("=") for item in samples()[-1].split()[1:]))


def exercise(fd, log, process, oracle):
    with mmap.mmap(-1, 32 * PAGE) as buf:
        def write(lba, count, value):
            data = bytes([value]) * (count * PAGE)
            buf[:len(data)] = data
            assert os.pwrite(fd, memoryview(buf)[:len(data)], lba * PAGE) == len(data)
            oracle[lba * PAGE:lba * PAGE + len(data)] = data

        # First segment holds 1,920 live pages. The second supersedes all
        # except the last 128. Never touch those LBAs again in this test.
        for span, value in ((1920, 1), (128, 2), (1792, 3), (256, 4)):
            for lba in range(0, span, 32):
                write(lba, 32, value)
        os.fsync(fd)
        start = time.monotonic_ns()
        write(0, 1, 5)
        os.fsync(fd)
        opening = time.monotonic_ns() - start
        for lba in range(1, 32):
            write(lba, 1, 5)
        times = []
        for index in range(1, 60):
            start = time.monotonic_ns()
            write(index * 32 % 1792, 32, 6)
            times.append(time.monotonic_ns() - start)
        os.fsync(fd)
        before = sample(log, process)
        start = time.monotonic_ns()
        write(0, 1, 7)
        os.fsync(fd)
        closing = time.monotonic_ns() - start
        after = sample(log, process)
        print(f'copies={before["copies"]}->{after["copies"]} reclaimed={before["reclaimed"]}->{after["reclaimed"]}'
              f' first_sync_ms={opening/1e6:.2f} middle_max_ms={max(times)/1e6:.2f} final_sync_ms={closing/1e6:.2f}')
        assert after["copies"] == 128 and after["reclaimed"] == 2
        return before


def trial(cli, daemon, root, early):
    def run(*args):
        return subprocess.check_output([cli, *args], timeout=90)

    members = [root / f"disk{i}" for i in range(4)]
    for m in members:
        run("native-member-create", m, "4", "6")
    run("native-array-create", "raid10", "progress", "5", "--stripe-unit-kib", "64", *members)
    run("native-volume-create", "bench", "4", *members)
    run("block-create-packed", "bench", "2048", *members)
    args = [daemon, "--disposable-vm", "30", "--block-metrics", "--no-stripe-cache"]
    if early:
        run("cache-file-create", root / "cache", "512")
        args.extend(["--cache-file", root / "cache", "--random-writeback"])
    log = root / "export.log"
    oracle = bytearray(2048 * PAGE)
    with log.open("w") as out:
        process = subprocess.Popen([*args, "--block", "bench", *members], stdout=out, stderr=subprocess.STDOUT)
        try:
            wait(lambda: BLOCK.is_block_device() and f"pid={process.pid}\n" in log.read_text(), process)
            assert not early or "ram_writeback=1" in log.read_text()
            check_writeback(BLOCK)
            fd = os.open(BLOCK, os.O_RDWR | os.O_DIRECT)
            try:
                before = exercise(fd, log, process, oracle)
            finally:
                os.close(fd)
        except BaseException:
            print(log.read_text()[-2000:])
            raise
        finally:
            process.terminate()
            assert process.wait(timeout=90) == 0
    assert not BLOCK.exists()
    if early:
        (root / "cache").unlink()
    for lba in range(0, 2048, 256):
        assert run("block-read", "bench", str(lba), "256", *members) == oracle[lba * PAGE:(lba + 256) * PAGE]
    run("block-scrub", "bench", *members)
    return before


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("daemon", type=Path)
    parser.add_argument("--control", type=Path, help="also measure the previous queue policy")
    args = parser.parse_args()
    if (not __debug__ or os.geteuid() or not Path("/etc/taushora-disposable-vm").is_file()
            or Path("/sys/class/dmi/id/sys_vendor").read_text().strip() != "QEMU"):
        parser.error("requires a disposable QEMU VM with assertions enabled")
    subprocess.run(["modprobe", "ublk_drv"], check=True)
    for label, binary in (("control", args.control), ("fixed", args.daemon)):
        if binary is None:
            continue
        for early in (False, True):
            assert not BLOCK.exists() and not Path("/dev/ublkc30").exists()
            with tempfile.TemporaryDirectory(dir="/var/tmp") as tmp:
                print(f"{label} early={int(early)}", flush=True)
                result = trial(args.cli.resolve(strict=True), binary.resolve(strict=True), Path(tmp), early)
                if label == "fixed":
                    assert result["copies"] == 128 and result["reclaimed"] == 1
                print("PASS full 2048-page comparison and scrub", flush=True)


if __name__ == "__main__":
    main()
