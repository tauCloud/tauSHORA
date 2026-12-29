#!/usr/bin/env python3
"""Run file workloads in a fresh directory on an operator-provided mount."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, ExitStack
from dataclasses import asdict, dataclass
from hashlib import shake_128
import io
import json
import os
from pathlib import Path
import platform
import random
import re
import signal
import stat
import sys
import tarfile
import threading
from time import monotonic_ns
import uuid

if __name__ == "__main__":
    sys.dont_write_bytecode = True

from s6full import MIB, PAGE, SEED, require
from s6matrix import ROUNDS


@dataclass(frozen=True)
class Profile:
    smoke: bool
    directories: int
    transactions: int
    pages: int
    stream_mib: int
    timeout_s: int
    files: int = 8
    writers: int = 3
    sync_every: int = 8
    hot_passes: int = 8
    seed: int = SEED
    sizes_kib: tuple = (4, 16, 64)


SMOKE = Profile(True, 2, 8, 256, 16, 50)
FULL = Profile(False, 128, 256, 16384, 256, 14400)
PHASES = ("cold", "warm")
NEW = os.O_CREAT | os.O_EXCL | os.O_RDWR


def token(name):
    require(isinstance(name, str) and re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,63}", name), "invalid label or series")
    return name


def settings(profile, series):
    return dict(version=1, series=token(series), kernel=platform.release(), python=platform.python_version(),
                cache="fadvise-dontneed", **asdict(profile))


def plan(p):
    """Calls and bytes per call. A list or tree sample covers one directory."""
    files = p.directories * p.files
    for size in p.sizes_kib:
        yield f"create-{size}k", files, size * 1024
        for phase in PHASES:
            yield f"stat-{size}k-{phase}", files, 0
            yield f"list-{size}k-{phase}", p.directories, 0
            yield f"read-{size}k-{phase}", files, size * 1024
        yield f"unlink-{size}k", files, 0
    yield "append-sync", p.writers * p.transactions, PAGE
    yield "rename-sync", p.transactions, PAGE
    yield "random", p.pages // 4, PAGE
    yield "hot", p.pages // 32 * p.hot_passes, PAGE
    for phase in ("write", "read-cold", "read-warm"):
        yield f"mixed-{phase}", p.stream_mib, MIB
        yield f"writer-{phase}", p.stream_mib, PAGE
    yield "extract", p.directories, 0
    yield "delete", p.directories, 0


def summary(p, name, count, size, elapsed_ns, samples_ns):
    require(type(elapsed_ns) is int and 0 < elapsed_ns <= p.timeout_s * 10**9
            and isinstance(samples_ns, list) and len(samples_ns) == count
            and all(type(t) is int and 0 < t <= elapsed_ns for t in samples_ns), f"bad samples for {name}")
    # Append samples are in writer order. Calls by one writer cannot overlap.
    width = p.transactions if name == "append-sync" else count
    require(all(sum(samples_ns[i:i + width]) <= elapsed_ns for i in range(0, count, width)),
            f"bad elapsed time for {name}")
    times = sorted(samples_ns)
    rate = count * 1e9 / elapsed_ns
    return dict(calls=count, bytes=count * size, elapsed_ns=elapsed_ns, samples_ns=samples_ns,
                ops_s=rate, MiB_s=rate * size / MIB, p50_ns=times[(count - 1) // 2],
                p99_ns=times[(99 * count - 1) // 100], max_ns=times[-1])


def timed(count, operation, gate=None, batch=None):
    samples = []
    if gate:
        gate.wait()
    start = monotonic_ns()
    for i in range(count):
        if gate and i and i % batch == 0:
            gate.wait()
        t = monotonic_ns()
        operation(i)
        samples.append(monotonic_ns() - t)
    return start, monotonic_ns(), samples


def serial(count, operation):
    start, end, samples = timed(count, operation)
    return end - start, samples


def parallel(count, operations, batch):
    # Keep both streams active across the file even when one fits in RAM.
    gate = threading.Barrier(len(operations), timeout=300)

    def worker(operation):
        try:
            return timed(count, operation, gate, batch)
        except threading.BrokenBarrierError:
            # Let pool.map reach the peer that raised the original I/O error.
            return None
        except BaseException:
            gate.abort()
            raise

    with ThreadPoolExecutor(len(operations)) as pool:
        rows = list(pool.map(worker, operations))
    require(all(rows), "worker barrier timed out")
    elapsed = max(end for _, end, _ in rows) - min(start for start, _, _ in rows)
    return elapsed, [samples for _, _, samples in rows]


@contextmanager
def opened(parent, name, flags=os.O_RDONLY, *, length=None):
    fd = os.open(name, flags | os.O_NOFOLLOW | os.O_NONBLOCK, 0o600, dir_fd=parent)
    try:
        entry = os.fstat(fd)
        require(entry.st_dev == os.fstat(parent).st_dev and
                (flags & os.O_DIRECTORY or (stat.S_ISREG(entry.st_mode) and entry.st_nlink == 1)), "unexpected entry")
        if length is not None:
            require(entry.st_size == length, f"wrong size for {name}")
        yield fd
    finally:
        os.close(fd)


@contextmanager
def scratch(point, profile, run_id):
    require(point.is_absolute() and point != point.parent and point.resolve(strict=True) == point,
            "expected an absolute directory without symlinks")
    # Pin the mount before checking it. A later unmount must never redirect
    # writes or cleanup to the directory underneath it.
    parent = os.open(point, os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        if not profile.smoke:
            require(os.fstat(parent).st_dev != point.parent.stat().st_dev, "expected a dedicated mount")
        space = os.fstatvfs(parent)
        require(space.f_bavail * space.f_frsize >= profile.stream_mib * MIB + profile.pages * PAGE,
                "insufficient space for mixed workload")
        name = f"s6-files-{token(run_id)}"
        os.mkdir(name, 0o700, dir_fd=parent)
        with opened(parent, name, os.O_DIRECTORY) as root:
            yield root
            require(os.path.samestat(os.fstat(root), os.stat(name, dir_fd=parent, follow_symlinks=False)),
                    "lost scratch directory")
        os.rmdir(name, dir_fd=parent)
    finally:
        os.close(parent)


def data(tag, index, size=PAGE):
    return shake_128(f"{SEED}/{tag}/{index}".encode()).digest(size)


def create(root, name, content):
    with opened(root, name, NEW) as fd:
        require(os.write(fd, content) == len(content), "short write")
        os.fsync(fd)


def check(root, name, content):
    with opened(root, name, length=len(content)) as fd:
        require(os.read(fd, len(content)) == content, f"read mismatch in {name}")


def cold(fd):
    # Only advise on our own clean data. Metadata and device caches can survive.
    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)


def listing(directory):
    # shoraFS fixes the entry set at opendir. Duplicating the descriptor
    # held since mkdir would list the original empty directory.
    with opened(directory, ".", os.O_DIRECTORY) as view:
        return sorted(os.listdir(view))


def small(root, p, size, jobs):
    names = [f"file-{i}" for i in range(p.files)]
    with ExitStack() as stack:
        dirs = []
        for i in range(p.directories):
            os.mkdir(f"dir-{i}", 0o700, dir_fd=root)
            dirs.append(stack.enter_context(opened(root, f"dir-{i}", os.O_DIRECTORY)))
        entries = [(fd, name) for fd in dirs for name in names]
        contents = [data(size, i, size * 1024) for i in range(len(entries))]

        def write(i):
            create(*entries[i], contents[i])
            if (i + 1) % p.files == 0:
                os.fsync(entries[i][0])

        def lookup(i):
            fd, name = entries[i]
            info = os.stat(name, dir_fd=fd, follow_symlinks=False)
            require(stat.S_ISREG(info.st_mode) and info.st_size == size * 1024, "stat mismatch")

        def read_dir(i):
            require(listing(dirs[i]) == names, "directory mismatch")

        def remove(i):
            fd, name = entries[i]
            os.unlink(name, dir_fd=fd)
            if (i + 1) % p.files == 0:
                os.fsync(fd)

        jobs[f"create-{size}k"] = serial(len(entries), write)
        for entry in entries:
            with opened(*entry) as fd:
                cold(fd)
        for phase in PHASES:
            jobs[f"stat-{size}k-{phase}"] = serial(len(entries), lookup)
            jobs[f"list-{size}k-{phase}"] = serial(len(dirs), read_dir)
            jobs[f"read-{size}k-{phase}"] = serial(len(entries), lambda i: check(*entries[i], contents[i]))
        jobs[f"unlink-{size}k"] = serial(len(entries), remove)
    for i in range(p.directories):
        os.rmdir(f"dir-{i}", dir_fd=root)


def transactions(root, p, jobs):
    def writer(fd, blocks):
        def append(i):
            require(os.write(fd, blocks[i]) == PAGE, "short append")
            os.fsync(fd)
        return append

    logs = {f"log-{n}": [data(f"log-{n}", i) for i in range(p.transactions)] for n in range(p.writers)}
    with ExitStack() as stack:
        operations = [writer(stack.enter_context(opened(root, name, NEW | os.O_APPEND)), blocks)
                      for name, blocks in logs.items()]
        os.fsync(root)
        elapsed, samples = parallel(p.transactions, operations, p.transactions)
        jobs["append-sync"] = elapsed, [t for lane in samples for t in lane]
    for name, blocks in logs.items():
        check(root, name, b"".join(blocks))
        os.unlink(name, dir_fd=root)

    values = [data("publish", i) for i in range(p.transactions)]

    def publish(i):
        create(root, "pending", values[i])
        os.rename("pending", f"final-{i}", src_dir_fd=root, dst_dir_fd=root)
        os.fsync(root)

    jobs["rename-sync"] = serial(p.transactions, publish)
    for i, value in enumerate(values):
        check(root, f"final-{i}", value)
        os.unlink(f"final-{i}", dir_fd=root)


def offsets(p, hot):
    rng = random.Random(p.seed)
    if hot:
        pages = rng.sample(range(p.pages), p.pages // 32)
        return [page for _ in range(p.hot_passes) for page in rng.sample(pages, len(pages))]
    return [rng.randrange(p.pages) for _ in range(p.pages // 4)]


def overwriter(fd, expected, tag, pages, batch):
    blocks = [data(tag, i) for i in range(len(pages))]
    for page, block in zip(pages, blocks, strict=True):
        expected[page * PAGE:(page + 1) * PAGE] = block

    def write(i):
        require(os.pwrite(fd, blocks[i], pages[i] * PAGE) == PAGE, "short overwrite")
        if (i + 1) % batch == 0 or i + 1 == len(pages):
            os.fsync(fd)
    return write


def rewrites(root, p, jobs):
    for name in ("random", "hot"):
        expected = bytearray(data("seed", 0, p.pages * PAGE))
        pages = offsets(p, name == "hot")
        with opened(root, name, NEW) as fd:
            require(os.write(fd, expected) == len(expected), "short seed")
            os.fsync(fd)
            jobs[name] = serial(len(pages), overwriter(fd, expected, name, pages, p.sync_every))
        check(root, name, expected)
        os.unlink(name, dir_fd=root)


def mixed(root, p, jobs):
    blocks = [data("large", i, MIB) for i in range(p.stream_mib)]
    expected = bytearray(data("side", 0, p.pages * PAGE))
    rng = random.Random(p.seed)
    pages = [rng.randrange(p.pages) for _ in blocks]
    with opened(root, "side", NEW) as side:
        require(os.write(side, expected) == len(expected), "short seed")
        os.fsync(side)
        for phase in ("write", "read-cold", "read-warm"):
            with opened(root, "large", NEW if phase == "write" else os.O_RDONLY) as fd:
                if phase == "read-cold":
                    cold(fd)

                def stream(i):
                    if phase == "write":
                        require(os.write(fd, blocks[i]) == MIB, "short stream write")
                        if i + 1 == len(blocks):
                            os.fsync(fd)
                    else:
                        require(os.read(fd, MIB) == blocks[i], "stream read mismatch")

                writer = overwriter(side, expected, phase, pages, p.sync_every)
                elapsed, (large, small) = parallel(len(blocks), [stream, writer], p.sync_every)
                jobs[f"mixed-{phase}"] = elapsed, large
                jobs[f"writer-{phase}"] = elapsed, small
                require(os.fstat(fd).st_size == len(blocks) * MIB, "wrong stream length")
            check(root, "side", expected)
    for name in ("large", "side"):
        os.unlink(name, dir_fd=root)


def tree(root, p, jobs):
    # Keep the source archive off the measured filesystem. Only our generated
    # regular files are extracted, without links, ownership or timestamp changes.
    archive = io.BytesIO()
    modules = {}
    with tarfile.open(fileobj=archive, mode="w") as tar:
        for i in range(p.directories):
            module = f"module-{i}"
            modules[module] = {}
            for j in range(p.files):
                name = f"unit-{j}.cpp"
                text = f"namespace m{i}_{j} {{\n" + "".join(f"int item{k} = {i+j+k};\n" for k in range(8 << (j % 6)))
                content = (text + "}\n").encode()
                modules[module][name] = content
                info = tarfile.TarInfo(f"{module}/{name}")
                info.size = len(content)
                tar.addfile(info, io.BytesIO(content))
    archive.seek(0)
    with tarfile.open(fileobj=archive, mode="r:") as tar:
        def extract(i):
            module = f"module-{i}"
            os.mkdir(module, 0o700, dir_fd=root)
            with opened(root, module, os.O_DIRECTORY) as fd:
                for name in modules[module]:
                    info = tar.next()
                    require(info.isfile() and info.name == f"{module}/{name}", "unexpected archive member")
                    with tar.extractfile(info) as source:
                        create(fd, name, source.read())
                os.fsync(fd)
            os.fsync(root)

        jobs["extract"] = serial(len(modules), extract)
        require(tar.next() is None, "extra archive member")

    for module, files in modules.items():
        with opened(root, module, os.O_DIRECTORY) as fd:
            require(sorted(os.listdir(fd)) == sorted(files), "tree mismatch")
            for name, content in files.items():
                check(fd, name, content)

    def delete(i):
        module = f"module-{i}"
        with opened(root, module, os.O_DIRECTORY) as fd:
            for name in modules[module]:
                os.unlink(name, dir_fd=fd)
            os.fsync(fd)
        os.rmdir(module, dir_fd=root)
        os.fsync(root)

    jobs["delete"] = serial(len(modules), delete)


def run(point, label, p, series, rep):
    require(type(rep) is int and rep in ROUNDS, "invalid repetition")
    record = dict(label=token(label), settings=settings(p, series), rep=rep, run_id=uuid.uuid4().hex)
    jobs = {}
    with scratch(point, p, record["run_id"]) as root:
        for size in p.sizes_kib:
            small(root, p, size, jobs)
        transactions(root, p, jobs)
        rewrites(root, p, jobs)
        mixed(root, p, jobs)
        tree(root, p, jobs)
        require(not listing(root), "unexpected files after deletion")
    record["jobs"] = {name: summary(p, name, count, size, *jobs[name]) for name, count, size in plan(p)}
    return dict(**record, verified=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--label", required=True)
    parser.add_argument("--series", help="common setup identifier, required for full runs")
    parser.add_argument("--rep", type=int, choices=ROUNDS, default=1)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--smoke", action="store_true", help="also accepts an ordinary local directory")
    mode.add_argument("--full", action="store_true", help="requires a dedicated mount")
    args = parser.parse_args()
    if args.full and not args.series:
        parser.error("--full requires --series")
    profile = SMOKE if args.smoke else FULL
    # The default alarm action stops all threads, including blocked peers.
    signal.signal(signal.SIGALRM, signal.SIG_DFL)
    signal.alarm(profile.timeout_s)
    try:
        print(json.dumps(run(args.directory, args.label, profile, args.series or "local", args.rep)))
    except (OSError, ValueError) as error:
        parser.error(str(error))
