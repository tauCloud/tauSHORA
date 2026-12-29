"""File-only full-volume workload for an operator-provided disposable shoraFS mount.

The site owns device selection, formatting, staging, checkpoints and mount
lifecycle. This module has no device arguments. It only creates a new regular
file, continues on its original descriptor, then verifies a read-only reopen.
"""

from contextlib import contextmanager
from hashlib import sha256
import mmap
import os
import random
import stat
import struct
from time import monotonic_ns

MIB = 1 << 20
GIB = 1024 * MIB
CHUNK = 8 * MIB
PAGE = 4096
CAPACITY = 51628 * 512 * MIB
INTERVAL = 32 * GIB
SEED = 47011


def require(ok, message):
    if not ok:
        raise ValueError(message)


def target_bytes(capacity):
    """Smallest whole group reaching 95% of the *usable* volume."""
    require(type(capacity) is int and capacity >= CHUNK * 20, "volume too small")
    return (capacity * 19 + CHUNK * 20 - 1) // (CHUNK * 20) * CHUNK


@contextmanager
def payload(point, create):
    require(point.is_absolute() and point.resolve(strict=True) == point, "expected a dedicated mount")
    flags = os.O_CREAT | os.O_EXCL | os.O_RDWR | os.O_DIRECT if create else os.O_RDONLY | os.O_NONBLOCK
    # Pin the directory and check the pinned object. If the daemon exits
    # at any point, a path lookup could reach the host filesystem below.
    root = os.open(point, os.O_PATH | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        device = os.fstat(root).st_dev
        require(device != os.stat(point.parent).st_dev, "expected a dedicated mount")
        fd = os.open("full-v9", flags | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600, dir_fd=root)
    finally:
        os.close(root)
    try:
        details = os.fstat(fd)
        require(stat.S_ISREG(details.st_mode) and details.st_nlink == 1 and details.st_dev == device,
                "invalid payload")
        yield fd
    finally:
        os.close(fd)


def stamp(buf, offset, generation):
    # Identify a torn or misdirected prefix/suffix of every 1 MiB callback.
    for i in range(0, CHUNK, MIB):
        struct.pack_into("<QQ", buf, i, offset + i, generation)
        struct.pack_into("<QQ", buf, i + MIB - 16, offset + i + MIB - 16, generation)


def _base():
    # Fixed across Python versions. Payload contents are highly repetitive.
    return sha256(b"tauSHORA-full-v9").digest() * (CHUNK // 32)


def _summary(times, sync_ns, elapsed_ns):
    times.sort()
    return dict(elapsed_ns=elapsed_ns, sync_ns=sync_ns, calls=len(times),
                p99_ns=times[(len(times) * 99 - 1) // 100], max_ns=times[-1],
                seconds=sum(n >= 10**9 for n in times))


def write_range(fd, buf, start, end, generation):
    require(0 <= start < end and not (start % CHUNK or end % CHUNK), "unaligned range")
    times = []
    begin = monotonic_ns()
    for offset in range(start, end, CHUNK):
        stamp(buf, offset, generation)
        t = monotonic_ns()
        require(os.pwrite(fd, buf, offset) == CHUNK, "short group write")
        times.append(monotonic_ns() - t)
    t = monotonic_ns()
    os.fdatasync(fd)
    done = monotonic_ns()
    return dict(start=start, end=end, generation=generation, **_summary(times, done - t, done - begin))


def fill(fd, capacity, record, interval=INTERVAL):
    require(os.fstat(fd).st_size == 0 and interval >= CHUNK and interval % CHUNK == 0,
            "need an empty file and whole intervals")
    size = target_bytes(capacity)
    with mmap.mmap(-1, CHUNK) as buf:
        buf[:] = _base()
        for start in range(0, size, interval):
            end = min(size, start + interval)
            row = write_range(fd, buf, start, end, 0)
            require(os.fstat(fd).st_size == end, "unpublished length")
            record("fill", row)
    return size


def patches(batch, pages, hot):
    rng = random.Random(SEED + batch)
    for i in range(pages):
        pos = rng.randrange(hot // PAGE) * PAGE
        yield pos, struct.pack("<QQQQ", pos, batch, i, SEED) * (PAGE // 32)


def churn(fd, size, record, *, span=GIB, turns=32, batches=128, pages=4096):
    """Overwrite a rotating eight-span prefix, then random pages in its first span."""
    require(os.fstat(fd).st_size == size and 0 < span <= size // 8 and span % CHUNK == 0
            and min(turns, batches, pages) > 0, "invalid overwrite plan")
    with mmap.mmap(-1, CHUNK) as buf:
        buf[:] = _base()
        for n in range(turns):
            start = (n % 8) * span
            record("overwrite", write_range(fd, buf, start, start + span, n + 1))
    with mmap.mmap(-1, PAGE) as buf:
        for n in range(batches):
            times = []
            begin = monotonic_ns()
            for pos, data in patches(n, pages, span):
                buf[:] = data
                t = monotonic_ns()
                require(os.pwrite(fd, buf, pos) == PAGE, "short page write")
                times.append(monotonic_ns() - t)
            t = monotonic_ns()
            os.fdatasync(fd)
            end = monotonic_ns()
            record("random", dict(batch=n, **_summary(times, end - t, end - begin)))
    require(os.fstat(fd).st_size == size, "overwrite changed length")


def verify(fd, size, *, span=GIB, turns=32, batches=128, pages=4096, samples=256):
    """Compare every changed byte and evenly distributed whole original groups."""
    require(size % CHUNK == 0 and os.fstat(fd).st_size == size and 1 < samples <= size // CHUNK
            and span % CHUNK == 0 and 0 < span <= size // 8, "invalid verification size")
    # Store only each page's last batch and ordinal, never the whole hot region.
    latest = {}
    for n in range(batches):
        for i, (pos, _) in enumerate(patches(n, pages, span)):
            latest[pos] = (n, i)
    generations = {(n % 8): n + 1 for n in range(turns)}
    selected = {i * (size // CHUNK - 1) // (samples - 1) * CHUNK for i in range(samples)}
    selected.update(range(0, 8 * span, CHUNK))
    digest = sha256()
    original = _base()
    buf = bytearray(CHUNK)
    for offset in sorted(selected):
        buf[:] = original
        stamp(buf, offset, generations.get(offset // span, 0))
        if offset < span:
            for i in range(0, CHUNK, PAGE):
                pos = offset + i
                if pos in latest:
                    n, ordinal = latest[pos]
                    buf[i:i + PAGE] = struct.pack("<QQQQ", pos, n, ordinal, SEED) * (PAGE // 32)
        got = os.pread(fd, CHUNK, offset)
        require(got == buf, f"incorrect cold data at group offset {offset}")
        digest.update(struct.pack("<Q", offset))
        digest.update(got)
    return dict(size=size, checked_bytes=len(selected) * CHUNK, modified_pages=len(latest),
                sample_sha256=digest.hexdigest())
