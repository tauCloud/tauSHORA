#!/usr/bin/env python3
"""Exercise shoraFS kernel caching on file members, or dispatch packets without a mount."""
import argparse
from collections import Counter
from contextlib import contextmanager
import ctypes
import errno
import json
import mmap
import os
from pathlib import Path
import re
import select
import stat
from struct import pack, unpack_from
import subprocess
import sys
import tempfile
import time

from shorafs import mounted, require

PAGE = 4096
CACHE = "--kernel-cache"


def format_volume(binary, root, version=3):
    members = [root / f"member-{i}" for i in range(4)]
    quiet = dict(check=True, stdout=subprocess.DEVNULL, timeout=60)
    for member in members:
        subprocess.run([binary / "shora", "native-member-create", member, "4", "8", "16"], **quiet)
    subprocess.run([binary / "shora", "native-array-create", "raid10", "test", "5", *members], **quiet)
    subprocess.run([binary / "shora", "native-volume-create", "files", "3", *members], **quiet)
    subprocess.run([binary / "shorafs", "mkfs", "files", "--format", str(version), *members], **quiet)
    return members


def opcodes(log):
    # Count incoming packets, including ENOSYS replies supplied by libfuse.
    return Counter(re.findall(r"opcode: (\w+) \(", log.decode()))


# Linux fuse.h protocol 7.38. Feed the actual request loop over pipes
# using the test target's fuse_session_custom_io transport.
@contextmanager
def dispatch(fs, members, *options, trace=None):
    with tempfile.TemporaryFile() as log:
        proc = subprocess.Popen([fs, "mount", "files", "-", *options, *members],
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log)
        seq = 0

        def receive():
            buf = bytearray()
            length = 16
            while len(buf) < length:
                require(select.select([proc.stdout], [], [], 60)[0], "dispatch timeout")
                chunk = os.read(proc.stdout.fileno(), length - len(buf))
                require(chunk, "short FUSE reply")
                buf.extend(chunk)
                if len(buf) == 16:
                    length = unpack_from("I", buf)[0]
            return bytes(buf)

        def request(op, ino, data=b"", error=0, invalidate=None):
            nonlocal seq
            seq += 1
            header = pack("IIQQIIII", 40 + len(data), op, seq, ino, os.getuid(), os.getgid(), os.getpid(), 0)
            proc.stdin.write(header + data)
            proc.stdin.flush()
            if op == 2:  # FORGET
                return
            if invalidate is not None:
                notice = receive()
                require(notice == pack("IiQQqq", 40, 2, 0, invalidate, -1, 0), f"inval_inode {notice!r}")
            buf = receive()
            if error is None:
                return unpack_from("i", buf, 4)[0]
            require(len(buf) >= 16 and unpack_from("IiQ", buf) == (len(buf), -error, seq),
                    f"opcode {op} expected errno {error}, got {buf[:32]!r}")
            return buf[16:]

        try:
            yield request
            proc.stdin.close()
            require(proc.wait(timeout=60) == 0, "dispatch exit")
            if trace is not None:
                log.seek(0)
                trace.extend(log.read())
        except BaseException:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
            log.seek(0)
            sys.stderr.write(log.read().decode())
            raise
        finally:
            proc.stdin.close()
            proc.stdout.close()


NO_OPEN, NO_OPENDIR = 1 << 17, 1 << 24
PLUS, AUTO, WRITEBACK, ATOMIC = 1 << 13, 1 << 14, 1 << 16, 1 << 3


def initialize(send, support=NO_OPEN | NO_OPENDIR):
    offered = PLUS | AUTO | WRITEBACK | ATOMIC | (1 << 5) | support
    return unpack_from("I", send(26, 0, pack("IIII48x", 7, 38, 1 << 17, offered)), 12)[0]


def reclaimed(send, ino):
    # FORGET has no reply. A different worker can take GETATTR first.
    for _ in range(100):
        error = send(3, ino, bytes(16), error=None)
        if error:
            break
        time.sleep(.01)
    require(error == -errno.ENOENT, f"inode {ino} not reclaimed")


def probes(send, ino, fh):
    send(25, ino, pack("QIIQ", fh, 0, 0, 0), errno.ENOSYS)  # FLUSH
    send(22, ino, bytes(8) + b"security.capability\0", errno.ENOSYS)
    send(34, ino, pack("II", os.R_OK, 0), errno.ENOSYS)  # ACCESS


def dispatch_handles(fs, members, workers, version):
    trace = bytearray()
    with dispatch(fs, members, CACHE, "--workers", str(workers), "--fuse-debug", trace=trace) as send:
        initialize(send)
        create = pack("IIII", os.O_RDWR, stat.S_IFREG | 0o600, 0, 0)
        entry = send(35, 1, create + b"held\0")
        ino = unpack_from("Q", entry)[0]
        writer = unpack_from("Q", entry, 128)[0]
        reader, flags = unpack_from("QI", send(14, ino, bytes(8)))
        require(reader and flags == 2, "read-only OPEN on a writable mount")
        probes(send, ino, reader)
        # FALLOCATE has no flags from open(2). Only the second handle
        # should trigger a barrier before the final unmount sync.
        synchronous = unpack_from("Q", send(14, ino, pack("II", os.O_RDWR | os.O_DSYNC, 0)))[0]
        for fh, flags in ((writer, os.O_RDWR), (synchronous, os.O_RDWR | os.O_DSYNC)):
            send(43, ino, pack("QQQII", fh, 0, PAGE, 16, 0))
            send(18, ino, pack("QIIQ", fh, flags, 0, 0))
        if version == 2:
            send(10, 1, b"held\0", errno.EBUSY)
            send(18, ino, pack("QIIQ", reader, 0, 0, 0))
            send(10, 1, b"held\0")
        else:
            send(10, 1, b"held\0")
            require(send(15, ino, pack("QQIIQII", reader, 0, PAGE, 0, 0, 0, 0)) == bytes(PAGE),
                    "unlinked reader lost data")
            send(18, ino, pack("QIIQ", reader, 0, 0, 0))
            require(unpack_from("I", send(3, ino, bytes(16)), 80)[0] == 0, "lost CREATE reference")
        send(2, ino, pack("Q", 1))
        reclaimed(send, ino)
    counts = opcodes(trace)
    require(all(counts[op] == 1 for op in ("FLUSH", "GETXATTR", "ACCESS", "CREATE")) and
            counts["OPEN"] == 2 and counts["RELEASE"] == 3, f"dispatch counts {counts}")
    require(json.loads(trace.splitlines()[-1])["syncs"] == 2, "per-handle range sync")


def dispatch_test(fs, members, root, workers):
    create = pack("IIII", os.O_RDWR, stat.S_IFREG | 0o600, 0, 0)
    open_dir = pack("II", os.O_RDONLY | os.O_DIRECTORY, 0)
    opts = ["--workers", str(workers)]

    def open_reply(buf):
        return unpack_from("QI", buf)

    def read(fh, size=PAGE, offset=0):
        return pack("QQIIQII", fh, offset, size, 0, 0, 0, 0)

    def write(fh, data, mapped=False):
        return pack("QQIIQII", fh, 0, len(data), int(mapped), 0, os.O_RDWR, 0) + data

    def entries(buf):
        while buf:
            node, generation, ttl, attr = unpack_from("QQQQ", buf)
            ino, cookie, n, kind = unpack_from("QQII", buf, 128)
            yield buf[152:152+n], (node, ino, cookie, generation, ttl, attr, kind)
            buf = buf[(152 + n + 7) & ~7:]

    # The same build must keep its original negotiation and reply bytes.
    with dispatch(fs, members, *opts) as send:
        flags = initialize(send)
        require(not flags & (PLUS | AUTO | WRITEBACK), "default capabilities changed")
        send(1, 1, b"absent\0", errno.ENOENT)
        entry = send(35, 1, create + b"a\0")
        require(entry[16:40] == bytes(24) and open_reply(entry[128:])[1] == 1, "default CREATE flags")
        a = unpack_from("Q", entry)[0]
        require(send(3, a, bytes(16))[:12] == bytes(12), "default GETATTR timeout")
        fh, flags = open_reply(send(14, a, bytes(8)))
        require(flags == 1, "default OPEN flags")
        probes(send, a, fh)
        require(open_reply(send(27, 1, open_dir))[1] == 0, "default OPENDIR flags")

    with dispatch(fs, members, *opts, "--read-only") as send:
        initialize(send)
        require(open_reply(send(14, a, bytes(8)))[1] == 1, "default read-only OPEN")
        require(open_reply(send(27, 1, open_dir))[1] == 0, "default read-only OPENDIR")

    with dispatch(fs, members, CACHE, *opts, "--stage", root / "stage", "131072",
                  "--pipeline-writes") as send:
        flags = initialize(send)
        require(flags & (PLUS | AUTO) == PLUS | AUTO and not flags & (WRITEBACK | ATOMIC), "INIT flags")
        require(unpack_from("QQQ", send(1, 1, b"missing\0")) == (0, 0, 1), "negative TTL")
        entry = send(1, 1, b"a\0")
        a, generation, name_ttl, attr_ttl = unpack_from("QQQQ", entry)
        require(a > 1 and (generation, name_ttl, attr_ttl) == (1, 1, 1), "positive TTL")
        fh, flags = open_reply(send(14, a, pack("II", os.O_RDWR | os.O_DIRECT, 0)))
        require(flags == 2, "O_DIRECT must use Linux direct I/O on a cached inode")
        send(16, a, write(fh, b"a" * PAGE))
        changed = send(4, a, pack("I64xI16x", 1, stat.S_IFREG | 0o6750))
        require(changed[:12] == bytes(12) and unpack_from("I", changed, 76)[0] & 0o6000, "set-ID TTL")
        send(16, a, write(fh, b"b" * PAGE))
        staged = send(3, a, bytes(16))
        require(staged[:12] == bytes(12) and not unpack_from("I", staged, 76)[0] & 0o6000, "staged mode or TTL")
        send(20, a, pack("QII", fh, 0, 0))
        require(unpack_from("Q", send(3, a, bytes(16)))[0] == 1, "drained attributes uncached")
        send(16, a, write(fh, b"c" * PAGE, True), invalidate=a)
        dest = send(35, 1, create + b"b\0")
        b = unpack_from("Q", dest)[0]
        out, flags = open_reply(dest[128:])
        require(flags == 2 and unpack_from("QQ", dest, 16) == (1, 1), "cached CREATE")
        send(47, a, pack("7Q", fh, 0, b, out, 0, PAGE, 0), invalidate=a)
        require(send(15, b, read(out)) == b"c" * PAGE, "copy data")
        view, flags = open_reply(send(27, 1, open_dir))
        require(flags == 0, "writable snapshots shared")
        listing = dict(entries(send(44, 1, read(view))))
        require(listing[b"."][0] == listing[b".."][0] == 0 and
                listing[b"a"][:6] == (a, a, 3, 1, 1, 0), "plus dot entries, cookies or staged TTL")
        # Just too short for the last record. FORGET below must balance exactly.
        short = dict(entries(send(44, 1, read(view, 159, 3))))
        require(not short, "partial plus record")
        send(18, b, pack("QIIQ", out, os.O_RDWR, 0, 0))
        send(2, b, pack("Q", 1))  # drop CREATE, keep the plus reference
        send(12, 1, pack("Q", 1) + b"a\0b\0")
        old = dict(entries(send(44, 1, read(view))))
        require(old[b"a"][:2] == (0, a) and old[b"b"][:2] == (0, b), "stale plus entry")
        require(unpack_from("I", send(3, b, bytes(16)), 16 + 64)[0] == 0, "open victim link count")
        send(2, b, pack("Q", 1))
        reclaimed(send, b)
        require(unpack_from("Q", send(1, 1, b"b\0"))[0] == a, "replacement lookup")
        send(20, a, pack("QII", fh, 0, 0))
        # A pending append reports its visible size immediately, but the
        # worker still has to publish the timestamps.
        send(4, a, pack("I84x", 8))
        send(16, a, write(fh, b"p" * (32 * PAGE)))
        appended = send(3, a, bytes(16))
        require(unpack_from("Q", appended, 24)[0] == 32 * PAGE, "append size")
        for _ in range(50):
            time.sleep(.05)
            published = send(3, a, bytes(16))
            if unpack_from("Q", published)[0]:
                break
        require(unpack_from("Q", published)[0] == 1 and
                (appended[:12] == bytes(12) or appended == published), "append publication")
        sub = unpack_from("Q", send(9, 1, pack("II", 0o700, 0) + b"sub\0"))[0]

    for bounded in ([], ["--bounded"]):
        with dispatch(fs, members, CACHE, *opts, "--read-only", *bounded) as send:
            flags = initialize(send)
            require(bool(flags & PLUS) == (not bounded), "bounded plus negotiation")
            entry = send(1, 1, b"b\0")
            require(unpack_from("QQ", entry, 16) == (1, 1), "read-only TTL")
            send(14, a, bytes(8), errno.ENOSYS)
            require(send(15, a, read(0)) == b"p" * PAGE, "handleless READ")
            send(20, a, bytes(16))
            probes(send, a, 0)
            send(27, 1, open_dir, errno.ENOSYS)
            listing = send(28, 1, read(0))
            require(unpack_from("Q", listing, 64)[0] in (a, sub), "handleless READDIR")
            require(len(send(28, sub, read(0))) == 64, "empty subdirectory")
            require(send(28, 1, read(0, PAGE, 2)) == listing[64:], "resumed directory cookie")
            if not bounded:
                require(dict(entries(send(44, 1, read(0))))[b"b"][0] == a, "handleless READDIRPLUS")

    # Each capability is independent. Never turn ENOSYS into an application
    # error on an older kernel, or merge two read-ahead streams.
    for support, extra in [(0, []), (NO_OPEN, []), (NO_OPENDIR, []),
                           (NO_OPEN | NO_OPENDIR, ["--read-ahead", "65536"])]:
        with dispatch(fs, members, CACHE, *opts, "--read-only", *extra) as send:
            initialize(send, support)
            if support & NO_OPEN and not extra:
                send(14, a, bytes(8), errno.ENOSYS)
            else:
                fh, flags = open_reply(send(14, a, bytes(8)))
                require(fh and flags == 2, "read-only OPEN fallback")
                send(18, a, pack("QIIQ", fh, 0, 0, 0))
            if support & NO_OPENDIR:
                send(27, 1, open_dir, errno.ENOSYS)
            else:
                view, flags = open_reply(send(27, 1, open_dir))
                require(view and flags == 10, "read-only OPENDIR fallback")
                send(29, 1, pack("QIIQ", view, os.O_DIRECTORY, 0, 0))
    dispatch_handles(fs, members, workers, 3)
    legacy = root / "format2"
    legacy.mkdir()
    dispatch_handles(fs, format_volume(fs.parent, legacy, 2), workers, 2)
    print(f"PASS libfuse dispatch --workers {workers}", flush=True)


def mutate(fn, *args, **kwargs):
    """Keep the observing process, its open descriptions and mapping alive."""
    pid = os.fork()
    if not pid:
        try:
            fn(*args, **kwargs)
        except BaseException:
            sys.excepthook(*sys.exc_info())
            os._exit(1)
        os._exit(0)
    require(os.waitpid(pid, 0)[1] == 0, f"child {fn.__name__} failed")


@contextmanager
def opened(path, flags):
    fd = os.open(path, flags)
    try:
        yield fd
    finally:
        os.close(fd)


@contextmanager
def observe(path):
    """Prime both reads and stats. Check the cached view before any direct I/O."""
    with opened(path, os.O_RDONLY) as cached, opened(path, os.O_RDONLY | os.O_DIRECT) as direct, \
            mmap.mmap(cached, PAGE, mmap.MAP_SHARED, mmap.PROT_READ) as view:
        ino = os.fstat(cached).st_ino

        def check(data, links=1, name=None):
            info = os.fstat(cached)
            require((info.st_ino, info.st_size, info.st_nlink) == (ino, len(data), links), f"fstat {path}")
            require(os.pread(cached, len(data) + 1, 0) == data, f"cached bytes {path}")
            if data:
                require(view[:min(PAGE, len(data))] == data[:PAGE], f"shared mapping {path}")
            if links:
                current = name or path
                require(current.stat().st_ino == ino and current.read_bytes() == data, f"fresh open {current}")
            with mmap.mmap(-1, (len(data) // PAGE + 1) * PAGE) as buf:
                n = os.preadv(direct, [buf], 0)
                require(n == len(data) and buf[:n] == data, f"direct bytes {path}")
            require(os.fstat(direct).st_ino == ino and os.fstat(direct).st_nlink == links, f"direct fstat {path}")
            return info

        yield check


def update(path, data, offset=0, flags=0):
    with opened(path, os.O_RDWR | flags) as fd:
        if flags & os.O_DIRECT:
            with mmap.mmap(-1, len(data)) as buf:
                buf[:] = data
                done = os.pwritev(fd, [buf], offset)
        elif flags & os.O_APPEND:
            done = os.write(fd, data)
        else:
            done = os.pwrite(fd, data, offset)
        require(done == len(data), "short write")


def mapped_write(path):
    with opened(path, os.O_RDWR) as fd, mmap.mmap(fd, PAGE, mmap.MAP_SHARED) as view:
        view[3:6] = b"map"
        view.flush()
        os.fsync(fd)


def allocate(path, mode, offset, length, flags):
    libc = ctypes.CDLL(None, use_errno=True)
    with opened(path, os.O_RDWR | flags) as fd:
        if libc.fallocate(fd, mode, ctypes.c_int64(offset), ctypes.c_int64(length)):
            raise OSError(ctypes.get_errno(), "fallocate")


def copy(src, dest):
    with opened(src, os.O_RDONLY) as source, opened(dest, os.O_RDWR | os.O_DSYNC) as out:
        require(os.copy_file_range(source, out, PAGE, 0, PAGE - 3) == PAGE, "short range copy")


def sync(path):
    with opened(path, os.O_RDONLY) as fd:
        os.fsync(fd)


def contents(fs, point):
    path, source = point / "data", point / "source"
    expected = bytearray(b"a" * (4 * PAGE))
    path.write_bytes(expected)
    source.write_bytes(b"s" * PAGE)
    sync(path)
    with observe(path) as check:
        before = check(expected)
        mutate(os.chmod, path, 0o6750)
        require(stat.S_IMODE(check(expected).st_mode) == 0o6750, "chmod")
        mutate(update, path, b"b" * PAGE)
        expected[:PAGE] = b"b" * PAGE
        require(stat.S_IMODE(check(expected).st_mode) == 0o750, "staged write retained set-ID")
        mutate(sync, point)
        after = check(expected)
        require(after.st_mtime_ns > before.st_mtime_ns and after.st_ctime_ns > before.st_ctime_ns, "drain times")
        mutate(os.chmod, path, 0o6750)
        check(expected)
        mutate(os.chown, path, os.getuid(), os.getgid())
        require(stat.S_IMODE(check(expected).st_mode) == 0o750, "chown retained set-ID")
        stamp = (123456789, 1600000000123456789)
        mutate(os.utime, path, ns=stamp)
        st = check(expected)
        require((st.st_atime_ns, st.st_mtime_ns) == stamp, "utimens")
        require(path.stat().st_atime_ns > stamp[0], "atime after direct read")

        mutate(update, path, b"d" * PAGE, 0, os.O_DIRECT | os.O_SYNC)
        expected[:PAGE] = b"d" * PAGE
        require(check(expected).st_mtime_ns > stamp[1], "direct synchronous mtime")
        mutate(update, path, b"edges", PAGE - 2)
        expected[PAGE-2:PAGE+3] = b"edges"
        check(expected)
        mutate(sync, path)
        before = check(expected)
        mutate(mapped_write, path)
        expected[3:6] = b"map"
        require(check(expected).st_mtime_ns > before.st_mtime_ns, "msync metadata")
        mutate(update, path, b"tail", 0, os.O_APPEND)
        expected.extend(b"tail")
        before = check(expected)
        mutate(os.truncate, path, 2 * PAGE - 1)
        del expected[2*PAGE-1:]
        st = check(expected)
        require(st.st_mtime_ns > before.st_mtime_ns and st.st_ctime_ns > before.st_ctime_ns, "shrink times")
        mutate(os.truncate, path, 4 * PAGE)
        expected.extend(bytes(4 * PAGE - len(expected)))
        before = check(expected)
        require(before.st_blocks == 16, "sparse growth allocation")
        mutate(update, path, b"x" * PAGE, 2 * PAGE)
        expected[2*PAGE:3*PAGE] = b"x" * PAGE
        check(expected)
        # No barrier or further edit. Wait less than the attribute TTL for
        # publication by the maintenance thread (250 ms staging age).
        deadline = time.monotonic() + 0.9
        while path.stat().st_blocks == 16 and time.monotonic() < deadline:
            time.sleep(.02)
        st = check(expected)
        require(st.st_blocks == 24 and st.st_mtime_ns > before.st_mtime_ns, "idle publication")
        for mode, start, length, flags, blocks in (
                (3, PAGE, PAGE, os.O_DIRECT, 16),       # PUNCH_HOLE | KEEP_SIZE
                (17, PAGE, PAGE, 0, 24),                # ZERO_RANGE | KEEP_SIZE
                (16, 4 * PAGE - 2, 6, os.O_DSYNC, 40)):
            before = check(expected)
            mutate(allocate, path, mode, start, length, flags)
            expected[start:start+length] = bytes(length)
            st = check(expected)
            require(st.st_blocks == blocks and st.st_ctime_ns > before.st_ctime_ns
                    and st.st_mtime_ns > before.st_mtime_ns, f"range mode {mode}")
        mutate(os.utime, source, ns=stamp)
        require(source.stat().st_atime_ns == stamp[0], "source atime priming")
        before = check(expected)
        mutate(copy, source, path)
        expected[PAGE-3:2*PAGE-3] = b"s" * PAGE
        st = check(expected)
        require(source.stat().st_atime_ns > stamp[0] and st.st_mtime_ns > before.st_mtime_ns
                and st.st_ctime_ns > before.st_ctime_ns, "copy times")
        # These two controls drain the file without a FUSE write or fsync.
        for action, byte in (("pin", b"i"), ("prefetch", b"j")):
            before = check(expected)
            mutate(update, path, byte * PAGE, 2 * PAGE)
            expected[2*PAGE:3*PAGE] = byte * PAGE
            check(expected)
            subprocess.run([fs, "cache", action, path], check=True, stdout=subprocess.DEVNULL, timeout=60)
            require(check(expected).st_mtime_ns > before.st_mtime_ns, f"{action} publication")
            if action == "pin":
                subprocess.run([fs, "cache", "unpin", path], check=True, stdout=subprocess.DEVNULL, timeout=60)
                check(expected)
        for args in (["cache", "stats"], ["cache", "drop"], ["cache", "tier"], ["gc"]):
            subprocess.run([fs, *args, path], check=True, stdout=subprocess.DEVNULL, timeout=60)
            check(expected)
        mutate(sync, path)
    path = point / "append"
    path.write_bytes(b"a" * PAGE)
    with observe(path) as check:
        check(b"a" * PAGE)
        mutate(update, path, b"", 0, os.O_TRUNC)
        check(b"")
        tail = b"p" * (32 * PAGE)
        mutate(update, path, tail, 0, os.O_APPEND)
        check(tail)
        mutate(sync, path)
        check(tail)
    return expected


def exchange(a, b):
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.renameat2(-100, os.fsencode(a), -100, os.fsencode(b), 2):
        raise OSError(ctypes.get_errno(), "RENAME_EXCHANGE")


def namespace(point):
    left, right = point / "left", point / "right"
    require(not left.exists() and not right.exists(), "prime negative directory entries")
    parent = point.stat()
    mutate(left.mkdir)
    require(left.is_dir() and point.stat().st_mtime_ns > parent.st_mtime_ns, "mkdir")
    mutate(right.mkdir)
    a, b, new = left / "a", right / "b", left / "new"
    require(not a.exists() and os.listdir(left) == [], "prime negative file entry")
    x, y = b"x" * PAGE, b"y" * PAGE
    mutate(a.write_bytes, x)
    require(os.listdir(left) == ["a"] and a.read_bytes() == x, "create")
    mutate(os.mknod, b, stat.S_IFREG | 0o600)
    require(b.stat().st_size == 0 and os.listdir(right) == ["b"], "mknod")
    mutate(update, b, y)
    with observe(a) as first, observe(b) as second, opened(left, os.O_DIRECTORY) as old, \
            opened(a, os.O_RDWR) as held:
        one, two = first(x), second(y)
        parents = left.stat(), right.stat()
        mutate(exchange, a, b)
        require(first(x, name=b).st_ctime_ns > one.st_ctime_ns and
                second(y, name=a).st_ctime_ns > two.st_ctime_ns, "exchange ctime")
        for folder, prev in zip((left, right), parents):
            now = folder.stat()
            require(now.st_mtime_ns > prev.st_mtime_ns and now.st_ctime_ns > prev.st_ctime_ns, "exchange parent")
        before = a.stat()
        require(not new.exists(), "prime rename destination")
        mutate(os.rename, a, new)
        require(not a.exists() and second(y, name=new).st_ctime_ns > before.st_ctime_ns, "rename")
        require(os.listdir(old) == ["a"] and not a.exists(), "deleted name resurrected by old snapshot")
        require(os.listdir(left) == ["new"], "cached listing after rename")
        parents = left.stat(), right.stat()
        before = b.stat()
        mutate(os.replace, b, new)
        require(not b.exists() and first(x, name=new).st_ctime_ns > before.st_ctime_ns, "replace")
        second(y, links=0)
        require(left.stat().st_mtime_ns > parents[0].st_mtime_ns and
                right.stat().st_mtime_ns > parents[1].st_mtime_ns, "replace parents")
        before = new.stat()
        mutate(new.unlink)
        require(not new.exists() and first(x, links=0).st_ctime_ns > before.st_ctime_ns, "unlink")
        mutate(new.write_bytes, y)
        require(new.stat().st_ino not in (one.st_ino, two.st_ino) and new.read_bytes() == y, "recreate")
        mutate(os.pwrite, held, b"z" * PAGE, 0)
        first(b"z" * PAGE, links=0)
        require(new.read_bytes() == y, "orphan write affected new inode")
        second(y, links=0)
        require(os.listdir(old) == ["a"] and os.listdir(left) == ["new"], "opening snapshot changed")
    require(os.listdir(right) == [], "stale destination listing")
    mutate(right.rmdir)
    require(not right.exists() and "right" not in os.listdir(point), "rmdir")
    sync(left)
    sync(point)


def measure(log, label, count, cycle, cold=False, **expected):
    before = opcodes(log.read_bytes())
    for i in range(count):
        cycle(i)
    # Linux queues RELEASE asynchronously. Keep it in the right interval.
    deadline = time.monotonic() + 5
    while True:
        seen = opcodes(log.read_bytes()) - before
        if seen["RELEASE"] >= expected.get("RELEASE", 0) or time.monotonic() >= deadline:
            break
        time.sleep(.01)
    print(f"{label} x{count} {dict(sorted(seen.items()))}", flush=True)
    for op in ("OPEN", "READ", "CREATE", "WRITE", "RELEASE", "FLUSH", "GETXATTR", "ACCESS", "FSYNC"):
        if cold and op == "READ":
            continue  # The write-through cache may already hold the pages.
        if cold and op in ("FLUSH", "GETXATTR"):
            require(seen[op] <= 1, f"repeated {op}")
            continue
        require(seen[op] == expected.get(op, 0), f"{label} {op} count {seen[op]}")


def warm_reads(log, path, data, readonly):
    def cycle(_):
        with opened(path, os.O_RDONLY) as fd:
            require(os.read(fd, len(data)) == data, "warm reopen")

    # Prime the name, pages and the connection-wide ENOSYS responses.
    measure(log, "first open/read/close", 1, cycle, cold=True, OPEN=1, RELEASE=int(not readonly))
    require(os.access(path, os.R_OK), "access")
    first = opcodes(log.read_bytes())
    require(first["FLUSH"] <= 1 and first["GETXATTR"] <= 1 and not first["ACCESS"],
            f"cold probes {first}")
    handles = 0 if readonly else 8
    measure(log, "read-only reopen" if readonly else "writable reopen", 8, cycle,
            OPEN=handles, RELEASE=handles)


def writable_counts(fs, members, point, opts, log):
    data = b"w" * (4 * PAGE)
    paths = [point / f"count-{i}" for i in range(9)]

    def create(i):
        with opened(paths[i], os.O_WRONLY | os.O_CREAT | os.O_EXCL) as fd:
            require(os.write(fd, data) == len(data), "short create write")

    with log.open("wb") as out, mounted(fs, members, point, *opts, "--fuse-debug", stats=out):
        base = os.statvfs(point).f_bfree
        measure(log, "first create/write/close", 1, lambda _: create(8), cold=True, CREATE=1, WRITE=1, RELEASE=1)
        measure(log, "create/write/close", 8, create, CREATE=8, WRITE=8, RELEASE=8)
        warm_reads(log, paths[0], data, False)
        with opened(paths[0], os.O_RDONLY) as held:
            for path in paths:
                path.unlink()
            require(os.fstat(held).st_nlink == 0 and os.read(held, len(data)) == data, "unlinked reader")
            require(os.statvfs(point).f_bfree < base, "reclaimed before last close")
        deadline = time.monotonic() + 15
        while os.statvfs(point).f_bfree != base:
            require(time.monotonic() < deadline, "unlinked files not reclaimed")
            time.sleep(.02)


def mounted_test(fs, members, root, workers):
    point = root / "mount"
    point.mkdir()
    opts = [CACHE, "--workers", str(workers)]
    log = root / "requests"
    writable_counts(fs, members, point, opts, log)
    with mounted(fs, members, point, *opts, "--stage", root / "stage", "131072",
                 "--pipeline-writes", "--read-ahead", "65536") as daemon:
        expected = contents(fs, point)
        namespace(point)
        # Force directory and file data, then leave an orphan at the cut.
        victim = point / "orphan"
        victim.write_bytes(b"z" * PAGE)
        with observe(victim) as check:
            check(b"z" * PAGE)
            mutate(victim.unlink)
            check(b"z" * PAGE, links=0)
            sync(point)
            # No intervening fsync or clean unmount can rescue this edit.
            mutate(update, point / "append", b"q" * PAGE, 0, os.O_DSYNC | os.O_DIRECT)
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "SIGKILL")
    (root / "stage").unlink()
    subprocess.run([fs, "check", "files", *members], check=True, timeout=120)
    for mode in (["--read-only", "--bounded"], []):
        with log.open("wb") as out, mounted(fs, members[::-1], point, *opts, *mode, "--fuse-debug", stats=out):
            if mode:
                warm_reads(log, point / "data", expected, True)
            for _ in range(2):
                require(set(os.listdir(point)) == {"data", "source", "left", "append"} and
                        os.listdir(point / "left") == ["new"], "namespace after remount")
            if mode:
                seen = opcodes(log.read_bytes())
                require(seen["OPENDIR"] == 1 and not seen["RELEASEDIR"], f"directory probes {seen}")
            with observe(point / "append") as check:
                check(b"q" * PAGE + b"p" * (31 * PAGE))
            with observe(point / "data") as check:
                before = check(expected)
                check(expected)
                if mode:
                    require((point / "data").stat().st_atime_ns == before.st_atime_ns, "read-only atime")
                else:
                    mutate(update, point / "data", b"r" * PAGE, 0, os.O_DIRECT)
                    expected[:PAGE] = b"r" * PAGE
                    check(expected)
                    sync(point / "data")
            require((point / "left/new").read_bytes() == b"y" * PAGE, "recreated file after crash")

    # One cold page and one O_DIRECT read. Reopening must not discard the page.
    report = root / "report"
    with report.open("wb") as out, mounted(fs, members, point, *opts, "--read-only", "--request-stats",
                                           "--fuse-debug", stats=out):
        warm_reads(report, point / "source", b"s" * PAGE, True)
        with opened(point / "source", os.O_RDONLY | os.O_DIRECT) as fd, mmap.mmap(-1, PAGE) as buf:
            require(os.preadv(fd, [buf], 0) == PAGE and buf[:] == b"s" * PAGE, "direct read")
    stats = json.loads(report.read_text().splitlines()[-1])
    require(stats["kernel_cache"] == 1 and stats["request_read_count"] == 2, "unexpected FUSE reads")
    print(f"PASS mounted kernel cache and SIGKILL recovery --workers {workers}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin-dir", type=Path, required=True)
    parser.add_argument("--dispatch", action="store_true", help="no mount, requires shorafs_dispatch")
    parser.add_argument("--inside", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    binary = args.bin_dir.resolve()
    if not args.dispatch:
        if not Path("/dev/fuse").is_char_device():
            sys.exit("mounted test requires /dev/fuse")
        if not args.inside:
            os.execvp("unshare", ["unshare", "--map-root-user", "--mount", "--propagation", "private",
                                  sys.executable, __file__, "--inside", "--bin-dir", str(binary)])
    for workers in (1, 4):
        with tempfile.TemporaryDirectory(prefix="shorafs-kernel-") as tmp:
            root = Path(tmp)
            members = format_volume(binary, root)
            if args.dispatch:
                dispatch_test(binary / "shorafs_dispatch", members, root, workers)
            else:
                mounted_test(binary / "shorafs", members, root, workers)
