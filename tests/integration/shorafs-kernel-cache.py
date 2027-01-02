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
import socket
import stat
from statistics import median
from struct import pack, unpack_from
import subprocess
import sys
import tempfile
import time

from shorafs import bind_log, format_option, mounted, native_options, require

PAGE = 4096
CACHE = "--kernel-cache"
NO_OPEN_OPTION = "--no-open"


def format_volume(binary, root, version=3, logged=False):
    members = [root / f"member-{i}" for i in range(4)]
    quiet = dict(check=True, stdout=subprocess.DEVNULL, timeout=60)
    for member in members:
        subprocess.run([binary / "shora", "native-member-create", member, "4", "8", "16"], **quiet)
    subprocess.run([binary / "shora", "native-array-create", "raid10", "test", "5", *native_options(version, logged), *members], **quiet)
    subprocess.run([binary / "shora", "native-volume-create", "files", "4" if version == 4 else "3", *members], **quiet)
    subprocess.run([binary / "shorafs", "mkfs", "files", "--format", str(version), *members], **quiet)
    return members


def opcodes(log):
    # Count incoming packets, including ENOSYS replies supplied by libfuse.
    return Counter(re.findall(r"opcode: (\w+) \(", log.decode()))


# Linux fuse.h protocol 7.38. Feed the actual request loop over pipes
# using the test target's fuse_session_custom_io transport.
@contextmanager
def dispatch(fs, members, *options, trace=None, crash=False, barrier=None, read_barrier=None,
             metadata_barrier=None, pass_fds=(), timeout=60, scan_barrier=None, packets=False):
    with tempfile.TemporaryFile() as log:
        extra = dict(pass_fds=pass_fds)
        if barrier or read_barrier or metadata_barrier or scan_barrier:
            link, channel = barrier or read_barrier or metadata_barrier or scan_barrier
            key = "SHORAFS_TEST_READ" if read_barrier else "SHORAFS_TEST_BARRIER"
            if metadata_barrier:
                key = "SHORAFS_TEST_METADATA"
            if scan_barrier:
                key = "SHORAFS_TEST_SCAN"
            env = dict(os.environ, SHORAFS_TEST_SOCKET=str(channel.fileno()))
            env[key] = str(link)
            extra = dict(pass_fds=(channel.fileno(),), env=env)
        command = [fs, "mount", "files", "-", *options, *members]
        if packets:
            reader, target = socket.socketpair(type=socket.SOCK_SEQPACKET)
            with reader, target:
                proc = subprocess.Popen(command, stdin=reader, stdout=subprocess.PIPE, stderr=log, **extra)
                proc.stdin = os.fdopen(target.detach(), "wb", buffering=0)
        else:
            proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, **extra)
        seq = 0

        def receive():
            buf = bytearray()
            length = 16
            while len(buf) < length:
                require(select.select([proc.stdout], [], [], timeout)[0], "dispatch timeout")
                chunk = os.read(proc.stdout.fileno(), length - len(buf))
                require(chunk, "short FUSE reply")
                buf.extend(chunk)
                if len(buf) == 16:
                    length = unpack_from("I", buf)[0]
            return bytes(buf)

        def request(op, ino, data=b"", error=0, invalidate=None, uid=None, wait=True, invalidate_dirs=()):
            nonlocal seq
            seq += 1
            sender = os.getuid() if uid is None else uid
            header = pack("IIQQIIII", 40 + len(data), op, seq, ino, sender, os.getgid(), os.getpid(), 0)
            proc.stdin.write(header + data)
            proc.stdin.flush()
            if not wait:
                return seq
            if op in (2, 42):  # FORGET, BATCH_FORGET
                return
            if invalidate is not None:
                notice = receive()
                require(notice == pack("IiQQqq", 40, 2, 0, invalidate, -1, 0), f"inval_inode {notice!r}")
            for directory in invalidate_dirs:
                notice = receive()
                require(notice == pack("IiQQqq", 40, 2, 0, directory, 0, 0), f"directory invalidation {notice!r}")
            buf = receive()
            if error is None:
                return unpack_from("i", buf, 4)[0]
            require(len(buf) >= 16 and unpack_from("IiQ", buf) == (len(buf), -error, seq),
                    f"opcode {op} expected errno {error}, got {buf[:32]!r}")
            return buf[16:]

        try:
            request.pid = proc.pid
            request.pipes = proc.stdout, proc.stdin
            request.receive = receive
            request.reply_ready = lambda: bool(select.select([proc.stdout], [], [], 0)[0])
            yield request
            if crash:
                proc.kill()
            else:
                proc.stdin.close()
            require(proc.wait(timeout=timeout) == (-9 if crash else 0), "dispatch exit")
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
    reply = send(26, 0, pack("IIII48x", 7, 38, 1 << 17, offered))
    send.background = unpack_from("HH", reply, 16)
    return unpack_from("I", reply, 12)[0]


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


def forget_batch(send, inodes):
    send(42, 0, pack("II", len(inodes), 0) + b"".join(pack("QQ", ino, 1) for ino in inodes))


def unlink_cost(binary):
    """Single-worker pipe time through the last FORGET. Exclude creation and sync."""
    def drop(send, group):
        if len(group) == 1:
            send(2, group[0], pack("Q", 1))
        else:
            forget_batch(send, group)

    data = b"x" * (4 * PAGE)
    names = [f"file-{i}\0".encode() for i in range(32)]
    with tempfile.TemporaryDirectory(prefix="shorafs-unlink-") as tmp:
        members = format_volume(binary, Path(tmp))
        with dispatch(binary / "shorafs_dispatch", members, CACHE, NO_OPEN_OPTION) as send:
            initialize(send)
            # The process clock excludes the Python driver and time asleep
            # on pipes. Wall time also includes scheduling on a shared host.
            clock = ctypes.c_int()
            require(ctypes.CDLL(None).clock_getcpuclockid(send.pid, ctypes.byref(clock)) == 0, "daemon clock")
            samples = {(group, cached): [] for group in (1, 16) for cached in (False, True)}
            for trial in range(12):
                for group, cached in (reversed(samples) if trial % 2 else samples):
                    inodes = []
                    for name in names:
                        entry = send(35, 1, pack("IIII", os.O_RDWR, stat.S_IFREG | 0o600, 0, 0) + name)
                        ino = unpack_from("Q", entry)[0]
                        fh = unpack_from("Q", entry, 128)[0]
                        send(16, ino, pack("QQIIQII", fh, 0, len(data), 0, 0, os.O_RDWR, 0) + data)
                        send(18, ino, pack("QIIQ", fh, os.O_RDWR, 0, 0))
                        inodes.append(ino)
                    send(30, 1, bytes(16))
                    # Same packets in both cases. Moving FORGET before UNLINK
                    # forces direct removal as a control for the orphan edit.
                    cpu = time.clock_gettime_ns(clock.value)
                    start = time.perf_counter_ns()
                    for i in range(0, len(names), group):
                        if not cached:
                            drop(send, inodes[i:i+group])
                        for name in names[i:i+group]:
                            send(10, 1, name)
                        if cached:
                            drop(send, inodes[i:i+group])
                    # Serial dispatch. A round trip fences the last one-way request.
                    send(3, inodes[-1], bytes(16), errno.ENOENT)
                    elapsed = time.perf_counter_ns() - start
                    cost = time.clock_gettime_ns(clock.value) - cpu
                    if trial:
                        samples[group, cached].append((cost, elapsed))
            for (group, cached), times in samples.items():
                cpu, wall = (median(values) / len(names) / 1000 for values in zip(*times))
                print(f"FORGET group {group}, cached={cached}, median of {len(times)} x "
                      f"{len(names)} unlinks, CPU {cpu:.2f}, wall {wall:.2f} us/file", flush=True)


def dispatch_handles(fs, members, workers, version, *extra, support=NO_OPEN | NO_OPENDIR):
    trace = bytearray()
    with dispatch(fs, members, CACHE, *extra, "--workers", str(workers), "--fuse-debug", trace=trace) as send:
        initialize(send, support)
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


def dispatch_test(fs, members, root, workers, version, logs):
    create = pack("IIII", os.O_RDWR, stat.S_IFREG | 0o600, 0, 0)
    open_dir = pack("II", os.O_RDONLY | os.O_DIRECTORY, 0)
    opts = ["--workers", str(workers), *logs]

    def open_reply(buf):
        return unpack_from("QI", buf)

    def read(fh, size=PAGE, offset=0):
        return pack("QQIIQII", fh, offset, size, 0, 0, 0, 0)

    def write(fh, data, mapped=False, flags=os.O_RDWR, offset=0):
        return pack("QQIIQII", fh, offset, len(data), int(mapped), 0, flags, 0) + data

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

    stage = ["--stage", root / "stage", "131072", "--pipeline-writes"] if version == 3 and not logs else []
    with dispatch(fs, members, CACHE, *opts, *stage) as send:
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
        require(unpack_from("QI", staged) == (int(not stage), 0) and not unpack_from("I", staged, 76)[0] & 0o6000, "staged mode or TTL")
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
        require(flags == (10 if logs else 0), "writable OPENDIR flags")
        listing = dict(entries(send(44, 1, read(view))))
        require(listing[b"."][0] == listing[b".."][0] == 0 and
                listing[b"a"][:6] == (a, a, 3, 1, 1, int(not stage)), "plus dot entries, cookies or staged TTL")
        # Just too short for the last record. FORGET below must balance exactly.
        short = dict(entries(send(44, 1, read(view, 159, 3))))
        require(not short, "partial plus record")
        send(18, b, pack("QIIQ", out, os.O_RDWR, 0, 0))
        send(2, b, pack("Q", 1))  # drop CREATE, keep the plus reference
        send(12, 1, pack("Q", 1) + b"a\0b\0", invalidate_dirs=(1,) if logs else ())
        old = dict(entries(send(44, 1, read(view, offset=2))))
        require(old[b"a"][:2] == (0, a) and old[b"b"][:2] == (0, b), "stale plus entry")
        require(unpack_from("I", send(3, b, bytes(16)), 16 + 64)[0] == 0, "open victim link count")
        send(2, b, pack("Q", 1))
        reclaimed(send, b)
        require(unpack_from("Q", send(1, 1, b"b\0"))[0] == a, "replacement lookup")
        send(20, a, pack("QII", fh, 0, 0))
        # A pending append reports its visible size immediately, but the
        # worker still has to publish the timestamps.
        send(4, a, pack("I84x", 8))
        # A logged connection negotiates at most 64 KiB per packet.
        chunk = (16 if logs else 32) * PAGE
        for offset in range(0, 32 * PAGE, chunk):
            send(16, a, write(fh, b"p" * chunk, offset=offset))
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

    for bounded in ([[], ["--bounded"]] if version == 3 and not logs else [[]]):
        with dispatch(fs, members, CACHE, *opts, "--read-only", *bounded) as send:
            flags = initialize(send)
            require(bool(flags & PLUS) == (not bounded), "bounded plus negotiation")
            entry = send(1, 1, b"b\0")
            require(unpack_from("QQ", entry, 16) == (1, 1), "read-only TTL")
            send(14, a, bytes(8), errno.ENOSYS)
            require(send(15, a, read(0)) == b"p" * PAGE, "handleless READ")
            send(47, a, pack("7Q", 0, 0, a, 0, PAGE, PAGE, 0), errno.EROFS)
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
    trace = bytearray()
    with dispatch(fs, members, CACHE, NO_OPEN_OPTION, *opts, "--fuse-debug", trace=trace) as send:
        flags = initialize(send)
        require(flags & PLUS and not flags & (WRITEBACK | ATOMIC), "no-open INIT")
        # A CREATE before no_open takes effect can lose its RELEASE on
        # older Linux. The CREATE lookup remains until eviction.
        entry = send(35, 1, create + b"created\0")
        created = unpack_from("Q", entry)[0]
        writer, flags = open_reply(entry[128:])
        require(writer and flags == 2, "missing CREATE handle")
        send(14, a, pack("II", os.O_RDWR | os.O_DIRECT, 0), errno.ENOSYS)
        node = send(8, 1, pack("IIII", stat.S_IFREG | 0o600, 0, 0, 0) + b"node\0")
        ino = unpack_from("Q", node)[0]
        send(16, ino, write(0, b"x" * PAGE, flags=os.O_WRONLY | os.O_DIRECT | os.O_DSYNC))
        send(16, ino, write(0, b"y", flags=os.O_WRONLY | os.O_APPEND | os.O_SYNC, offset=PAGE))
        require(send(15, ino, read(0, PAGE+1)) == b"x" * PAGE + b"y", "handleless WRITE flags")
        send(4, ino, pack("I84x", 8))  # O_TRUNC via SETATTR
        require(not send(15, ino, read(0)), "handleless truncate")
        send(16, ino, write(0, b"r" * PAGE))
        # The same connection can fall back on a reopened destination
        # and still offload a copy to a new file without a sync.
        send(47, a, pack("7Q", 0, 0, ino, 0, 0, PAGE, 0), errno.EOPNOTSUPP)
        require(send(15, ino, read(0)) == b"r" * PAGE, "refused copy changed destination")
        send(43, ino, pack("QQQII", 0, 0, PAGE, 16, 0))
        send(43, created, pack("QQQII", writer, 0, PAGE, 16, 0))
        send(16, ino, write(0, b"m" * PAGE, True, flags=0), invalidate=ino)
        send(47, ino, pack("7Q", 0, 0, created, writer, 0, PAGE, 0), invalidate=ino)
        require(send(15, created, read(writer)) == b"m" * PAGE, "CREATE copy")
        view, flags = open_reply(send(27, 1, open_dir))
        require(view and flags == (10 if logs else 0), "writable directory lost its handle")
        children = dict(entries(send(44, 1, read(view))))
        require(children[b"node"][0] == ino and children[b"created"][0] == created, "plus counts")
        send(10, 1, b"created\0", invalidate_dirs=(1,) if logs else ())
        send(10, 1, b"node\0")
        forget_batch(send, [created, ino])  # retain one reference each
        for old in (created, ino):
            require(unpack_from("I", send(3, old, bytes(16)), 80)[0] == 0, "lost unlinked inode")
            require(send(15, old, read(0)) == b"m" * PAGE, "lost unlinked data")
        stale = dict(entries(send(44, 1, read(view, offset=2))))
        require(stale[b"node"][0] == stale[b"created"][0] == 0, "stale snapshot acquired references")
        # A live inode at the end of the batch must not hide the victims.
        require(unpack_from("Q", send(1, 1, b"b\0"))[0] == a, "live inode")
        forget_batch(send, [ino, created, a])
        reclaimed(send, created)
        reclaimed(send, ino)
        # Newer Linux sends RELEASE even after switching to no_open.
        entry = send(35, 1, pack("IIII", os.O_RDWR | os.O_DSYNC, stat.S_IFREG | 0o600, 0, 0) + b"replace\0")
        target = unpack_from("Q", entry)[0]
        handle, _ = open_reply(entry[128:])
        send(47, a, pack("7Q", 0, 0, target, handle, 0, PAGE, 0), invalidate=a)
        send(18, target, pack("QIIQ", handle, os.O_RDWR | os.O_DSYNC, 0, 0))
        send(1, 1, b"replace\0")
        send(12, 1, pack("Q", 1) + b"b\0replace\0")
        require(send(15, target, read(0)) == b"p" * PAGE, "replaced victim")
        send(2, target, pack("Q", 2))
        reclaimed(send, target)
        send(29, 1, pack("QIIQ", view, os.O_DIRECTORY, 0, 0))
    # Two flagged writes, handleless fallocate, mapped write, synchronous
    # CREATE copy and unmount. No barrier on the ordinary write or copy.
    require(json.loads(trace.splitlines()[-1])["syncs"] == 6, "no-open sync count")
    counts = opcodes(trace)
    expected = dict(OPEN=1, CREATE=2, RELEASE=1, MKNOD=1, WRITE=4, SETATTR=1, FALLOCATE=2,
                    COPY_FILE_RANGE=3, OPENDIR=1, RELEASEDIR=1, READDIRPLUS=2, UNLINK=2,
                    FORGET=1, BATCH_FORGET=2)
    require(all(counts[op] == n for op, n in expected.items()), f"no-open dispatch counts {counts}")

    # Kill the daemon before RELEASE, FORGET or clean unmount. A single
    # synchronous write through handle zero must cover the orphan edit.
    with dispatch(fs, members, CACHE, NO_OPEN_OPTION, *opts, crash=True) as send:
        initialize(send)
        live = unpack_from("Q", send(1, 1, b"replace\0"))[0]
        send(14, live, pack("II", os.O_RDWR | os.O_DSYNC, 0), errno.ENOSYS)
        entry = send(35, 1, create + b"gone\0")
        gone = unpack_from("Q", entry)[0]
        send(16, gone, write(open_reply(entry[128:])[0], b"z" * PAGE))
        send(10, 1, b"gone\0")
        send(16, live, write(0, b"s" * PAGE, flags=os.O_RDWR | os.O_DSYNC))
    # Include the hidden orphan before writable recovery frees it.
    subprocess.run([fs.with_name("shorafs"), "check", "files", *logs, *members], check=True, timeout=120)
    for mode in (["--read-only", "--bounded"] if version == 3 and not logs else ["--read-only"], []):
        with dispatch(fs, members, CACHE, NO_OPEN_OPTION, *opts, *mode) as send:
            initialize(send)
            require(unpack_from("Q", send(1, 1, b"gone\0"))[0] == 0, "orphan name restored")
            require(unpack_from("Q", send(1, 1, b"replace\0"))[0] == live, "recovered name")
            send(14, live, bytes(8), errno.ENOSYS)
            require(send(15, live, read(0)) == b"s" * PAGE, "lost synchronous write")
            free = unpack_from("Q", send(17, 1), 8)[0]
            if mode:
                before_cleanup = free
            else:
                require(free == before_cleanup + 1, "orphan recovery after SIGKILL")
                send(3, gone, bytes(16), errno.ENOENT)
    dispatch_handles(fs, members, workers, version, *logs)
    dispatch_handles(fs, members, workers, version, *logs, NO_OPEN_OPTION, support=NO_OPENDIR)
    dispatch_handles(fs, members, workers, version, *logs, NO_OPEN_OPTION, "--read-ahead", "65536")
    legacy = root / "format2"
    legacy.mkdir()
    dispatch_handles(fs, format_volume(fs.parent, legacy, 2), workers, 2, NO_OPEN_OPTION)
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


def contents(fs, point, zero_open):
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
        # A splice fallback can get all the source pages from Linux.
        if not zero_open:
            require(source.stat().st_atime_ns > stamp[0], "copy source atime")
        require(st.st_mtime_ns > before.st_mtime_ns and st.st_ctime_ns > before.st_ctime_ns, "copy times")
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


def namespace(point, rewind):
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
        expected = ["new"] if rewind else ["a"]
        require(os.listdir(old) == expected and not a.exists(), "deleted name resurrected by old snapshot")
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
        require(os.listdir(old) == expected and os.listdir(left) == ["new"], "wrong view at offset zero")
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
    return seen


def warm_reads(log, path, data, zero_open):
    def cycle(_):
        with opened(path, os.O_RDONLY) as fd:
            require(os.read(fd, len(data)) == data, "warm reopen")

    # Prime the name, pages and the connection-wide ENOSYS responses.
    measure(log, "first open/read/close", 1, cycle, cold=True, OPEN=1, RELEASE=int(not zero_open))
    require(os.access(path, os.R_OK), "access")
    first = opcodes(log.read_bytes())
    require(first["FLUSH"] <= 1 and first["GETXATTR"] <= 1 and not first["ACCESS"],
            f"cold probes {first}")
    handles = 0 if zero_open else 8
    seen = measure(log, "handleless reopen" if zero_open else "ordinary reopen", 8, cycle,
                   OPEN=handles, RELEASE=handles)
    if zero_open:
        require(not seen, f"warm reopens sent requests {seen}")


def wait_for_space(point, free):
    deadline = time.monotonic() + 15
    while os.statvfs(point).f_bfree != free:
        require(time.monotonic() < deadline, "unlinked files not reclaimed")
        time.sleep(.02)


@contextmanager
def hold(path, kind, data):
    if kind == "mapping":
        # Python mmap can keep a duplicate descriptor. Use one VMA alone.
        libc = ctypes.CDLL(None, use_errno=True)
        libc.mmap.restype = ctypes.c_void_p
        with opened(path, os.O_RDONLY) as fd:
            addr = libc.mmap(None, ctypes.c_size_t(len(data)), mmap.PROT_READ,
                             mmap.MAP_SHARED, fd, ctypes.c_int64(0))
        if addr == ctypes.c_void_p(-1).value:
            raise OSError(ctypes.get_errno(), "mmap")
        try:
            yield
            require(ctypes.string_at(addr, len(data)) == data, "orphan mapping")
        finally:
            require(libc.munmap(ctypes.c_void_p(addr), ctypes.c_size_t(len(data))) == 0, "munmap")
    elif kind == "killed client":
        with opened(path, os.O_RDONLY) as fd:
            child = subprocess.Popen([sys.executable, "-c", "import signal; signal.pause()"], pass_fds=(fd,))
        try:
            yield
            require(child.poll() is None, "client exited early")
        finally:
            child.kill()
            require(child.wait(timeout=10) == -9, "client SIGKILL")
    else:
        with opened(path, os.O_PATH if kind == "O_PATH" else os.O_RDONLY) as fd:
            yield
            require(os.fstat(fd).st_nlink == 0, "unlinked descriptor")
            if kind != "O_PATH":
                require(os.read(fd, len(data)) == data, "unlinked data")


def lifetime_counts(log, path, kind, data):
    point = path.parent
    free = os.statvfs(point).f_bfree
    before = opcodes(log.read_bytes())
    with hold(path, kind, data):
        path.unlink()
        require(os.statvfs(point).f_bfree == free, f"premature reclaim with {kind}")
    wait_for_space(point, free + len(data) // PAGE)
    seen = opcodes(log.read_bytes()) - before
    print(f"unlink with {kind} {dict(sorted(seen.items()))}", flush=True)
    require(seen["UNLINK"] == 1 and seen["FORGET"] + seen["BATCH_FORGET"] >= 1 and
            not (seen["OPEN"] or seen["RELEASE"] or seen["FLUSH"]), f"{kind} requests {seen}")


def copy_counts(log, source, dest, data, create):
    if not create:
        update(dest, b"!" * len(data))
    before = opcodes(log.read_bytes())
    flags = os.O_CREAT | os.O_EXCL if create else os.O_DSYNC
    with opened(source, os.O_RDONLY) as src, opened(dest, os.O_WRONLY | flags) as out:
        done = 0
        while done < len(data):
            n = os.copy_file_range(src, out, len(data) - done)
            require(n > 0, "short copy")
            done += n
    require(dest.read_bytes() == data, "copy contents")
    free = os.statvfs(dest.parent).f_bfree
    dest.unlink()
    wait_for_space(dest.parent, free + len(data) // PAGE)
    seen = opcodes(log.read_bytes()) - before
    print(f"copy and unlink, create={create} {dict(sorted(seen.items()))}", flush=True)
    require(seen["COPY_FILE_RANGE"] + seen["COPY_FILE_RANGE_64"] >= 1 and not seen["OPEN"] and
            seen["CREATE"] == int(create) and seen["RELEASE"] <= int(create) and
            bool(seen["WRITE"]) != create, f"range copy path {seen}")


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
        zero_open = NO_OPEN_OPTION in opts
        if zero_open:
            # Keep a CREATE handle across the OPEN that switches Linux
            # into no_open. Its RELEASE depends on the kernel version.
            before = opcodes(log.read_bytes())
            free = os.statvfs(point).f_bfree
            created = point / "held-create"
            with opened(created, os.O_RDWR | os.O_CREAT | os.O_EXCL) as fd:
                require(os.write(fd, data) == len(data), "held create")
                warm_reads(log, paths[0], data, True)
                created.unlink()
                require(os.pread(fd, len(data), 0) == data and os.statvfs(point).f_bfree < free,
                        "lost CREATE across OPEN")
            wait_for_space(point, free)
            seen = opcodes(log.read_bytes()) - before
            print(f"CREATE across OPEN {dict(sorted(seen.items()))}", flush=True)
            require(seen["RELEASE"] <= 1 and seen["CREATE"] == seen["WRITE"] == 1, f"CREATE counts {seen}")
            for kind in ("reader", "mapping", "killed client", "O_PATH"):
                lifetime_counts(log, paths.pop(), kind, data)
            dest = paths.pop()
            copy_counts(log, paths[0], dest, data, False)
            copy_counts(log, paths[0], dest, data, True)
        else:
            warm_reads(log, paths[0], data, False)
        with opened(paths[0], os.O_RDONLY) as held:
            for path in paths:
                path.unlink()
            require(os.fstat(held).st_nlink == 0 and os.read(held, len(data)) == data, "unlinked reader")
            require(os.statvfs(point).f_bfree < base, "reclaimed before last close")
        wait_for_space(point, base)


def mounted_test(fs, members, root, workers, zero_open, version, logs):
    point = root / "mount"
    point.mkdir()
    opts = [CACHE, "--workers", str(workers), *logs]
    if zero_open:
        opts.append(NO_OPEN_OPTION)
    print(f"mount {' '.join(opts)}", flush=True)
    log = root / "requests"
    writable_counts(fs, members, point, opts, log)
    window = [] if zero_open else ["--read-ahead", "65536"]
    stage = ["--stage", root / "stage", "131072", "--pipeline-writes"] if version == 3 and not logs else []
    with mounted(fs, members, point, *opts, *stage, *window) as daemon:
        expected = contents(fs, point, zero_open)
        namespace(point, bool(logs))
        # Force directory and file data, then leave an orphan at the cut.
        victim = point / "orphan"
        victim.write_bytes(b"z" * PAGE)
        with observe(victim) as check:
            check(b"z" * PAGE)
            mutate(victim.unlink)
            check(b"z" * PAGE, links=0)
            sync(point)
            # No intervening fsync or clean unmount can rescue this edit.
            if zero_open and workers == 4:
                mutate(copy, point / "source", point / "append")
                recovered = b"p" * (PAGE - 3) + b"s" * PAGE + b"p" * (30 * PAGE + 3)
            else:
                mutate(update, point / "append", b"q" * PAGE, 0, os.O_DSYNC | os.O_DIRECT)
                recovered = b"q" * PAGE + b"p" * (31 * PAGE)
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "SIGKILL")
    if stage:
        (root / "stage").unlink()
    subprocess.run([fs, "check", "files", *logs, *members], check=True, timeout=120)
    for mode in (["--read-only", "--bounded"] if version == 3 and not logs else ["--read-only"], []):
        with log.open("wb") as out, mounted(fs, members[::-1], point, *opts, *mode, "--fuse-debug", stats=out):
            if mode:
                before_cleanup = os.statvfs(point).f_bfree
                warm_reads(log, point / "data", expected, True)
            else:
                require(os.statvfs(point).f_bfree > before_cleanup, "orphan retained after writable recovery")
            for _ in range(2):
                require(set(os.listdir(point)) == {"data", "source", "left", "append"} and
                        os.listdir(point / "left") == ["new"], "namespace after remount")
            if mode:
                seen = opcodes(log.read_bytes())
                require(seen["OPENDIR"] == 1 and not seen["RELEASEDIR"], f"directory probes {seen}")
            with observe(point / "append") as check:
                check(recovered)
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
    parser.add_argument("--unlink-cost", action="store_true", help="time unlink and FORGET over dispatch pipes")
    parser.add_argument("--inside", action="store_true", help=argparse.SUPPRESS)
    format_option(parser)
    args = parser.parse_args()
    binary = args.bin_dir.resolve()
    if args.unlink_cost:
        unlink_cost(binary)
        sys.exit(0)
    if not args.dispatch:
        if not Path("/dev/fuse").is_char_device():
            sys.exit("mounted test requires /dev/fuse")
        if not args.inside:
            os.execvp("unshare", ["unshare", "--map-root-user", "--mount", "--propagation", "private",
                                  sys.executable, __file__, "--inside", *(["--logged"] if args.logged else []), "--format", str(args.format), "--bin-dir", str(binary)])
    for workers in (1, 4):
        for zero_open in ([False] if args.dispatch else [False, True]):
            with tempfile.TemporaryDirectory(prefix="shorafs-kernel-") as tmp:
                root = Path(tmp)
                members = format_volume(binary, root, args.format, args.logged)
                logs = bind_log(binary / "shora", members, args.format, args.logged)
                if args.dispatch:
                    dispatch_test(binary / "shorafs_dispatch", members, root, workers, args.format, logs)
                else:
                    mounted_test(binary / "shorafs", members, root, workers, zero_open, args.format, logs)
