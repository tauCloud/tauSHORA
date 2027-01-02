#!/usr/bin/env python3
"""Hold native reads behind real FUSE packets on disposable logged members."""
import argparse
from contextlib import ExitStack
from importlib import import_module
import json
import os
from pathlib import Path
from random import Random
import select
import socket
from struct import pack, unpack_from
import subprocess
import tempfile
from unittest.mock import patch

from shorafs import bind_log, require

scan = import_module("shorafs-fragmented")
PAGE, MIB, packet = scan.PAGE, scan.MIB, scan.packet


def fixture(binary, root, layout):
    members = [root / f"member-{i}" for i in range(4)]

    def call(*args):
        subprocess.run(list(map(str, args)), stdout=subprocess.DEVNULL, check=True, timeout=120)

    for path in members:
        call(binary / "shora", "native-member-create", path, 64, 12, 128, PAGE)
    call(binary / "shora", "native-array-create", layout, "test", 8, "--format", 9,
         "--stripe-unit-kib", 64, *members)
    call(binary / "shora", "native-volume-create", "files", 8, *members)
    call(binary / "shorafs", "mkfs", "files", "--format", 3, "--metadata-pages", 8192, *members)
    logs = bind_log(binary / "shora", members, 3, True, size=128 * MIB, legs=1)
    data = bytearray(48 * MIB)
    for at in range(0, len(data), PAGE):
        data[at:at+PAGE] = pack("Q", at) * (PAGE // 8)
    # Keep the inode dense. Separate the training reads physically so
    # native read-ahead cannot reach the demand before the gate.
    positions = list(range(0, len(data), MIB))
    Random(27).shuffle(positions)
    writes = ((i, data[i:i+MIB]) for i in positions)
    files = [("base", writes), ("hot", [(0, b"H"*PAGE)]), ("forget1", []), ("forget2", [])]
    scan.reads.seed_files(binary, members, None, True, files, [*logs, "--drain-log"])
    if layout == "raid10":
        order = [i for i in Random(620).sample(range(0, len(data), PAGE), 2048) if not 32*MIB <= i < 35*MIB]
        for at in order:
            data[at:at+PAGE] = pack("Q", at + 1) * (PAGE // 8)
        scan.rewrite(binary, members, None, logs, data, order, True)
    return members, logs, data


def trial(binary, fixture, receivers, case, at, length=MIB, warm=(), depth=1, baseline=False):
    members, logs, data = fixture
    root = members[0].parent
    gate = root / "demand"
    parent, child = socket.socketpair()
    parent.settimeout(30)
    trace = bytearray()
    options = [*logs, *scan.FLAGS, "--log-receivers", str(receivers), "--drain-log"]
    env = dict(SHORAFS_TEST_MEMBERS=str(root), SHORAFS_TEST_DEMAND=str(gate))
    if case == "metadata":
        env["SHORAFS_TEST_INDEX"] = "1"
        options.extend(["--index-cache-pages", "1"])
    if case == "low-memory":
        env["SHORAFS_TEST_LOW_MEMORY"] = "1"
    if case == "failed-window":
        env["SHORAFS_TEST_SHORT_PLAN"] = "1"
    with (parent, child, patch.dict(os.environ, env),
          scan.protocol.dispatch(binary / "shorafs_dispatch", members, *options, packets=True, trace=trace,
                                 barrier=(root / "unused", child)) as send):
        ino = scan.lookup(send)
        hot = unpack_from("Q", send(1, 1, b"hot\0"))[0]
        for _ in range(2):  # Second-touch file cache admission.
            require(send(15, hot, packet(0, PAGE)) == b"H"*PAGE, "warmup")
        for pos in warm:
            require(send(15, ino, packet(pos, MIB)) == data[pos:pos+MIB], "stream warmup")
        if case == "saturated":
            name = f"forget{receivers}\0".encode()
            orphan = unpack_from("Q", send(1, 1, name))[0]
            send(10, 1, name)
            send(3, orphan, bytes(16))
        gate.touch()
        partial = case == "partial"
        old = bytes(data[at:at+length])
        if partial:
            pending = {send(16, ino, packet(at+7, 3) + b"new", wait=False)}
        else:
            pending = {send(15, ino, packet(at, length), wait=False) for _ in range(depth)}
        require(parent.recv(1) == b"B", f"no member read in {case}")
        target = at + (PAGE if not partial else 0)
        value = bytes([receivers + at // MIB + 71]) * PAGE
        write = send(16, ino, packet(target, PAGE) + value, wait=False)
        sync = send(20, ino, pack("QII", 0, 0, 0), wait=False)
        if case == "saturated":
            send(2, orphan, pack("Q", 1))
        cached = send(15, hot, packet(0, PAGE), wait=False)
        need = {write: pack("II", PAGE, 0), sync: b"", cached: b"H"*PAGE}
        while need and select.select([send.pipes[0]], [], [], 0.4 if baseline else 5)[0]:
            reply = send.receive()
            _, code, seq = unpack_from("IiQ", reply)
            require(not code and seq in need and reply[16:] == need.pop(seq),
                    ("unexpected gated reply", seq, code, len(reply)))
        blocked = bool(need)
        if baseline:
            require(len(need) == 3, "expected all three replies to stall")
        elif not blocked:
            require(send(15, ino, packet(target, PAGE)) == value, "post-write read")
            if case == "saturated":
                scan.protocol.reclaimed(send, orphan)
        gate.unlink()
        os.write(parent.fileno(), b"R")
        data[target:target+PAGE] = value
        while pending or need:
            reply = send.receive()
            _, code, seq = unpack_from("IiQ", reply)
            require(not code, (seq, code))
            if seq in need:
                require(reply[16:] == need.pop(seq), "bad delayed reply")
            else:
                pending.remove(seq)
                if partial:
                    require(reply[16:] == pack("II", 3, 0), "partial result")
                else:
                    require(reply[16:] in (old, data[at:at+length]), "torn reply")
        if partial and not blocked:
            data[at+7:at+10] = b"new"
            require(send(15, ino, packet(at, PAGE)) == data[at:at+PAGE], "stale read-modify-write")
    stats = json.loads(trace.splitlines()[-1])
    if not baseline:
        op = "write" if partial else "read"
        require(stats.get(f"request_{op}_fetch_ns"), "no unlocked demand recorded")
    if case in ("low-memory", "failed-window"):
        key = "fragment_budget" if case == "low-memory" else "fragment_addresses"
        require(stats.get(key), f"did not force {key}")
    print(receivers, case, "BLOCKED" if blocked else "PASS", flush=True)
    require(blocked == baseline, f"{case} unexpected progress with {receivers} receivers")


def benchmark(binary, before, runs):
    """Use the same packet client on two independent mounted images."""
    installed = import_module("shorafs-installed")
    pages, count = 2048, 16384
    client = binary / "shorafs_stress"
    print("trial build source depth iops p50_us p99_us daemon_us", flush=True)
    with ExitStack() as disks:
        mounts = []
        for build, path in (("before", before), ("after", binary)):
            volume = installed.driver["volume"](path, legs=1, size=256*MIB, large=True, dirty=True)
            mount, _, _ = disks.enter_context(volume)
            installed.seed(mount, pages)
            mounts.append((build, mount))
        for source, cache in (("ram", 16*MIB), ("log", PAGE)):
            traces, clients = [], []
            with ExitStack() as sessions:
                for build, mount in mounts:
                    trace = bytearray()
                    traces.append(trace)
                    send = sessions.enter_context(mount(*scan.FLAGS, "--drain-log", "--cache-bytes", str(cache),
                                                       trace=trace, timeout=180))
                    file = installed.lookup(send)

                    def stress(depth, mode, length, send=send, ino=file[0]):
                        args = (ino, depth, 1, length, 0, mode, pages)
                        return subprocess.run([client, *map(str, args)], stdin=send.pipes[0], stdout=send.pipes[1],
                                              stderr=subprocess.PIPE, text=True, timeout=90, check=True).stderr.strip()

                    stress(1, 0, pages)
                    installed.wait_installed(send, file)
                    clients.append((build, stress, installed.driver["daemon_clock"](send.pid)))
                for depth in (1, 32):
                    for trial in range(runs):
                        for build, stress, cpu in clients[::(-1 if trial % 2 else 1)]:
                            start = cpu()
                            row = stress(depth, 2, count)
                            cost = (cpu() - start) / count / 1000
                            print(trial+1, build, source, depth, row, round(cost, 3), flush=True)
            for trace in traces:
                stats = json.loads(trace.splitlines()[-1])
                hits = stats["log_installed_hits"], stats["log_installed_log_hits"]
                total = runs*count*2
                require(hits == ((total, 0) if source == "ram" else (0, total)), ("unexpected source", hits))
                require(not stats["stripe_member_reads"], "hot read reached a member")


def main(args):
    if args.bench:
        benchmark(args.bin, args.bench, args.runs)
        return
    for layout in ("raid10", "raid0", "raid5", "raid6"):
        with tempfile.TemporaryDirectory(prefix="demand-") as work:
            files = fixture(args.bin, Path(work), layout)
            for receivers in (1, 2):
                def run(case, at, *params, **kw):
                    trial(args.bin, files, receivers, case, at*MIB, *params, baseline=args.baseline, **kw)
                if layout != "raid10":
                    run(layout, 0)
                    continue
                run("first", 0)
                run("before-window", 35, MIB, (33*MIB, 34*MIB))
                run("random-128K", 11, MIB//8, (34*MIB,))
                run("random-1M", 27, MIB, (32*MIB,))
                run("third-stream", 1, MIB, (20*MIB, 40*MIB))
                for case in ("low-memory", "failed-window"):
                    run(case, 35, MIB, (32*MIB, 33*MIB, 34*MIB))
                run("metadata", 6)
                run("saturated", 8, depth=32)
                run("partial", 14 + receivers, PAGE)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("--baseline", action="store_true", help="expect the original stall")
    parser.add_argument("--bench", type=Path, metavar="BEFORE", help="compare hot reads to this build")
    parser.add_argument("--runs", type=int, default=7)
    main(parser.parse_args())
