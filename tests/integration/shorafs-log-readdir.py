#!/usr/bin/env python3
"""Writable logged directory cache, on the packet transport or a disposable mount."""
import argparse
from collections import Counter
import ctypes
import errno
import multiprocessing
import os
from pathlib import Path
import re
from runpy import run_path
from struct import pack, unpack_from
import time

from shorafs import require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
transport = driver["transport"]
opened = transport["opened"]
options = ("--workers", "32", "--kernel-cache", "--no-open")
KEEP, CACHE = 2, 8


def packets(send):
    def mkdir(parent, name, drop=()):
        data = pack("II", 0o700, 0) + name + b"\0"
        return unpack_from("Q", send(9, parent, data, invalidate_dirs=drop))[0]

    def start(ino, expected=KEEP | CACHE):
        fh, flags = unpack_from("QI", send(27, ino, pack("II", os.O_DIRECTORY, 0)))
        require(fh and flags == expected, ("directory flags", flags, expected))
        return ino, fh

    def close(handle):
        send(29, handle[0], pack("QIIQ", handle[1], os.O_DIRECTORY, 0, 0))

    def read(handle, offset=0, size=4096):
        data = send(28, handle[0], pack("QQIIQII", handle[1], offset, size, 0, 0, 0, 0))
        result = []
        while data:
            child, cookie, n = unpack_from("QQI", data)
            require(cookie == offset + len(result) + 1, "bad ordinal")
            result.append((data[24:24+n], child))
            data = data[(24 + n + 7) & ~7:]
        return result

    left = mkdir(1, b"left")
    right = mkdir(1, b"right")
    setup = start(left, KEEP)
    b = mkdir(left, b"b")
    c = mkdir(left, b"c")
    owner, peer = start(left), start(left, KEEP)
    require(read(owner, size=96)[-1] == (b"b", b), "short fill")
    a = mkdir(left, b"a", (left,))
    require(read(owner, 3) == [(b"c", c)], "lost old suffix")
    current = [(b"a", a), (b"b", b), (b"c", c)]
    for view in (peer, owner, setup):
        require(read(view)[2:] == current, "offset zero did not refresh the view")
    close(peer)
    close(start(left, KEEP))
    close(owner)

    # Even an abandoned partial cache can outlive its last handle.
    owner = start(left)
    require(read(owner, size=96)[-1] == (b"a", a), "bad handoff")
    close(owner)
    send(11, left, b"a\0")
    owner = start(left, CACHE)
    require(read(owner)[2:] == current[1:], "stale after handoff")
    # A cache hit at zero can be invisible to the daemon. Reclaim can
    # then send it a first request at a nonzero cookie after an edit.
    close(owner)
    owner = start(left)
    send(11, left, b"b\0", invalidate_dirs=(left,))
    require(read(owner, 3) == [(b"c", c)] and read(owner)[2:] == [(b"c", c)], "cache miss after edit")

    # Moving a directory changes its own dotdot even without child edits.
    send(12, 1, pack("Q", right) + b"left\0moved\0", invalidate_dirs=(left,))
    require(read(owner, 1)[0] == (b"..", 1), "changed parent in old view")
    require(read(owner)[1] == (b"..", right), "stale parent after move")
    send(11, left, b"c\0", invalidate_dirs=(left,))
    send(11, right, b"moved\0")
    require(read(owner, 2) == [(b"c", c)], "lost view before releasedir")
    close(owner)
    close(setup)

    # An exchange can move two populated directories at once.
    x, y = mkdir(1, b"x"), mkdir(right, b"y")
    mkdir(x, b"child")
    mkdir(y, b"child")
    views = [start(i) for i in (1, right, x, y)]
    for view in views:
        read(view)
    send(45, 1, pack("QII", right, 2, 0) + b"x\0y\0", invalidate_dirs=(1, right, x, y))
    root, parent, src, dst = views
    require(dict(read(root))[b"x"] == y and dict(read(parent))[b"y"] == x, "exchange names")
    require(read(src)[1] == (b"..", right) and read(dst)[1] == (b"..", 1), "exchange parents")
    for view in views:
        close(view)
    print("PASS flags, handoff, partial replies, rewind, parent and removed directory")


def getdents(fd, size=512):
    """Return the actual names, inode numbers and telldir cookies from Linux."""
    buf = ctypes.create_string_buffer(size)
    n = ctypes.CDLL(None, use_errno=True).getdents64(fd, buf, size)
    if n < 0:
        raise OSError(ctypes.get_errno(), "getdents64")
    at, result = 0, []
    while at < n:
        ino, cookie, length = unpack_from("QqH", buf, at)
        require(19 < length <= n - at, "invalid dirent")
        name = buf[at+19:at+length].split(b"\0", 1)[0].decode()
        result.append((name, ino, cookie))
        at += length
    return result


def remaining(fd):
    result = []
    while rows := getdents(fd, 4096):
        result.extend(rows)
    return result


def live_names(rows):
    return [name for name, _, _ in rows if name not in (".", "..")]


def seek(folder, stable, log):
    # Exercise libc's buffered stream too. A prefix left by another
    # opener must not be joined to the new suffix at the same ordinal.
    folder.mkdir()
    for name in stable:
        (folder / name).touch()

    def prefix():
        with opened(folder, os.O_DIRECTORY) as fd:
            require(0 < len(live_names(getdents(fd))) < len(stable), "expected a prefix")

    seen = measured(log, "abandoned prefix", prefix, 1)
    require(seen["READDIRPLUS"] == 1 and not seen["READDIR"], seen)
    first = folder / "a"
    first.touch()
    libc = ctypes.CDLL(None, use_errno=True)
    libc.opendir.restype = libc.readdir64.restype = ctypes.c_void_p
    libc.telldir.restype = ctypes.c_long
    stream = ctypes.c_void_p(libc.opendir(os.fsencode(folder)))
    require(stream.value, "opendir")

    def next_name():
        entry = libc.readdir64(stream)
        require(entry, "short readdir")
        return ctypes.string_at(entry + 19).decode()

    try:
        require([next_name() for _ in range(3)] == [".", "..", "a"], "wrong prefix")
        cookie = libc.telldir(stream)
        require(cookie > 0, "telldir")
        require([next_name() for _ in stable] == stable and not libc.readdir64(stream), "wrong suffix")
        libc.seekdir(stream, ctypes.c_long(cookie))
        require(next_name() == stable[0], "seekdir entered an older prefix")
        transport["mutate"](first.unlink)
        libc.seekdir(stream, ctypes.c_long(cookie))
        require(next_name() == stable[0], "seekdir lost the original suffix")
        libc.rewinddir(stream)
        require([next_name() for _ in range(3)] == [".", "..", stable[0]], "rewinddir missed unlink")
    finally:
        libc.closedir(stream)


def measured(log, label, fn, releases=0):
    start = log.stat().st_size
    fn()
    # RELEASEDIR may be asynchronous. Wait for the reply so the next
    # open is eligible to take ownership even with multiple workers.
    deadline = time.monotonic() + 5
    while True:
        with log.open("rb") as source:
            source.seek(start)
            trace = source.read()
        closed = set(re.findall(rb"unique: (\d+), opcode: RELEASEDIR ", trace))
        replied = set(re.findall(rb"unique: (\d+), success", trace))
        if len(closed & replied) >= releases:
            seen = transport["opcodes"](trace)
            print(label, dict(seen), flush=True)
            return seen
        require(time.monotonic() < deadline, "missing RELEASEDIR reply")
        time.sleep(.005)


def counts(point, log):
    folder = point / "short"
    folder.mkdir()
    names = [f"f{i}" for i in range(8)]
    with opened(folder, os.O_DIRECTORY) as setup:
        for name in names:
            (folder / name).write_bytes(b"x")
        os.fsync(setup)

        def listing():
            with opened(folder, os.O_DIRECTORY) as fd:
                os.fstat(fd)
                require(sorted(os.listdir(fd)) == names, "wrong short listing")
                for name in names:
                    require(os.stat(name, dir_fd=fd).st_size == 1, "wrong child attributes")

        start = time.monotonic()
        first = measured(log, "first listing", listing, 1)
        require(first["READDIRPLUS"], "missing initial READDIRPLUS")
        for label in ("warm listing", "repeat listing"):
            seen = measured(log, label, listing, 1)
            require(seen["OPENDIR"] == seen["RELEASEDIR"] == 1 and
                    not (seen["READDIR"] or seen["READDIRPLUS"]), seen)
            if time.monotonic() - start < .9:
                require(not seen["LOOKUP"] and seen["GETATTR"] <= 1, seen)
        with opened(folder, os.O_DIRECTORY) as view:
            require(os.listdir(view) == names, "wrong cached names")

            def rewind():
                require(os.listdir(view) == names, "wrong rewind")

            seen = measured(log, "same handle rewind", rewind)
            require(not any(seen[op] for op in ("OPENDIR", "RELEASEDIR", "READDIR", "READDIRPLUS")), seen)
            transport["mutate"]((folder / "f0").write_bytes, b"changed")
            require(os.listdir(view) == names and (folder / "f0").stat().st_size == 7, "stale after write")

        def remove():
            for name in names:
                os.unlink(name, dir_fd=setup)
            os.fsync(setup)

        seen = measured(log, "eight unlinks and sync", remove)
        require(seen["UNLINK"] == 8 and seen["FSYNCDIR"] == 1, seen)


def reader(folder, stable, gate, rounds):
    before = stable
    try:
        for _ in range(rounds):
            for change in (["a"], ["z"], []):
                with opened(folder, os.O_DIRECTORY) as fd:
                    first = getdents(fd)
                    gate.wait()
                    concurrent = os.listdir(folder)
                    gate.wait()
                    require(Counter(live_names(first + remaining(fd))) == Counter(before), "mixed snapshots")
                    after = stable + change
                    require(Counter(concurrent) in (Counter(before), Counter(after)), "missing or repeated name")
                    os.lseek(fd, 0, os.SEEK_SET)
                    require(Counter(os.listdir(fd)) == Counter(after), "rewind missed completed change")
                    require(Counter(os.listdir(folder)) == Counter(after), "fresh open missed completed change")
                    before = after
    except BaseException:
        gate.abort()
        raise


def mounted(point, log):
    counts(point, log)
    folder = point / "tree"
    folder.mkdir()
    stable = [f"m{i:04}-" + "x" * 110 for i in range(320)]
    for name in stable:
        (folder / name).touch()
    with opened(folder, os.O_DIRECTORY) as fd:
        require(os.listdir(fd) == stable, "prime large listing")

        def attributes():
            require(os.listdir(fd) == stable, "wrong large listing")
            for name in stable:
                require(os.stat(name, dir_fd=fd).st_size == 0, "wrong size")

        attributes()
        measured(log, "320 warm names with stat", attributes)
        time.sleep(1.1)
        measured(log, "320 expired names with stat", attributes)
        first = getdents(fd)
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
        require(live_names(first + remaining(fd)) == stable, "page reclaim lost names")
        os.lseek(fd, 0, os.SEEK_SET)
        require(os.listdir(fd) == stable, "refill after reclaim")
        first = getdents(fd)
        cookie = first[-1][2]
        require(0 < len(live_names(first)) < len(stable), "expected a short getdents")
        transport["mutate"]((folder / "a").touch)
        tail = remaining(fd)
        require(live_names(first + tail) == stable, "lost position after invalidation")
        os.lseek(fd, cookie, os.SEEK_SET)
        require(remaining(fd) == tail, "seekdir changed the suffix")
        os.lseek(fd, 0, os.SEEK_SET)
        require(os.listdir(fd) == ["a", *stable], "rewind missed insert")
        (folder / "a").unlink()

    seek(point / "partial", stable, log)
    ctx = multiprocessing.get_context("fork")
    gate = ctx.Barrier(4, timeout=60)
    readers = [ctx.Process(target=reader, args=(folder, stable, gate, 8)) for _ in range(3)]
    for child in readers:
        child.start()
    try:
        for _ in range(8):
            for edit in ((folder / "a").touch, lambda: (folder / "a").rename(folder / "z"), (folder / "z").unlink):
                gate.wait()
                edit()
                gate.wait()
    finally:
        for child in readers:
            child.join(65)
            if child.is_alive():
                child.terminate()
                child.join()
    require(all(child.exitcode == 0 for child in readers), "listing process failed")
    with opened(folder, os.O_DIRECTORY) as fd:
        require(os.listdir(fd) == stable, "prime before move")
        dest = point / "short" / "moved"
        folder.rename(dest)
        require(dict((name, ino) for name, ino, _ in getdents(fd))[".."] == dest.parent.stat().st_ino,
                "cached old dotdot")
    empty = point / "empty"
    empty.mkdir()
    with opened(empty, os.O_DIRECTORY) as fd:
        empty.rmdir()
        try:
            getdents(fd)
        except OSError as exc:
            require(exc.errno == errno.ENOENT, exc)
        else:
            raise AssertionError("getdents on a removed directory succeeded")
    print("PASS concurrent passes, seek, rewind, move and rmdir")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--mounted", action="store_true")
    args = parser.parse_args()
    with driver["volume"](args.bindir.resolve(), 1, 128 << 20, large=True) as (mount, member, _):
        if args.mounted:
            log = member.with_name("debug")
            with log.open("wb") as out, mount(*options, "--fuse-debug", kernel=True, stats=out):
                mounted(member.with_name("mnt"), log)
        else:
            with mount(*options) as request:
                packets(request)
