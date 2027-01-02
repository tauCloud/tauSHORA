#!/usr/bin/env python3
"""Combined direct packets, lookahead and restart on a disposable logged volume."""
import argparse
import errno
import mmap
import os
from pathlib import Path
from runpy import run_path
import select
import socket
from struct import pack, unpack_from
import tempfile
from unittest.mock import patch

from shorafs import require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
PAGE = 4096
FLAGS = os.O_RDWR | os.O_DIRECT
OPTIONS = ("--kernel-cache", "--no-open", "--workers", "32", "--parallel-reads")


def page(i):
    return pack("Q", i + 1) * (PAGE // 8)


def lookup(send):
    return unpack_from("Q", send(1, 1, b"file\0"))[0], 0


def replies(send, expected):
    while expected:
        buf = send.receive()
        size, code, seq = unpack_from("IiQ", buf)
        require(not code and size == len(buf) and expected.pop(seq) == buf[16:], (seq, code, size))


def check(binary, limit):
    with driver["volume"](binary, legs=1, size=32 << 20, large=True) as (mount, member, detach):
        with mount("--drain-log") as send:
            driver["write"](send, driver["create"](send), 0, bytes(32 * PAGE))
        parent, child = socket.socketpair()
        parent.settimeout(20)
        link = member.with_name("cut")
        hold = member.with_name("receiving")
        opts = (*OPTIONS, "--log-receivers", str(limit)) if limit else OPTIONS
        limit = limit or 1
        env = {"SHORAFS_TEST_BATCH": str(hold)}
        with parent, child, driver["trace_leg"](member) as trace, patch.dict(os.environ, env), mount(
                *opts, crash=True, packets=True, trace=trace, barrier=(link, child)) as send:
            file = lookup(send)
            ino, fh = file

            def write(i, value):
                return driver["write"](send, file, i*PAGE, page(value), flags=FLAGS, wait=False)

            def read(i):
                return send(15, ino, pack("QQIIQII", fh, i*PAGE, PAGE, 0, 0, FLAGS, 0), wait=False)

            def sync():
                return send(20, ino, pack("QII", fh, 1, 0), wait=False)

            done = pack("II", PAGE, 0)
            # No peers on single outstanding operations, even across samples.
            for i in range(32):
                replies(send, {write(i, i): done})
                replies(send, {read(i): page(i)})
            clock = driver["daemon_clock"](send.pid)
            start = clock()
            require(not select.select([send.pipes[0]], [], [], .2)[0], "extra reply")
            idle = (clock() - start) / 2e6

            # Fill the socket before dispatch and again while the next
            # WRITE owns the receive turn. No timing assumption on the
            # preceding FSYNC or the number of writes in its group.
            hold.touch()
            first = write(0, 32)
            require(parent.recv(1) == b"B", "first callback gate")
            writes = {first: 0}
            writes.update({write(i, 32+i): i for i in range(1, 16)})
            os.write(parent.fileno(), b"R")
            require(parent.recv(1) == b"B", "queued callback gate")
            replies(send, {first: done})
            del writes[first]
            require(not select.select([send.pipes[0]], [], [], .1)[0], "reply ahead of the holder")
            hold.unlink()
            os.write(parent.fileno(), b"R")

            writes.update({write(i, 32+i): i for i in range(16, 32)})
            cuts = {sync() for _ in range(5)}

            # Each reply authorizes a dependent read while unrelated
            # writes and the remaining replies are still in flight.
            reads = {}
            while writes or reads or cuts:
                buf = send.receive()
                size, code, seq = unpack_from("IiQ", buf)
                require(size == len(buf) and not code, (seq, size, code))
                if seq in cuts:
                    cuts.remove(seq)
                    require(size == 16, "wrong sync reply")
                elif seq in writes:
                    i = writes.pop(seq)
                    require(buf[16:] == done, "wrong write reply")
                    reads[read(i)] = page(32+i)
                else:
                    require(reads.pop(seq) == buf[16:], "read after acknowledged write")

            # Overwrite a single slot in acknowledged order. Follow a
            # full window of barriers with an ordered large WRITE.
            for i in range(64, 80):
                replies(send, {write(0, i): done})
                replies(send, {read(0): page(i)})
            pending = {sync(): b"" for _ in range(35)}
            seq = driver["write"](send, file, PAGE, page(80)*2, flags=FLAGS, wait=False)
            pending[seq] = pack("II", 2*PAGE, 0)
            replies(send, pending)
            replies(send, {read(1): page(80), read(2): page(80)})
            # Make a final edit after the preceding cuts. Crash immediately
            # after the only barrier that can cover its acknowledgement.
            replies(send, {write(3, 81): done})
            replies(send, {sync(): b""})

        events = driver["wait_events"](trace)
        tids = {tid for _, tid, seq, tag in events if 0 < seq < first and tag == "guard"}
        require(len(tids) == 1, "shallow traffic handed off")
        combined = [seq for _, _, seq, tag in events if tag == "combined"]
        require(bool(combined) == (limit == 2), ("unexpected combining", combined))
        with mount(*opts, "--drain-log", packets=True) as send:
            file = lookup(send)
            expected = page(79) + page(80)*2 + page(81) + b"".join(map(page, range(36, 64)))
            driver["compare"](send, file, expected)
            # Interrupt the next READ before dispatch. FORGET has no reply.
            prev = send(3, file[0], bytes(16), wait=False)
            require(unpack_from("IiQ", send.receive())[1:] == (0, prev), "getattr")
            send(36, 0, pack("Q", prev + 2), wait=False)
            send(15, file[0], pack("QQIIQII", file[1], 0, PAGE, 0, 0, FLAGS, 0), error=errno.EINTR)
            send(2, file[0], pack("Q", 1))
            send(38, 0)
            require(select.select([send.pipes[0]], [], [], 60)[0] and not os.read(send.pipes[0].fileno(), 16),
                    "DESTROY did not exit with the request socket open")
        detach()
        print("PASS receivers", limit, "combined", len(combined), "idle core %", round(idle, 2),
              "read ordering, barriers, replay, interrupt, FORGET and DESTROY", flush=True)


def mounted(binary, limit):
    from concurrent.futures import ThreadPoolExecutor

    with driver["volume"](binary, legs=1, size=64 << 20, large=True) as (mount, member, detach):
        with mount("--drain-log") as send:
            driver["write"](send, driver["create"](send), 0, bytes(128 * PAGE))
        path = member.parent / "mnt" / "file"

        def client(job):
            fd = os.open(path, FLAGS)
            try:
                with mmap.mmap(-1, PAGE) as buf:
                    for n in range(128):
                        pos = (n % 16 + job * 16) * PAGE
                        value = page(job * 128 + n)
                        buf[:] = value
                        require(os.pwrite(fd, buf, pos) == PAGE, "short write")
                        buf[:] = bytes(PAGE)
                        require(os.preadv(fd, [buf], pos) == PAGE and buf[:] == value, "stale direct read")
                    os.fdatasync(fd)
            finally:
                os.close(fd)

        opts = (*OPTIONS, "--log-receivers", str(limit)) if limit else OPTIONS
        with tempfile.TemporaryFile() as stats, mount(*opts, kernel=True, stats=stats) as daemon:
            with ThreadPoolExecutor(max_workers=8) as pool:
                list(pool.map(client, range(8)))
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "daemon did not stop")
        with mount("--drain-log") as send:
            expected = b"".join(page(job * 128 + i) for job in range(8) for i in range(112, 128))
            driver["compare"](send, driver["opened"](send), expected)
        detach()
        print("PASS mounted direct writes, dependent reads, fdatasync, restart and detach", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--receivers", type=int, choices=(1, 2))
    parser.add_argument("--mounted", action="store_true")
    args = parser.parse_args()
    (mounted if args.mounted else check)(args.binary.resolve(), args.receivers)
