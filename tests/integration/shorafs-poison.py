#!/usr/bin/env python3
"""Fail member writes and barriers under libfuse, using only fresh regular files."""
import argparse
from collections import Counter
import errno
import json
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

from shorafs import require

PAGE = 4096
CHUNK = b"s" * (128 << 10)
LIMIT = (1 << 63) - 1
TIMEOUT = 10


def setup(binary, root, cached):
    def run(*args):
        subprocess.run(args, check=True, stdout=subprocess.DEVNULL, timeout=60)

    cli = binary / "shora"
    members = [root / f"member-{i}" for i in range(4)]
    for member in members:
        run(cli, "native-member-create", member, "8", "10", "32", "4096")
    # Exceed the single-ticket checksum budget in one append window.
    run(cli, "native-array-create", "raid10", "test", "7", "--format", "9", "--stripe-unit-kib", "32", *members)
    run(cli, "native-volume-create", "files", "5", *members)
    run(binary / "shorafs", "mkfs", "files", "--format", "3", *members)
    run(cli, "cache-file-create", root / "tier", "128")
    # Explicitly select the Linux pipeline CLOSE policy on file members.
    return ["--workers", "4", "--index-cache-pages", "65536", "--split-cache-bytes", "67108864",
            "--pipeline-writes", "--defer-band-close", "--pace-resets", "--append-window-mib", "8",
            "--align-append-window", "--fair-requests", "--tier", root / "tier", "--tier-direct",
            "--tier-random", "--stage", root / "stage", "536870912",
            "--stripe-stage", root / "stripe", "536870912", *(["--kernel-cache"] if cached else []), *members]


class Packets:
    def __init__(self, daemon):
        self.daemon = daemon
        os.set_blocking(daemon.stdin.fileno(), False)
        self.seq = 0
        self.pending = {}
        self.notices = 0

    def send(self, opcode, ino, payload=b""):
        self.seq += 1
        packet = pack("IIQQIIII", 40 + len(payload), opcode, self.seq, ino,
                      os.getuid(), os.getgid(), os.getpid(), 0) + payload
        deadline = time.monotonic() + TIMEOUT
        remaining = memoryview(packet)
        while remaining:
            require(select.select([], [self.daemon.stdin], [], max(0, deadline - time.monotonic()))[1],
                    f"FUSE workers stopped receiving at {self.seq}")
            remaining = remaining[os.write(self.daemon.stdin.fileno(), remaining):]
        if opcode not in (2, 42):  # FORGET and BATCH_FORGET have no wire reply
            self.pending[self.seq] = opcode

    def receive(self):
        deadline = time.monotonic() + TIMEOUT

        def read(length):
            buf = bytearray()
            while len(buf) < length:
                require(select.select([self.daemon.stdout], [], [], max(0, deadline - time.monotonic()))[0],
                        f"pending FUSE replies {self.pending}")
                data = os.read(self.daemon.stdout.fileno(), length - len(buf))
                require(data, f"EOF with pending requests {self.pending}")
                buf.extend(data)
            return buf

        replies = {}
        while self.pending:
            size, code, seq = unpack_from("IiQ", read(16))
            payload = read(size - 16)
            if not seq:
                require(code == 2 and len(payload) == 24, "unexpected notification")
                self.notices += 1
                continue
            require(seq in self.pending, f"duplicate or unknown reply {seq}")
            op = self.pending.pop(seq)
            replies[seq] = (op, -code, payload)
        return replies

    def call(self, op, ino, data=b"", expected=0):
        self.send(op, ino, data)
        _, error, payload = self.receive()[self.seq]
        if error == errno.EIO and not expected:
            raise OSError(error, "member failure")
        require(error == expected, f"opcode {op} got {error}, expected {expected}")
        return payload


def packets(daemon, fail, cached, eof):
    wire = Packets(daemon)
    wire.call(26, 0, pack("IIII48x", 7, 38, 1 << 17, 1 << 5))
    create = pack("IIII", os.O_RDWR, stat.S_IFREG | 0o600, 0, 0)
    entry = wire.call(35, 1, create + b"data\0")
    ino = unpack_from("Q", entry)[0]
    fh = unpack_from("Q", entry, 128)[0]

    def write(at, data, mapped=False):
        return pack("QQIIQII", fh, at, len(data), int(mapped), 0, os.O_RDWR, 0) + data

    sync = pack("QII", fh, 0, 0)
    read = pack("QQIIQII", fh, 0, PAGE, 0, 0, 0, 0)
    wire.call(16, ino, write(LIMIT, b"x"), errno.EFBIG)
    wire.call(43, ino, pack("QQQII", fh, LIMIT, PAGE, 16, 0), errno.EFBIG)
    try:
        for i in range(64):
            result = wire.call(16, ino, write(i * len(CHUNK), CHUNK))
            require(unpack_from("I", result)[0] == len(CHUNK), "short pipeline write")
        wire.call(47, ino, pack("7Q", fh, 0, ino, fh, LIMIT, PAGE, 0), errno.EFBIG)
        wire.call(20, ino, sync)
        for page in (101, 3, 45, 105, 39, 7, 21, 65):
            wire.send(16, ino, write(page * PAGE, b"r" * PAGE, cached))
        for op, error, result in wire.receive().values():
            require(op == 16 and not error and unpack_from("I", result)[0] == PAGE, "staged overwrite")
        if cached:
            require(wire.notices == 8, "deferred write replies must follow attribute notifications")
        wire.call(15, ino, read)
        wire.call(16, ino, write(64 * len(CHUNK), b"t" * PAGE))
        wire.call(30, 1, bytes(16))  # FSYNCDIR drains both stages
        wire.call(15, ino, read)
        wire.call(20, ino, sync)  # persist the access time too
        require(not fail, f"fault {fail} was not reported")
    except OSError as exc:
        require(fail and exc.errno == errno.EIO, exc)
    # Outstanding callbacks can enter in any order on the four workers.
    if fail:
        for op, data in [(3, bytes(16)), (15, read), (20, sync), (17, b"")]:
            wire.send(op, ino, data)
        wire.send(16, ino, write(0, b"w" * PAGE, cached))
        wire.send(30, 1, bytes(16))
    wire.send(18, ino, pack("QIIQ", fh, os.O_RDWR, 0, 0))
    wire.send(2, ino, pack("Q", 1))

    def settle():
        for op, error, _ in wire.receive().values():
            expected = errno.EIO if fail and op != 38 else 0
            require(error == expected, f"shutdown opcode {op} returned {error}, expected {expected}")

    # Linux closes the connection or sends DESTROY after its last caller
    # has returned. On EOF libfuse drops a packet that a worker has read
    # but not started.
    settle()
    if eof:
        daemon.stdin.close()
    else:
        # DESTROY must terminate the loop even if other receivers still
        # have an open connection. Do not give them EOF or send a signal.
        wire.send(38, 0)
    settle()
    result = daemon.wait(timeout=TIMEOUT)
    require(not daemon.stdout.read(), "extra FUSE replies after shutdown")
    return result, wire.seq - 1


def client(point, fail):
    try:
        with (point / "data").open("w+b", buffering=0) as f:
            for _ in range(64):
                require(f.write(CHUNK) == len(CHUNK), "short append")
            os.fsync(f.fileno())
            for page in (101, 3, 45, 105, 39, 7, 21, 65):
                require(os.pwrite(f.fileno(), b"r" * PAGE, page * PAGE) == PAGE, "short overwrite")
            os.pread(f.fileno(), PAGE, 0)
            f.write(b"t" * PAGE)
            os.fsync(f.fileno())
            os.pread(f.fileno(), PAGE, 0)
            os.fsync(f.fileno())
        require(not fail, "injected failure not reported")
    except OSError as exc:
        require(fail and exc.errno == errno.EIO, exc)


def mounted(daemon, point, fail):
    deadline = time.monotonic() + TIMEOUT
    while not os.path.ismount(point):
        require(daemon.poll() is None and time.monotonic() < deadline, "mount failed")
        time.sleep(.02)
    try:
        subprocess.run([sys.executable, __file__, "--client", point, "--event", str(fail)],
                       check=True, timeout=30)
    finally:
        command = ["fusermount3", "-u"] if os.geteuid() else ["umount"]
        subprocess.run([*command, point], check=True, timeout=TIMEOUT)
    return daemon.wait(timeout=TIMEOUT), 0


def trial(binary, fail, *, mount=False, cached=False, eof=False):
    with tempfile.TemporaryDirectory() as tmp, tempfile.TemporaryFile() as log:
        root = Path(tmp)
        opts = setup(binary, root, cached)
        point = root / "mnt"
        point.mkdir()
        env = dict(os.environ, SHORAFS_TEST_MEMBERS=tmp, SHORAFS_TEST_FAIL=str(fail))
        if mount:
            env["SHORAFS_TEST_MOUNT"] = "1"
        daemon = subprocess.Popen([binary / "shorafs_dispatch", "mount", "files", point if mount else "-", *opts],
                                  env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log)
        try:
            status, replies = mounted(daemon, point, fail) if mount else packets(daemon, fail, cached, eof)
            require(status == int(bool(fail)), f"fault {fail}, exit {status}")
            log.seek(0)
            trace = log.read()
            if not fail:
                stats = json.loads(trace.splitlines()[-1])
                require(stats["pipelined"] and stats["append_batches"], "no pipelined append")
                require(stats["staged"] == stats["drained"] == 8 * PAGE, "overwrite stage not drained")
                require(stats["stripe_staged_bytes"] and stats["stripe_stage_writes"], "unused stripe stage")
            events = re.findall(rb"member event (\d+) (\w+)( failed)?", trace)
            require([int(i) for i, _, hit in events if hit] == ([fail] if fail else []), "fault not reached")
            return Counter(op.decode() for _, op, _ in events), replies
        except BaseException:
            if daemon.poll() is None:
                daemon.kill()
                daemon.wait()
            log.seek(0)
            sys.stderr.write(f"fault {fail}\n" + log.read().decode())
            raise
        finally:
            daemon.stdin.close()
            daemon.stdout.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path, nargs="?")
    parser.add_argument("--mounted", action="store_true")
    parser.add_argument("--client", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--event", type=int)
    args = parser.parse_args()
    if args.client:
        client(args.client, args.event)
        return
    binary = args.binary.resolve()
    if args.event is not None:
        print(trial(binary, args.event, mount=args.mounted))
        return
    events, replies = trial(binary, 0, mount=args.mounted)
    require(all(events[op] for op in ("write", "flush", "fua")), events)
    print("member operations", events, flush=True)
    total = sum(events.values())
    for event in range(1, total + 1):
        _, count = trial(binary, event, mount=args.mounted)
        replies += count
        print(f"passed member event {event}/{total}", flush=True)
    if not args.mounted:
        # Exercise EOF without DESTROY and the optional reply thread.
        for cached, eof in [(False, True), (True, False)]:
            _, count = trial(binary, total, cached=cached, eof=eof)
            replies += count
    print(f"PASS {total} injected sites, {replies} matched wire replies")


if __name__ == "__main__":
    main()
