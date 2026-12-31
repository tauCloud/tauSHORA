#!/usr/bin/env python3
"""Hold the first member checkpoint while editing and listing a logged directory."""
import argparse
import os
from pathlib import Path
from runpy import run_path
import socket
from struct import pack, unpack_from
from unittest.mock import patch

from shorafs import require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
names = [f"f{i:04}" for i in range(1024)]
page = bytes([47]) * 4096


def entries(send):
    handle = unpack_from("Q", send(27, 1, pack("II", os.O_DIRECTORY, 0)))[0]
    pos = 0
    try:
        while buf := send(28, 1, pack("QQIIQII", handle, pos, 1200, 0, 0, 0, 0)):
            while buf:
                _, pos, length, _ = unpack_from("QQII", buf)
                name = buf[24:24 + length].decode()
                if name not in (".", ".."):
                    yield name
                buf = buf[(24 + length + 7) & ~7:]
    finally:
        send(29, 1, pack("QIIQ", handle, os.O_DIRECTORY, 0, 0))


def packets(send, wait):
    trigger = driver["create"](send, b"trigger")
    for i in range(64):
        driver["write"](send, trigger, i * 4096, page)
    wait()
    for name in names:
        file = driver["create"](send, name.encode())
        driver["write"](send, file, 0, page)
        send(18, file[0], pack("QIIQ", file[1], os.O_RDWR, 0, 0))
        send(2, file[0], pack("Q", 1))
    listing = entries(send)
    first = next(listing)
    send(12, 1, pack("Q", 1) + b"f1023\0last\0")
    send(10, 1, b"f1022\0")
    file = driver["create"](send, b"added")
    driver["sync"](send, file)
    require([first, *listing] == names + ["trigger"], "changed open view")
    driver["compare"](send, driver["opened"](send, b"last"), page)
    require(driver["log_stats"](send, trigger)[0] >= 1023 * 4096, "missing pending pages")


def mounted(point, wait):
    with (point / "trigger").open("xb", buffering=0) as file:
        for _ in range(64):
            file.write(page)
    wait()
    for name in names:
        (point / name).write_bytes(page)
    with os.scandir(point) as listing:
        first = next(listing).name
        (point / "f1023").rename(point / "last")
        (point / "f1022").unlink()
        with (point / "added").open("xb") as file:
            os.fsync(file.fileno())
        require([first] + [item.name for item in listing] == names + ["trigger"], "changed open view")
    require((point / "last").stat().st_size == len(page) and (point / "last").read_bytes() == page, "bad rename")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--mounted", action="store_true")
    args = parser.parse_args()
    with driver["volume"](args.bindir.resolve(), 1, 128 << 20, large=True) as (mount, member, detach):
        link = member.with_name("barrier")
        parent, child = socket.socketpair()
        parent.settimeout(30)
        env = dict(SHORAFS_TEST_BARRIER=str(link), SHORAFS_TEST_SOCKET=str(child.fileno()))
        if args.mounted:
            env["SHORAFS_TEST_MOUNT"] = "1"

        def wait():
            require(parent.recv(1) == b"B", "missing checkpoint")

        with parent, child, patch.dict(os.environ, env), mount(
                "--workers", "32", "--parallel-reads", kernel=args.mounted,
                instrumented=True, pass_fds=(child.fileno(),)) as send:
            link.symlink_to(member)
            try:
                if args.mounted:
                    mounted(member.with_name("mnt"), wait)
                else:
                    packets(send, wait)
            finally:
                link.unlink()
                os.write(parent.fileno(), b"R")
        for option in ("--drain-log", "--read-only"):
            with mount(option) as send:
                require(list(entries(send)) == ["added"] + names[:-2] + ["last", "trigger"], "wrong live names")
                driver["compare"](send, driver["opened"](send, b"last"), page)
        detach()
    print("PASS logged directory cookies, pending files, replay and detach")


if __name__ == "__main__":
    main()
