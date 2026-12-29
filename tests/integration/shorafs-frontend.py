#!/usr/bin/env python3
"""FUSE worker, read-window coherence and daemon-loss tests on disposable file members."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading

from shorafs import mounted, require

PAGE = 4096
WINDOW = 65536
WORKERS = 4
MIB = 1024 ** 2


def native_read_options(fs, point, missing):
    def reject(*flags):
        result = subprocess.run([fs, "mount", "files", point, *flags, missing], capture_output=True)
        require(result.returncode == 1 and any(s in result.stderr for s in (b"expected", b"duplicate", b"require")),
                f"bad native read options reached member open {flags}")

    for option, limit in (("--stripe-cache-bytes", 1024), ("--read-inflight-bytes", 256),
                          ("--readahead-window", 64)):
        for bad in ("0", "-4096", "4097", "4K", str(2**64), str(limit * MIB + PAGE)):
            reject(option, bad)
        reject(option, str(PAGE), option, str(PAGE))
        reject("--no-stripe-cache", option, str(PAGE))
        result = subprocess.run([fs, "check", "files", option, str(PAGE), missing], capture_output=True)
        require(result.returncode == 1 and b"invalid member option" in result.stderr, "mount-only budget")


def verify_window(path):
    original = bytes(range(32)) * PAGE
    path.write_bytes(original)
    with path.open("r+b", buffering=0) as file:
        fd = file.fileno()

        def prime():
            for offset in (0, PAGE):
                require(os.pread(fd, PAGE, offset) == original[offset:offset + PAGE], "prime window")

        prime()
        with path.open("r+b", buffering=0) as other:
            replacement = b"X" * PAGE
            require(os.pwrite(other.fileno(), replacement, 2 * PAGE) == PAGE, "write")
            require(os.pread(fd, PAGE, 2 * PAGE) == replacement, "stale prefetch after second handle write")
            prime()
            os.ftruncate(other.fileno(), 2 * PAGE + 3)
            require(os.pread(fd, PAGE, 2 * PAGE) == b"XXX", "stale prefetch after truncate")
        os.ftruncate(fd, len(original))
        prime()
        require(os.pread(fd, PAGE, 2 * PAGE) == b"XXX" + bytes(PAGE - 3), "truncate and extend")
        require(os.pread(fd, PAGE, 3 * PAGE) == bytes(PAGE), "sparse read")
        with path.open("wb", buffering=0):
            require(not os.pread(fd, PAGE, 4 * PAGE), "stale prefetch after O_TRUNC")


def writers(point, generation):
    ready = threading.Barrier(WORKERS, timeout=60)

    def worker(index):
        path = point / f"file-{index}"
        expected = bytearray([index] * (8 * PAGE))
        with path.open("w+b", buffering=0) as file:
            fd = file.fileno()
            require(file.write(expected) == len(expected), "seed write")
            ready.wait()
            for block in range(6):
                offset = block * PAGE
                payload = bytes([generation + index * 8 + block]) * PAGE
                require(os.pwrite(fd, payload, offset) == PAGE, "short write")
                expected[offset:offset + PAGE] = payload
                if block % 2:
                    os.fsync(fd)
                require(os.pread(fd, PAGE, offset) == payload, "read after write")
        return bytes(expected)

    with ThreadPoolExecutor(WORKERS) as pool:
        return list(pool.map(worker, range(WORKERS)))


def verify_append(point):
    path = point / "append"
    path.write_bytes(b"")
    ready = threading.Barrier(WORKERS, timeout=60)

    def writer(index):
        with path.open("ab", buffering=0) as file:
            ready.wait()
            for sequence in range(4):
                payload = bytes([index * 4 + sequence]) * PAGE
                require(file.write(payload) == PAGE, "append short write")
            os.fsync(file.fileno())

    with ThreadPoolExecutor(WORKERS) as pool:
        list(pool.map(writer, range(WORKERS)))
    data = path.read_bytes()
    chunks = [data[i:i + PAGE] for i in range(0, len(data), PAGE)]
    require(sorted(chunks) == [bytes([i]) * PAGE for i in range(WORKERS * 4)], "lost or torn O_APPEND")
    for i in range(WORKERS):
        require([chunk[0] % 4 for chunk in chunks if chunk[0] // 4 == i] == list(range(4)), "append order")
    return data


def run(directory):
    cli, fs = directory / "shora", directory / "shorafs"
    root = Path(tempfile.mkdtemp(prefix="shorafs-frontend-"))
    point = root / "mount"
    point.mkdir()
    members = [root / f"disk-{i}" for i in range(4)]
    for member in members:
        subprocess.run([cli, "native-member-create", member, "4", "8", "16"], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([cli, "native-array-create", "raid10", "prototype", "5", *members], check=True)
    subprocess.run([cli, "native-volume-create", "files", "3", *members], check=True)
    subprocess.run([fs, "mkfs", "files", *members], check=True)

    for option, value in (("--workers", "0"), ("--workers", "33"), ("--read-ahead", "1"),
                          ("--read-ahead", str(8 * 1024**2 + PAGE))):
        # Invalid options must be rejected before trying to open any members.
        result = subprocess.run([fs, "mount", "files", point, option, value, root / "missing"], capture_output=True)
        require(result.returncode > 0 and b"expected" in result.stderr, f"accepted {option} {value}")

    native_read_options(fs, point, root / "missing")
    options = ["--workers", str(WORKERS), "--read-ahead", str(WINDOW), "--pipeline-writes",
               "--stripe-cache-bytes", str(1024 * MIB), "--read-inflight-bytes", str(256 * MIB),
               "--readahead-window", str(4 * MIB)]
    timing = root / "trace"
    counters = root / "stats"
    with timing.open("wb") as trace, counters.open("wb") as stats, mounted(
        fs, members, point, *options, "--stage", root / "stage", "131072", "--trace-requests", trace=trace, stats=stats
    ):
        verify_window(point / "window")
        appended = verify_append(point)
        expected = writers(point, 16)
        for index, data in enumerate(expected):
            with (point / f"file-{index}").open("rb", buffering=0) as file:
                require(b"".join(file.read(PAGE) for _ in range(8)) == data, "concurrent file mismatch")
    summary, = (json.loads(line) for line in counters.read_text().splitlines() if line.startswith("{"))
    require(summary["workers"] == WORKERS and summary["read_ahead_bytes"] == WINDOW, "options")
    require(summary["stripe_cache_bytes"] == 1024 * MIB and summary["read_inflight_bytes"] == 256 * MIB
            and summary["readahead_window"] == 4 * MIB, "native budgets")
    require(0 < summary["read_ahead_peak"] <= WINDOW and summary["read_ahead_fills"] >= WORKERS, "bound")
    require(summary["read_ahead_hits"] >= 6 * WORKERS and not summary["read_ahead_fallbacks"], "prefetch")
    rows = [line.split() for line in timing.read_text().splitlines() if line.startswith("IO ")]
    previous = 0
    events = []
    for row in rows:
        require(len(row) == 11 and row[2] in ("W", "S"), "trace format")
        entered, acquired, done = map(int, row[3:6])
        require(entered <= acquired <= done and previous <= acquired, "overlapping transactions")
        previous = done
        events.extend([(entered, 1), (done, -1)])
    active = peak = 0
    for _, delta in sorted(events):
        active += delta
        peak = max(peak, active)
    require(0 < peak <= WORKERS, "worker limit")
    require(sum(row[2] == "S" for row in rows) >= 3 * WORKERS, "missing sync replies")

    with mounted(fs, members, point, *options, "--stage", root / "crash-stage", "131072") as daemon:
        require((point / "append").read_bytes() == appended, "append remount mismatch")
        for index, data in enumerate(expected):
            require((point / f"file-{index}").read_bytes() == data, "clean remount mismatch")
        appended = verify_append(point)
        expected = writers(point, 80)
        daemon.kill()
        daemon.wait(timeout=30)
    (root / "crash-stage").unlink(missing_ok=True)
    subprocess.run([fs, "check", "files", *members], check=True)
    with counters.open("wb") as stats, mounted(fs, members, point, stats=stats):
        require((point / "append").read_bytes() == appended, "append remount mismatch")
        for index, data in enumerate(expected):
            require((point / f"file-{index}").read_bytes() == data, "lost acknowledged data")
    default, = (json.loads(line) for line in counters.read_text().splitlines() if line.startswith("{"))
    require(default["workers"] == 1 and not default["read_ahead_bytes"] and not default["read_ahead_peak"], "defaults")
    require(default["stripe_cache_bytes"] == default["read_inflight_bytes"] == 64 * MIB
            and default["readahead_window"] == 8 * MIB, "native defaults")
    with counters.open("wb") as stats, mounted(fs, members, point, "--read-only", "--no-stripe-cache", stats=stats):
        require((point / "append").read_bytes() == appended, "read-only remount mismatch")
    disabled, = (json.loads(line) for line in counters.read_text().splitlines() if line.startswith("{"))
    require(disabled["stripe_cache_bytes"] == 0, "disabled stripe cache")
    require(not os.path.ismount(point), "still mounted")
    shutil.rmtree(root)
    print(f"PASS {peak}/{WORKERS} concurrent FUSE workers, {len(rows)} trace rows, {summary['read_ahead_hits']} prefetch hits, "
          f"{summary['read_ahead_peak']} retained bytes, append, overwrite, truncate, SIGKILL, stage loss, remount")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="directory with shora and shorafs binaries")
    run(parser.parse_args().directory.resolve())
