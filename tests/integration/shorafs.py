#!/usr/bin/env python3
"""Exercise mounted shoraFS using fresh, disposable regular-file members only."""
import argparse
import errno
import json
import mmap
from contextlib import contextmanager
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import shutil
import subprocess
import time
import tempfile


def require(ok, what):
    if not ok:
        raise RuntimeError(what)


@contextmanager
def mounted(binary, members, point, *options, trace=None, stats=None, shutdown_timeout=30, pass_fds=(),
            startup_timeout=30):
    daemon = subprocess.Popen([binary, "mount", "files", point, *options, *members], stdout=trace, stderr=stats, pass_fds=pass_fds)
    stopped = False
    try:
        for _ in range(10 * startup_timeout):
            if os.path.ismount(point):
                break
            require(daemon.poll() is None, "mount exited")
            time.sleep(.1)
        require(os.path.ismount(point), "mount timeout")
        yield daemon
        stopped = daemon.returncode == -9
    finally:
        try:
            if os.geteuid():
                subprocess.run(["fusermount3", "-u", point], check=True)
            else:
                subprocess.run(["umount", point], check=True)
            require(daemon.wait(timeout=shutdown_timeout) == (-9 if stopped else 0), "mount loop failed")
        finally:
            if daemon.poll() is None:
                daemon.kill()
                daemon.wait()


def bind_log(cli, members, version, logged, *, size=4 << 20, legs=2, log_block=512, preallocate=False):
    if not logged:
        return []
    require(version == 3, "--logged requires --format 3")
    logs = [members[0].with_name(f"write-log-{i}") for i in range(legs)]
    quiet = dict(check=True, stdout=subprocess.DEVNULL, timeout=90)
    allocation = ["--preallocate"] if preallocate else []
    for log in logs:
        subprocess.run([cli, "fs", "log-create", *allocation, log, str(size)], **quiet)
    single = ["--single"] if legs == 1 else []
    result = subprocess.check_output([cli, "fs", "log-bind", "files", "--log-block", str(log_block),
                                      *single, *logs, *members], timeout=90)
    bound = json.loads(result)
    require(bound["log_block"] == log_block, "wrong bound log block size")
    if size == 4 << 30:
        frames = 510 * (1819 if log_block == 512 else 1023)
        require(bound["log_overwrites"] == frames, bound)
        pages = (bound["live_slots"] + 25 * frames + 23) // 24
        require(bound["recommended_metadata_pages"] == pages, bound)
        require(("hint" in bound) == (bound["metadata_pages"] < pages), bound)
    return [arg for log in logs for arg in ("--write-log", str(log))]


def format_option(parser, default=3):
    parser.add_argument("--logged", action="store_true", help="bind a mirrored log on native v9 Format 3")
    parser.add_argument("--format", type=int, choices=(3, 4), default=default)


def native_options(version, logged=False):
    return ["--format", "9"] if logged or version == 4 else []


def concurrent_log(point, cache):
    """Cross a batch with four synchronous writers, then leave a synced suffix for SIGKILL."""
    directory = point / "clients"
    directory.mkdir()
    before = cache("stats")["log_background_batches"]

    def writer(i):
        path = directory / str(i)
        tmp = directory / f".{i}"
        expected = bytearray()
        fd = os.open(tmp, os.O_CREAT | os.O_EXCL | os.O_RDWR | os.O_DSYNC, 0o600)
        try:
            for j in range(24):
                page = bytes([1 + i * 24 + j]) * 4096
                require(os.write(fd, page) == len(page), "short synchronous write")
                expected.extend(page)
                if j == 12:
                    tmp.rename(path)
                    require(path.name in os.listdir(directory), "stale directory snapshot")
                if j % 8 == 7:
                    require(os.pread(fd, len(expected), 0) == expected, "changed during write-back")
            os.ftruncate(fd, len(expected) - 31)
            del expected[-31:]
            require(os.pwrite(fd, b"tail", 4094) == 4, "short page split")
            expected[4094:4098] = b"tail"
            os.fsync(fd)
        finally:
            os.close(fd)
        return path, expected

    with ThreadPoolExecutor(max_workers=4) as pool:
        files = dict(pool.map(writer, range(4)))
    deadline = time.monotonic() + 60
    while cache("stats")["log_background_batches"] == before:
        require(time.monotonic() < deadline, "no background batch")
        time.sleep(.05)
    fd = os.open(directory, os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)
    require(set(directory.iterdir()) == set(files), "concurrent rename")
    for path, expected in files.items():
        require(path.read_bytes() == expected, "bad foreground bytes")
    return files


def run(directory, layout, version, logged):
    cli, fs = directory / "shora", directory / "shorafs"
    root = Path(tempfile.mkdtemp(prefix="shorafs-"))
    point = root / "mount"
    point.mkdir()
    members = [root / f"disk-{i}" for i in range(4)]
    for member in members:
        subprocess.run([cli, "native-member-create", member, "4", "8", "16"], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([cli, "native-array-create", layout, "prototype", "5", *native_options(version, logged), *members], check=True)
    subprocess.run([cli, "native-volume-create", "files", "4" if version == 4 else "3", *members], check=True)
    arena = ["--metadata-pages", "512"] if layout == "raid10" else []
    subprocess.run([fs, "mkfs", "files", "--format", str(version), *arena, *members], check=True)
    logs = bind_log(cli, members, version, logged)
    expected = bytearray(bytes(range(256))*800)
    temp, dest = point / "temp", point / "saved"
    source = point / "incoming" / "sub"
    archive = point / "archive"
    tree = archive / "renamed"
    huge = tree / ("x" * 255)
    dense = bytearray(bytes(range(256)) * 16385)
    far = 2**32 + 4094
    names = [f"entry-{i:04d}" for i in range(96)]
    scratch = root / "stage"
    tier = root / "cache"
    subprocess.run([cli, "cache-file-create", tier, "64"], check=True, stdout=subprocess.DEVNULL)

    def cache(action, *args):
        return json.loads(subprocess.check_output([fs, "cache", action, dest, *map(str, args)]))

    rejected = subprocess.run([fs, "check", "files", "--linux", *members], capture_output=True)
    require(rejected.returncode > 0, "Linux mode accepted file members")
    for flags in (["0"], ["65537"], ["1", "--index-cache-pages", "2"]):
        rejected = subprocess.run([fs, "check", "files", "--index-cache-pages", *flags, *members],
                                  capture_output=True)
        require(rejected.returncode > 0, "invalid index cache accepted")
    for bad in ([], ["--tier", tier, "--manual-only"], ["--tier", tier, "--cache-bytes", "0"],
                ["--tier", tier, "--read-only"], ["--tier", root / "absent"]):
        rejected = subprocess.run([fs, "mount", "files", point, "--tier-random", *bad, *members],
                                  capture_output=True, timeout=30)
        require(rejected.returncode > 0 and not point.is_mount(), "invalid random tier accepted")
    staging = [] if version == 4 else ["--pipeline-writes", "--stage", scratch, "131072",
                                        "--tier-direct", "--tier", tier]
    options = logs or [*staging, "--merge-flushes", "--early-writeback", "--pace-resets"]
    parallel = logs and layout == "raid10"
    workers = ["--workers", "4"] if parallel else []
    with mounted(fs, members, point, *options, *workers, "--cache-bytes", "262144") as daemon:
        dest.write_bytes(b"old target")
        temp.write_bytes(expected)
        with temp.open("ab", buffering=0) as f:
            f.write(b"appended")
            expected.extend(b"appended")
        with temp.open("r+b", buffering=0) as f:
            os.pwrite(f.fileno(), b"cross-page", 4094)
            expected[4094:4104] = b"cross-page"
            os.fsync(f.fileno())
        os.replace(temp, dest)
        fd = os.open(point, os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
        require(os.listdir(point) == ["saved"] and dest.read_bytes() == expected, "rename or data mismatch")
        stats = cache("stats")
        require(stats["capacity"] == 262144, "cache size option")
        if logs:
            require(stats["log_capacity_bytes"] >= stats["log_occupied_bytes"] > 0 and
                    stats["log_dirty_bytes"] >= stats["log_retained_bytes"] >= 0 and
                    stats["log_pinned_bytes"] == 0 and stats["log_batches"] >= 0, stats)
        if logs:  # Pages still in the log bypass the file cache.
            subprocess.run([fs, "gc", dest], check=True, capture_output=True)
            require(not cache("stats")["log_dirty_bytes"], "collection left dirty pages")
        cache("drop")
        for _ in range(3):
            with dest.open("rb", buffering=0) as f:
                require(f.read(4096) == expected[:4096], "hot page")
        stats = cache("stats")
        require(stats["hits"] and stats["promotions"], "hot-page admission")
        require(cache("pin", 4095, 2)["pinned"] == 8192, "pin range")
        require(cache("unpin", 0, 4096)["pinned"] == 4096, "partial unpin")
        require(cache("pin")["pinned"] >= len(expected), "whole-file pin")
        with dest.open("r+b", buffering=0) as f:
            os.pwrite(f.fileno(), b"updated", 0)
            expected[:7] = b"updated"
        require(cache("stats")["pinned"] == 0 and dest.read_bytes() == expected, "stale pin after write")
        require(cache("drop")["resident"] == 0, "drop cached file")
        require(cache("prefetch", 0, 8192)["resident"] == 8192, "prefetch")
        source.mkdir(parents=True)
        archive.mkdir()
        for name in names:
            (source / name).touch()
        staged = source / "large"
        staged.write_bytes(dense)
        with staged.open("r+b", buffering=0) as f:
            pos = 2**20 - 3
            require(os.pwrite(f.fileno(), b"boundary", pos) == 8, "short boundary write")
            dense[pos:pos + 8] = b"boundary"
            require(os.pwrite(f.fileno(), b"tail", far) == 4, "short sparse write")
            os.fsync(f.fileno())
        os.rename(source, tree)
        os.rename(tree / "large", huge)
        for path in (tree, archive, point / "incoming", point):
            fd = os.open(path, os.O_DIRECTORY)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
        cache("pin", 0, 4096)
        for selection in ([huge], [dest, str(len(expected)), "1"], [tree]):
            failed = subprocess.run([fs, "cache", "pin", *selection], capture_output=True)
            require(failed.returncode > 0, "accepted oversize selection, out-of-bounds range or directory")
        require(cache("stats")["pinned"] == 4096, "failed selection displaced an existing pin")
        gc = json.loads(subprocess.check_output([fs, "gc", dest]))
        require(gc["pinned"] == 4096, "collection dropped pin")
        if not logs:  # Coalescing can leave no garbage to collect.
            require(gc["resets"] > 0 and gc["relocated"] > 0, "live GC")
        require(dest.read_bytes() == expected, "post-GC content")
        clients = concurrent_log(point, cache) if parallel else {}
        daemon.kill()
        require(daemon.wait(timeout=10) == -9, "daemon did not stop")
    empty_tier = dict(enabled=False, slots=0, hits=0, misses=0, writes=0, errors=0, corrupt=0,
                      eligible=0, eligible_hits=0)
    if version != 4 and not logs:
        random_tier(fs, members, point, scratch, tier, root, dest, huge, cache, expected, empty_tier)
    tier.unlink()
    check_options = logs or ["--index-cache-pages", "65536"]
    subprocess.run([fs, "check", "files", *check_options, *members], check=True)
    timing = root / "requests"
    missing = logs if logs or version == 4 else ["--tier", tier]
    with timing.open("xb") as trace, mounted(fs, members, point, "--manual-only", *missing,
                                              "--trace-requests", trace=trace):
        require(not tier.exists(), "mount silently created a replacement tier")
        require(cache("tier") == empty_tier, "a missing tier must be visible as disabled")
        require(cache("stats")["resident"] == 0, "cache survived remount")
        require(dest.read_bytes() == expected and not temp.exists(), "remount mismatch")
        require(dest.read_bytes() == expected and cache("stats")["resident"] == 0, "manual-only mount")
        require(not source.exists() and set(os.listdir(tree)) == {*names, huge.name}, "tree recovery")
        if clients:
            directory = point / "clients"
            require(set(directory.iterdir()) == set(clients), "lost parallel directory updates")
            for path, data in clients.items():
                require(path.read_bytes() == data, "lost synchronous write")
                path.unlink()
            directory.rmdir()
        require(huge.stat().st_size == far + 4 and huge.stat().st_blocks * 512 < 5 * 2**20, "sparse accounting")
        with huge.open("r+b", buffering=0) as f:
            require(os.pread(f.fileno(), len(dense), 0) == dense, "dense extent recovery")
            require(os.pread(f.fileno(), 16, far - 12) == bytes(12) + b"tail", "64-bit extent recovery")
            os.ftruncate(f.fileno(), 4101)
            os.ftruncate(f.fileno(), 16384)
            require(os.pread(f.fileno(), 16384, 0) == dense[:4101] + bytes(16384 - 4101), "truncated data revived")
        try:
            tree.rmdir()
        except OSError as exc:
            require(exc.errno == errno.ENOTEMPTY, "unexpected rmdir error")
        else:
            raise RuntimeError("nonempty directory removed")
        huge.unlink()
        for name in names:
            (tree / name).unlink()
        tree.rmdir()
        archive.rmdir()
        (point / "incoming").rmdir()
        with dest.open("rb") as busy:
            if version >= 3:
                dest.unlink()
                require(not dest.exists() and os.fstat(busy.fileno()).st_nlink == 0, "linked orphan")
            else:
                try:
                    dest.unlink()
                except OSError as exc:
                    require(exc.errno == errno.EBUSY, "unexpected busy unlink error")
                else:
                    raise RuntimeError("open inode removed")
            require(busy.read() == expected, "busy inode changed")
        with dest.open("wb", buffering=0) as file:
            start = time.monotonic_ns()
            file.write(b"short")
            written = time.monotonic_ns()
            os.fsync(file.fileno())
            synced = time.monotonic_ns()
        require(dest.read_bytes() == b"short", "truncate leaked old bytes")
        dest.unlink()
        require(not os.listdir(point), "unlink failed")
    subprocess.run([fs, "check", "files", *logs, *members], check=True)
    rows = [line.split() for line in timing.read_text().splitlines() if line.startswith("IO ")]
    require(len(rows) >= 2, "missing trace rows")
    for row, op, begin, end in ((rows[-2], "W", start, written), (rows[-1], "S", written, synced)):
        require(len(row) == 11 and row[1:3] == [str(os.getpid()), op], "wrong trace client or operation")
        entered, locked, done, gc, blocking, slices, drain, barrier = map(int, row[3:])
        require(begin <= entered <= locked <= done <= end, "trace clock")
        require(0 <= gc * 1000 <= done - locked and min(blocking, slices) >= 0, "trace GC")
        require(0 <= drain + barrier <= done - locked and (op == "S") == bool(barrier), "trace sync")
    require(not os.path.ismount(point), "still mounted")
    shutil.rmtree(root)
    print(f"PASS {layout} Format {version} logged={logged} cache ioctl, nested move, 96 siblings, "
          "4 MiB+ dense, 4 GiB+ sparse, fsync, replace, fsyncdir, SIGKILL, check, remount, truncate, unlink")


def random_tier(fs, members, point, scratch, tier, root, dest, huge, cache, expected, empty_tier):
    require(scratch.stat().st_size == 131072 + 8192, "missing direct staging file")
    scratch.unlink()
    results = root / "random-tier"
    with results.open("xb") as stats, mounted(fs, members, point, "--tier", tier, "--tier-direct",
                                              "--tier-random", "--cache-bytes", "4096",
                                              "--index-cache-pages", "8192", stats=stats):
        before = cache("tier")
        require(before == dict(empty_tier, enabled=True, slots=64), "fresh tier counters")
        for invalid in ([dest, "0", "1"], [huge.parent]):
            rejected = subprocess.run([fs, "cache", "tier", *invalid], capture_output=True)
            require(rejected.returncode and not rejected.stdout, "tier query accepted a range or directory")
        with dest.open("rb", buffering=0) as f:
            for offset in (0, 32768, 0):
                require(os.pread(f.fileno(), 4096, offset) == expected[offset:offset + 4096], "random tier data")
            replay = cache("tier")
            require(replay == dict(before, eligible=3, eligible_hits=1, hits=1, writes=2),
                    "cold reads must count despite missing proofs")
            require(json.loads(subprocess.check_output([fs, "cache", "tier", huge])) == replay,
                    "tier query should be mount-wide and read-only")
            require(os.pread(f.fileno(), 4096, 0) == expected[:4096], "promoting tier hit")
            hot = cache("tier")
            require(hot == dict(replay, eligible=4, eligible_hits=2, hits=2), "tier replay delta")
            require(os.pread(f.fileno(), 4096, 0) == expected[:4096], "RAM hit")
            require(os.pread(f.fileno(), 8192, 0) == expected[:8192], "multi-page tier bypass")
            require(cache("tier") == hot and cache("stats")["hits"] > 0, "RAM and large reads excluded")
            cache("prefetch", 32768, 4096)
            final = cache("tier")
            require(final == dict(hot, hits=3), "manual tier hit excluded from eligible hits")
    counters = json.loads(results.read_text().splitlines()[-1])
    require(counters["tier_hits"] > 0 and counters["tier_writes"] >= 2
            and counters["tier_misses"] == counters["tier_corrupt"] == counters["tier_errors"] == 0,
            "cold random admission or verified replay failed")


def stripe_staging(directory):
    cli, fs = directory / "shora", directory / "shorafs"
    with tempfile.TemporaryDirectory(prefix="shorafs-stripe-") as tmp:
        root = Path(tmp)
        point = root / "mount"
        point.mkdir()
        members = [root / f"disk-{i}" for i in range(4)]
        for member in members:
            subprocess.run([cli, "native-member-create", member, "4", "8", "16"], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([cli, "native-array-create", "raid6", "spool", "5", "--stripe-unit-kib", "64", *members],
                       check=True)
        subprocess.run([cli, "native-volume-create", "files", "3", *members], check=True)
        subprocess.run([fs, "mkfs", "files", *members], check=True)
        stage, spool, stats = root / "file-stage", root / "stripe-stage", root / "stats"
        flags = ["--stripe-stage", spool, "131072"]
        for bad in (["--stage", spool, "131072"], ["--tier", spool], ["--read-only"], flags):
            rejected = subprocess.run([fs, "mount", "files", point, *bad, *flags, *members],
                                      capture_output=True, timeout=15)
            require(rejected.returncode > 0 and not spool.exists(), "unsafe RAID staging option")
        path = point / "saved"
        data = b"x" * 131072 + b"y" * 4096
        with stats.open("xb") as log, mounted(fs, members, point, "--stage", stage, "131072", *flags, stats=log):
            with path.open("wb", buffering=0) as handle:
                require(handle.write(data) == len(data), "short direct write")
                os.fsync(handle.fileno())
                require(os.pwrite(handle.fileno(), b"z" * 4096, 0) == 4096, "short staged overwrite")
                os.fsync(handle.fileno())
        counters = json.loads(stats.read_text().splitlines()[-1])
        require(counters["stripe_capacity"] == 131072 and counters["stripe_bypass_bytes"] >= 131072
                and counters["stripe_stage_writes"] > 0
                and counters["stripe_stage_reads"] > 0 and counters["stripe_stage_used_bytes"] == 0,
                "RAID scratch did not stage and release a partial stripe")
        require(counters["staged"] > 0 and counters["dirty"] == 0, "file scratch did not drain")
        stage.unlink()
        spool.unlink()
        with mounted(fs, list(reversed(members)), point, "--read-only"):
            require(path.read_bytes() == b"z" * 4096 + data[4096:], "HDD-only recovery after both caches lost")
        print("PASS RAID6 full stripe bypass, partial stripe journal, fsync and loss of both scratch files")

        def check_format(version):
            report = subprocess.check_output([fs, "check", "files", *members], text=True)
            require(f"format={version}" in report, "wrong filesystem format")

        check_format(2)
        parallel = ["--parallel-reads", "--workers", "4", "--request-stats"]
        rejected = subprocess.run([fs, "mount", "files", point, *parallel, *members], capture_output=True, timeout=15)
        require(rejected.returncode > 0, "format 2 accepted parallel hints")
        tier = root / "recent-tier"
        subprocess.run([cli, "cache-file-create", tier, "16"], check=True, stdout=subprocess.DEVNULL)
        recent = ["--tier-recent-writes", "--tier", tier, "--stage", stage, "2097152", "--cache-bytes", "4096"]

        def reject_recent(flags):
            result = subprocess.run([fs, "mount", "files", point, *flags, *members], capture_output=True, timeout=15)
            require(result.returncode > 0 and not stage.exists(), "invalid write admission prepared scratch")

        reject_recent(recent)
        window = ["--pipeline-writes", "--append-window-mib", "4"]
        rejected = subprocess.run([fs, "mount", "files", point, *window, *members], capture_output=True, timeout=15)
        require(rejected.returncode > 0, "format 2 accepted an append window")
        edits = ["--stage-tree-cache", "--pipeline-writes", "--stage", stage, "2097152"]
        rejected = subprocess.run([fs, "mount", "files", point, *edits, *members], capture_output=True, timeout=15)
        require(rejected.returncode > 0 and not stage.exists(), "format 2 prepared a tree cache")
        split = ["--split-cache-bytes", "1048576"]
        rejected = subprocess.run([fs, "mount", "files", point, *split, *members], capture_output=True, timeout=15)
        require(rejected.returncode > 0, "format 2 accepted a split cache")
        for _ in range(2):
            subprocess.run([fs, "grow", "files", "--metadata-pages", "512", *members], check=True)
            check_format(2)
        for _ in range(2):
            subprocess.run([fs, "upgrade", "files", *members], check=True)
            check_format(3)
        reject_recent(["--nearby-mirror-reads", "--stage", stage, "2097152"])
        reject_recent(["--join-raid6-reads", "--stage", stage, "2097152"])  # Format 3 on v8.
        retain = "--retain-read-hints"
        for flags in (["--workers", "1", parallel[0]], [parallel[0], *parallel], ["--read-only", *parallel],
                      [retain], [retain, retain, *parallel], [retain, "--read-ahead", "65536"],
                      ["--no-stripe-cache", *parallel], ["--read-ahead", "65536", *parallel]):
            rejected = subprocess.run([fs, "mount", "files", point, *flags, *members], capture_output=True, timeout=15)
            require(rejected.returncode > 0, "invalid parallel read options accepted")
        for flags in ([recent[0], *recent], [recent[0], *recent[3:]], recent[:3], ["--read-only", *recent],
                      ["--manual-only", *recent], [*recent[:5], "4096"], [*recent[:5], "8193"],
                      [*recent[:-1], "4095"]):
            reject_recent(flags)
        for flags in (["--split-cache-bytes", "0"], ["--split-cache-bytes", str(2**30+1)], split*2,
                      ["--read-only", *split]):
            rejected = subprocess.run([fs, "mount", "files", point, *flags, *members], capture_output=True, timeout=15)
            require(rejected.returncode > 0, "invalid split-cache option accepted")
        for flags in (window[1:], window * 2, ["--read-only", *window], ["--batch-appends", *window[1:]],
                      ["--pipeline-writes", "--align-append-window"],
                      [*window, "--align-append-window", "--align-append-window"],
                      *([*window[:-1], v] for v in ("0", "1", "9", "-1", "4M", "4294967298"))):
            rejected = subprocess.run([fs, "mount", "files", point, *flags, *members], capture_output=True, timeout=15)
            require(rejected.returncode > 0, "invalid append window accepted")
        for flags in (edits[:2], [edits[0], *edits[2:]], [edits[0], *edits], ["--read-only", *edits],
                      [*edits[:-1], "524288"], [*edits[:-1], "1048577"]):
            rejected = subprocess.run([fs, "mount", "files", point, *flags, *members], capture_output=True, timeout=15)
            require(rejected.returncode > 0 and not stage.exists(), "invalid tree cache prepared scratch")
        split_log = root / "split.log"
        pieces = [bytes([i]) * 1048576 for i in range(1, 6)]
        with split_log.open("xb") as log, mounted(fs, members, point, *split, *window, stats=log):
            require(path.read_bytes() == b"z" * 4096 + data[4096:], "upgraded bytes")
            with (point / "proof").open("wb", buffering=0) as handle:
                handle.write(b"a" * 131072)
                os.fsync(handle.fileno())
                os.pwrite(handle.fileno(), b"b" * 4096, 4096)
                os.fsync(handle.fileno())
            for item, mode in ((point, 0o700), (path, 0o600)):
                st = item.stat()
                require((st.st_uid, st.st_gid, st.st_mode & 0o7777) == (os.geteuid(), os.getegid(), mode),
                        "unexpected owner or mode after explicit upgrade")
            with path.open("ab", buffering=0) as handle:
                handle.write(b"v3")
                os.fsync(handle.fileno())
            # FUSE direct I/O can split an unaligned 1 MiB user buffer at the
            # page count limit. Use page-aligned memory as in the fio run.
            with (point / "window").open("w+b", buffering=0) as handle, mmap.mmap(-1, 1048576) as buf:
                for piece in pieces:
                    buf[:] = piece
                    require(handle.write(buf) == len(piece), "short grouped append")
                require(os.pread(handle.fileno(), 4096, 4 * 1048576) == pieces[-1][:4096],
                        "pending append not visible")
                os.fsync(handle.fileno())
        split_stats = json.loads(split_log.read_text().splitlines()[-1])
        require(split_stats["append_window_bytes"] == 4 * 1048576 and "defer_band_close" not in split_stats
                and "align_append_window" not in split_stats,
                "wrong append window settings")
        require(0 < split_stats["split_cache_bytes"] <= 1048576 and split_stats["split_cache_hits"] > 0
                and split_stats["split_cache_rejects"] == 0, "split cache inactive")
        require(2 <= split_stats["append_batches"] <= 3 and split_stats["append_bytes"] >= 5 * 1048576,
                f"unexpected grouped append counters {split_stats['append_batches']}, {split_stats['append_bytes']}")
        with mounted(fs, members, point, "--read-only"):
            require((point / "window").read_bytes() == b"".join(pieces), "lost grouped append on remount")
            require((point / "proof").read_bytes() == b"a" * 4096 + b"b" * 4096 + b"a" * 122880,
                    "split hint affected cold recovery")
            require(path.read_bytes() == b"z" * 4096 + data[4096:] + b"v3", "lost append after migration")
        print("PASS explicit growth and upgrade, retry, attributes and HDD-only remount")

        expected = bytearray(b"".join(pieces))
        edit_log = root / "edits.log"
        with edit_log.open("xb") as log, mounted(fs, members, point, *edits, stats=log):
            with (point / "window").open("r+b", buffering=0) as handle:
                for run in range(2):
                    for i in range(64):
                        offset = i * 65536 + run * 8192
                        data = bytes([128 + i + run]) * 4096
                        require(os.pwrite(handle.fileno(), data, offset) == len(data), "short staged write")
                        expected[offset:offset + len(data)] = data
                    os.fsync(handle.fileno())
        counts = json.loads(edit_log.read_text().splitlines()[-1])
        require("append_window_bytes" not in counts and "defer_band_close" not in counts,
                "unexpected append options on a plain pipeline mount")
        require(counts["stage_tree_cache"] and counts["edit_hits"] and counts["edit_misses"] and counts["packed_runs"] >= 2
                and not counts["dirty"], "no checked path reuse during packed writes")
        stage.unlink()
        check_format(3)
        with mounted(fs, list(reversed(members)), point, "--read-only"):
            require((point / "window").read_bytes() == expected, "packed edits lost without staging")
        print("PASS packed edit reuse, staged sync, scratch loss and HDD-only recovery")

        recent_log = root / "recent.log"
        with recent_log.open("xb") as log, mounted(fs, members, point, *recent, stats=log):
            with (point / "window").open("r+b", buffering=0) as handle:
                offsets = range(32768, 1048576, 65536)
                for i, offset in enumerate(offsets):
                    data = bytes([64 + i]) * 4096
                    require(os.pwrite(handle.fileno(), data, offset) == len(data), "short overwrite")
                    expected[offset:offset + len(data)] = data
                os.fsync(handle.fileno())
                for offset in offsets:
                    require(os.pread(handle.fileno(), 4096, offset) == expected[offset:offset + 4096],
                            "published overwrite read back incorrectly")
        counts = json.loads(recent_log.read_text().splitlines()[-1])
        require(counts["tier_recent_writes"] and counts["tier_writes"] and counts["tier_hits"]
                and not (counts["dirty"] or counts["tier_errors"] or counts["tier_corrupt"]),
                "published pages missing or corrupt in the clean tier")
        stage.unlink()
        tier.unlink()
        check_format(3)
        with mounted(fs, list(reversed(members)), point, "--read-only"):
            require((point / "window").read_bytes() == expected, "published writes lost without caches")
        print("PASS staged overwrite admission, clean hits and HDD-only recovery")

        for index, gate in enumerate(([], ["--fair-requests"], [retain], [retain, "--fair-requests"])):
            hint_log = root / f"hints-{index}.log"
            with hint_log.open("xb") as log, mounted(fs, members, point, *parallel, *gate, stats=log):
                with (point / "window").open("r+b", buffering=0) as handle, ThreadPoolExecutor(4) as pool:
                    fd = handle.fileno()

                    def check_page(offset):
                        require(os.pread(fd, 4096, offset) == expected[offset:offset + 4096],
                                "wrong page during parallel read")

                    def read_ranges(start):
                        for offset in range(start, 5 * 1048576, 65536):
                            check_page(offset)

                    tasks = [pool.submit(read_ranges, start) for start in (0, 4096, 16384)]
                    replacement = bytes([32 + index]) * 4096
                    for off in range(32768, 1048576, 65536):
                        require(os.pwrite(fd, replacement, off) == len(replacement), "short racing write")
                        expected[off:off + 4096] = replacement
                        check_page(off)
                    os.fsync(fd)
                    for task in tasks:
                        task.result()
                    require(os.pread(fd, 4096, len(expected)) == b"", "parallel read beyond EOF")
            stats = json.loads(hint_log.read_text().splitlines()[-1])
            require(stats.get("retain_read_hints", 0) == int(retain in gate), "wrong hint retention setting")
            require(stats["parallel_reads"] and stats["request_read_hints"] > 0
                    and stats["request_read_hint_ns"] > 0 and not stats["request_read_errors"]
                    and stats["request_read_total_max_ns"] ==
                    sum(stats[f"request_read_worst_{k}_ns"] for k in ("wait", "hold", "hint")),
                    "parallel read accounting")
            check_format(3)
            with mounted(fs, list(reversed(members)), point, "--read-only"):
                require((point / "window").read_bytes() == expected, "parallel read interfered with sync")
        print("PASS parallel hints with and without retention, ordinary and FIFO readmission, racing writes and cold remount")


def layout_reads(directory, layout):
    cli, fs = directory / "shora", directory / "shorafs"
    flags_by_layout = {"raid10": "--nearby-mirror-reads", "raid6": "--join-raid6-reads"}
    flag = flags_by_layout[layout]
    other, = [name for name in flags_by_layout.values() if name != flag]
    with tempfile.TemporaryDirectory(prefix="shorafs-layout-reads-") as work:
        root = Path(work)
        point = root / "mount"
        point.mkdir()
        members = [root / f"disk-{i}" for i in range(4)]
        for m in members:
            # Retain more than four empty zones after the first allocation.
            # Smaller volumes intentionally disable the stream hint.
            subprocess.run([cli, "native-member-create", m, "4", "12", "64", "4096"],
                           check=True, stdout=subprocess.DEVNULL)
        subprocess.run([cli, "native-array-create", layout, "reads", "8", "--format", "9",
                        "--stripe-unit-kib", "64", *members], check=True)
        subprocess.run([cli, "native-volume-create", "files", "8", *members], check=True)
        subprocess.run([fs, "mkfs", "files", *members], check=True)

        def reject(*args):
            result = subprocess.run([fs, *args, *members], capture_output=True, timeout=15)
            require(result.returncode > 0 and not point.is_mount(), "invalid layout read option accepted")

        reject("mount", "files", point, flag)
        reject("mount", "files", point, "--pipeline-writes", "--defer-band-close")
        reject("check", "files", "--no-defer-band-close")
        subprocess.run([fs, "upgrade", "files", *members], check=True)
        reject("mount", "files", point, flag, flag)
        reject("mount", "files", point, other)
        if layout == "raid6":
            reject("mount", "files", point, flag, "--no-stripe-cache")
        reject("check", "files", flag)
        expected = b"".join(bytes([i]) * 4096 for i in range(256))
        file = point / "data"
        for i, flags in enumerate((["--workers", "4", "--parallel-reads", "--pipeline-writes"],
                                   ["--read-only", "--read-ahead", "65536"])):
            log = root / f"{layout}-{i}"
            with log.open("xb") as out, mounted(fs, members, point, flag, *flags, stats=out):
                if not i:
                    with file.open("wb", buffering=0) as handle:
                        require(handle.write(expected) == len(expected), "short data file")
                        os.fsync(handle.fileno())
                with file.open("rb", buffering=0) as handle:
                    for page in (0, 224, 64, 160, 48, 112, 16, 96):
                        off = page * 4096
                        require(os.pread(handle.fileno(), 4096, off) == expected[off:off + 4096], "small read")
                    for stripe in range(8):
                        step = 128 * 1024
                        off = (stripe ^ 1) * step
                        require(os.pread(handle.fileno(), step, off) == expected[off:off + step], "reordered read")
            counts = json.loads(log.read_text().splitlines()[-1])
            require(counts["band_close_auto"] == counts["immediate_band_close"] == 1
                    and "defer_band_close" not in counts, "file members changed CLOSE default")
            require(counts.get(flag[2:].replace("-", "_")) == 1 and other[2:].replace("-", "_") not in counts,
                    "unexpected layout read policy")
        # The first file occupies 1 MiB of an 8 MiB logical zone. A 6 MiB
        # group leaves a 1 MiB tail. End the next group on that boundary.
        following = point / "following"
        log = root / "aligned"
        with log.open("xb") as stats, mounted(fs, members, point, "--pipeline-writes", "--defer-band-close",
                                               "--append-window-mib", "6", "--align-append-window", stats=stats):
            with following.open("xb", buffering=0) as handle, mmap.mmap(-1, len(expected)) as buf:
                for i in range(8):
                    buf[:] = bytes([i]) * len(expected)
                    require(handle.write(buf) == len(expected), "short boundary append")
                os.fsync(handle.fileno())
        counts = json.loads(log.read_text().splitlines()[-1])
        require(counts["defer_band_close"] == 1 and counts["band_close_auto"] == 0,
                "explicit deferred CLOSE on file members")
        require(counts["align_append_window"] == 1 and counts["append_window_bytes"] == 6 * len(expected)
                and counts["append_bytes"] == 8 * len(expected) and 3 <= counts["append_batches"] <= 8,
                f"unexpected {layout} aligned append stats {counts['append_bytes']} / {counts['append_batches']}")
        with mounted(fs, list(reversed(members)), point, "--read-only"):
            require(file.read_bytes() == expected, "ordinary remount after optional read policy")
            require(following.read_bytes() == b"".join(bytes([i]) * len(expected) for i in range(8)),
                    "aligned append changed across remount")
        print(f"PASS {layout} {flag}, aligned append and default cold remount")


def idle_collection(directory, version):
    """Leave two half-dead zones and wait without a manual GC request."""
    cli, fs = directory / "shora", directory / "shorafs"
    with tempfile.TemporaryDirectory(prefix="shorafs-idle-") as work:
        root = Path(work)
        point = root / "mount"
        point.mkdir()
        members = [root / f"disk-{i}" for i in range(4)]
        for m in members:
            subprocess.run([cli, "native-member-create", m, "1", "8", "16"], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([cli, "native-array-create", "raid10", "idle", "5", *native_options(version), *members], check=True)
        subprocess.run([cli, "native-volume-create", "files", "4", *members], check=True)
        subprocess.run([fs, "mkfs", "files", "--format", str(version), *members], check=True)
        target = point / "data"
        with mounted(fs, members, point):
            def stats():
                return json.loads(subprocess.check_output([fs, "cache", "stats", target]))

            target.touch()
            zone = stats()["volume"] // 4
            # Release both half-zones in one unlink. Separate overwrites
            # can let the worker run in the middle of building the fixture.
            other = point / "retired"
            expected = b"a" * (2 * zone)
            data = b"a" * 65536
            with target.open("wb", buffering=0) as keep, other.open("wb", buffering=0) as stale:
                for f in (keep, stale, keep, stale, keep, keep):
                    for _ in range(zone // 2 // len(data)):
                        require(f.write(data) == len(data), "short write filling idle fixture")
                os.fsync(keep.fileno())
            initial = stats()
            require(initial["live"] == initial["written"] == 3 * zone, f"bad initial fill {initial}")
            other.unlink()
            for _ in range(50):
                time.sleep(.1)
                report = stats()
                if report["resets"] >= 2:
                    break
            require(report["resets"] == 2 and report["reclaimed"] == zone, f"idle reclamation stalled {report}")
            require(report["written"] == report["live"] == len(expected), "bad post-GC space counts")
            require(target.read_bytes() == expected, "idle collection changed file")
        subprocess.run([fs, "check", "files", *members], check=True)
        print("PASS RAID10 idle collection without manual GC, readback and check")


def legacy_readonly(directory, old):
    cli, fs = directory / "shora", directory / "shorafs"
    with tempfile.TemporaryDirectory(prefix="shorafs-v1-") as work:
        root = Path(work)
        point = root / "mount"
        point.mkdir()
        members = [root / f"disk-{i}" for i in range(2)]
        for member in members:
            subprocess.run([cli, "native-member-create", member, "1", "8", "16"], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([cli, "native-array-create", "mirror", "legacy", "5", *members], check=True)
        subprocess.run([cli, "native-volume-create", "files", "3", *members], check=True)
        subprocess.run([old, "mkfs", "files", *members], check=True)
        expected = b"format one" * 500
        with mounted(old, members, point) as daemon:
            (point / "old").write_bytes(expected)
            fd = os.open(point, os.O_DIRECTORY)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "legacy daemon did not stop")
        before = {p: p.read_bytes() for p in root.iterdir() if p.is_file()}
        subprocess.run([fs, "check", "files", *members], check=True)
        with mounted(fs, members, point):
            require((point / "old").read_bytes() == expected, "v1 recovery failed")
            failed = subprocess.run([fs, "gc", point / "old"], capture_output=True)
            require(failed.returncode > 0, "read-only legacy mount allowed collection")
            try:
                (point / "new").write_bytes(b"unexpected")
            except OSError as exc:
                require(exc.errno == errno.EROFS, "unexpected legacy error")
            else:
                raise RuntimeError("v1 accepted a write")
        require(before == {p: p.read_bytes() for p in root.iterdir() if p.is_file()}, "v1 members modified")
        print("PASS legacy v1 journal recovery, read-only mount, byte-identical members")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("--legacy", type=Path, help="optional format 1 shorafs executable")
    format_option(parser, default=2)
    args = parser.parse_args()
    if args.logged and args.format == 2:
        args.format = 3
    if args.legacy:
        legacy_readonly(args.bin.resolve(strict=True), args.legacy.resolve(strict=True))
    if args.format != 4 and not args.logged:
        stripe_staging(args.bin.resolve(strict=True))
        for layout in ("raid10", "raid6"):
            layout_reads(args.bin.resolve(strict=True), layout)
    if not args.logged:
        idle_collection(args.bin.resolve(strict=True), args.format)
    for layout in ("raid0", "raid10", "raid5", "raid6"):
        run(args.bin.resolve(strict=True), layout, args.format, args.logged)
