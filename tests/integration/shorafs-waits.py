#!/usr/bin/env python3
"""Hold individual waits in the logged FUSE loop, with real packets on pipes."""
import argparse
import os
from pathlib import Path
from runpy import run_path
import select
import socket
from struct import pack, unpack_from
from unittest.mock import patch

from shorafs import require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
PAGE = 4096
FLAGS = os.O_RDWR | os.O_DIRECT
IMAGE = b"a" * PAGE


def reply(send, pending):
    require(select.select([send.pipes[0]], [], [], 3)[0], ("stalled dispatch", pending))
    buf = send.receive()
    size, code, seq = unpack_from("IiQ", buf)
    require(not code and seq in pending, ("unexpected reply", size, code, seq, pending))
    pending.remove(seq)
    return buf[16:]


def read_request(file):
    return pack("QQIIQII", file[1], 0, PAGE, 0, 0, FLAGS, 0)


def observe(send, file):
    ino = file[0]
    first = send(15, ino, read_request(file), wait=False)
    require(reply(send, {first}) == IMAGE, "stale inline image")
    attr = reply(send, {send(3, ino, bytes(16), wait=False)})
    require(unpack_from("Q", attr, 24)[0] == PAGE, "stale size")
    stat = reply(send, {send(17, 1, wait=False)})
    require(unpack_from("Q", stat)[0], "empty filesystem")
    entry = reply(send, {send(1, 1, b"cached\0", wait=False)})
    require(unpack_from("Q", entry)[0] == ino, "wrong lookup")
    return first


def burst(send, files, cached):
    # One atomic pipe write. The receiver must see the lookahead even
    # when it runs immediately after the first FSYNC becomes readable.
    def packet(seq, op, ino, data):
        return pack("IIQQIIII", 40 + len(data), op, seq, ino, os.getuid(), os.getgid(), os.getpid(), 0) + data

    syncs = {80000 + n: file for n, file in enumerate(files)}
    payload = b"".join(packet(seq, 20, ino, pack("QII", fh, 1, 0)) for seq, (ino, fh) in syncs.items())
    payload += packet(80002, 15, cached[0], read_request(cached))
    require(os.write(send.pipes[1].fileno(), payload) == len(payload), "short burst")
    require(reply(send, {80002}) == IMAGE, "burst read lost")
    # A buffer kept in receive order must also follow the turn when
    # the preceding callback sleeps. Check the seek on another worker.
    payload = packet(80003, 20, cached[0], pack("QII", cached[1], 1, 0))
    payload += packet(80004, 46, cached[0], pack("QQII", cached[1], 0, os.SEEK_DATA, 0))
    require(os.write(send.pipes[1].fileno(), payload) == len(payload), "short ordered burst")
    require(reply(send, {80004}) == bytes(8), "lost successor")
    return set(syncs) | {80003}


def check(binary, case):
    with driver["volume"](binary, legs=1, large=True) as (mount, member, _):
        with mount("--drain-log") as send:
            for name in (b"cached", b"stream", b"small"):
                driver["create"](send, name)
        link, gate = member.with_name("barrier"), member.with_name("park")
        env = {"SHORAFS_TEST_" + case.upper(): str(gate)} if case != "native" else {}
        env["SHORAFS_TRACE_TRANSFERS"] = "1"
        parent, child = socket.socketpair()
        parent.settimeout(5)
        with (parent, child, patch.dict(os.environ, env), driver["trace_leg"](member) as trace,
              mount("--workers", "8", "--kernel-cache", barrier=(link, child), crash=True, trace=trace) as send):
            cached, stream, small = [driver["opened"](send, name, FLAGS) for name in (b"cached", b"stream", b"small")]
            write = driver["write"]
            write(send, cached, 0, IMAGE, flags=FLAGS)
            require(driver["read"](send, cached, 0, PAGE) == IMAGE, "warm image")
            driver["sync"](send, cached)
            if case == "submit":
                gate.touch()
                large = write(send, stream, 0, bytes(32 * PAGE), flags=FLAGS, wait=False)
                require(parent.recv(1) == b"B", "missing submission")
                writer = write(send, small, 0, IMAGE, flags=FLAGS, wait=False)
                pending = {large, writer}
            elif case == "pace":
                link.symlink_to(member)
                for i in range(64):
                    write(send, small, i * PAGE, IMAGE, flags=FLAGS)
                require(parent.recv(1) == b"B", "installer did not enter member barrier")
                link.unlink()
                gate.touch()
                for i in range(64, 1024):
                    writer = write(send, small, i * PAGE, IMAGE, flags=FLAGS, wait=False)
                    if parent in select.select([parent, send.pipes[0]], [], [], 3)[0]:
                        require(parent.recv(1) == b"B", "missing pacing wait")
                        break
                    reply(send, {writer})
                else:
                    raise AssertionError("never reached pacing")
                pending = {writer}
            else:
                direct = write(send, stream, 0, bytes(32 * PAGE), flags=FLAGS, wait=False)
                reply(send, {direct})
                link.symlink_to(member)
                for i in range(64):
                    write(send, small, i * PAGE, IMAGE, flags=FLAGS)
                require(parent.recv(1) == b"B", "missing native barrier")
                link.unlink()
                pending = burst(send, [stream, cached], cached)

            first = observe(send, cached)
            require(not send.reply_ready(), "premature completion")
            gate.unlink(missing_ok=True)
            os.write(parent.fileno(), b"RR")
            while pending:
                result = reply(send, pending)
                if case == "native":
                    require(not result, "bad fsync reply")
                else:
                    require(unpack_from("I", result)[0] in (PAGE, 32 * PAGE), "short write")
        events = driver["wait_events"](trace)
        threads = {seq: tid for _, tid, seq, event in events if event == "guard"}
        if case == "submit":
            resumed = next(t for t, _, seq, op in events if seq == large and op == "resume")
            require(next(t for t, _, seq, op in events if seq == writer and op == "locked") >= resumed,
                    "small WRITE did not wait for submission")
        else:
            # During placement an independent group can stage sealed
            # ranges. During the native fence no reference may escape.
            leg = member.with_name("write-log-0").stat().st_ino
            if case == "pace":
                start = next(t for t, _, seq, op in events if not seq and op == "delay")
            else:
                start = next(t for t, _, seq, op in events if seq == direct and op == "guard")
            stop = next(t for t, _, seq, op in events if op == ("pace" if case == "pace" else "resume"))
            writes = [int(row[5]) for line in trace.splitlines() if line.startswith(b"transfer ")
                      and (row := line.split())[3] == b"W" and int(row[2]) == leg and start < int(row[1]) < stop]
            require((case == "pace" and max(writes, default=0) >= 120 * 1024) or
                    (case == "native" and not writes), (case, writes))
        if case == "native":
            require(len({threads[80000], threads[80001], threads[80003], threads[first]}) == 4,
                    "saved barrier stayed behind first")
            require(threads[80003] != threads[80004], "ordered packet stayed on waiting worker")
        else:
            require(threads[writer] != threads[first], "observations ran on blocked writer")
        print("PASS", case, "while servicing cached READ, GETATTR, STATFS and LOOKUP", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--case", choices=["pace", "submit", "native"])
    args = parser.parse_args()
    for name in [args.case] if args.case else ("submit", "pace", "native"):
        check(args.binary.resolve(), name)
