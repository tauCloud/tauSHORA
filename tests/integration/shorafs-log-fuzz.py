#!/usr/bin/env python3
"""Random concurrent requests against a logged shoraFS daemon, with kills, replay and detach.

A session sync commits a complete prefix of the request order. After a
kill the recovered tree must equal the tree after some prefix that
includes everything acknowledged by a sync. Requests in one batch are
concurrent, so any subset of the last batch can belong to that prefix.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import errno
from itertools import combinations, pairwise, permutations
import json
import os
from pathlib import Path
from random import Random
import select
import shutil
import signal
import socket
import stat
from struct import pack, unpack_from
import subprocess
import sys
import tempfile
from threading import Condition, Thread
import time

from shorafs import bind_log, require

PAGE = 4096
SYNCED = ("fsync", "fsyncdir")
CONTENT = ("write", "append", "truncate", "punch", "zero", "copy")


class Skip(Exception):
    """The request does not apply to this tree (only while reducing a trace)."""


class Daemon:
    """The real request loop over pipes. A thread collects replies, so large batches cannot deadlock."""

    def __init__(self, binary, members, options, delay=0, gate=None, trace=None):
        self.log = tempfile.TemporaryFile()
        env = dict(os.environ, SHORAFS_TEST_DELAY=str(delay))
        self.completed = {} if trace else None
        if trace:
            env.update(SHORAFS_TEST_FOLD="1", SHORAFS_TRACE_LEG=str(trace))
        if gate:
            env.update(SHORAFS_TEST_BARRIER=str(gate[0]), SHORAFS_TEST_SOCKET=str(gate[1]))
        self.proc = subprocess.Popen(
            [binary / "shorafs_dispatch", "mount", "files", "-", *options, *members],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.log,
            env=env, pass_fds=(gate[1],) if gate else ())
        self.seq, self.replies, self.ended, self.killed = 0, {}, False, False
        self.ready = Condition()
        self.reader = Thread(target=self.collect, daemon=True)
        self.reader.start()
        flags = 1 << 13 | 1 << 14 | 1 << 16 | 1 << 3 | 1 << 5 | 1 << 22
        self.max_write = unpack_from("I", self.call(26, 0, pack("IIII48x", 7, 38, 1 << 17, flags)), 20)[0]

    def collect(self):
        out = self.proc.stdout
        while len(head := out.read(16)) == 16:
            size, code, seq = unpack_from("IiQ", head)
            body = out.read(size - 16)
            if len(body) != size - 16:
                break
            if seq:  # zero marks a cache notification
                with self.ready:
                    if self.completed is not None:
                        self.completed[seq] = time.monotonic_ns()
                    self.replies[seq] = (code, body)
                    self.ready.notify_all()
        with self.ready:
            self.ended = True
            self.ready.notify_all()

    def send(self, op, ino, data=b""):
        self.seq += 1
        header = pack("IIQQIIII", 40 + len(data), op, self.seq, ino, os.getuid(), os.getgid(), os.getpid(), 0)
        try:
            self.proc.stdin.write(header + data)
            self.proc.stdin.flush()
        except BrokenPipeError:
            pass
        return self.seq

    def patience(self, done, what):
        """Wait for `done`. A slow disk is no failure, a daemon without any device call for 90 seconds is."""
        last = None
        while not done(90):
            calls = Path(f"/proc/{self.proc.pid}/io").read_text()
            if calls == last:
                stacks = subprocess.run(["gdb", "-p", str(self.proc.pid), "-batch", "-ex", "thread apply all bt 12"],
                                        capture_output=True, text=True, timeout=300) if shutil.which("gdb") else None
                raise RuntimeError(f"{what} hangs\n{stacks.stdout[-20000:] if stacks else ''}")
            last = calls

    def ends(self, seconds):
        try:
            self.proc.wait(seconds)
            return True
        except subprocess.TimeoutExpired:
            return False

    def wait(self, seq):
        with self.ready:
            self.patience(lambda t: self.ready.wait_for(lambda: seq in self.replies or self.ended, t), f"request {seq}")
            require(seq in self.replies, "daemon ended early")
            return self.replies.pop(seq)

    def call(self, op, ino, data=b""):
        code, body = self.wait(self.send(op, ino, data))
        require(not code, f"opcode {op} inode {ino}: {os.strerror(-code)}")
        return body

    def close(self):
        self.proc.stdin.close()
        self.patience(self.ends, "exit")
        self.reader.join()
        require(not self.proc.returncode, f"daemon exit {self.proc.returncode}")

    def kill(self):
        self.killed = True
        self.proc.kill()
        self.proc.wait()
        self.reader.join()

    def report(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        self.log.seek(0)
        return self.log.read()[-3000:].decode(errors="replace")


# The tree maps a path to (mode, data). Directories have data None.
def parent(path):
    return path.rpartition("/")[0]


def content(op, size):
    return Random(op["seed"]).randbytes(size)


def patch(data, offset, piece):
    if offset > len(data):
        data += bytes(offset - len(data))
    return data[:offset] + piece + data[offset + len(piece):]


def apply(tree, op):
    """Return the tree after one request."""
    kind, path = op["op"], op.get("path")
    if kind in SYNCED or kind in ("read", "statfs"):
        return tree
    tree = dict(tree)
    here = tree.get(path)
    if kind in ("create", "mkdir"):
        if here or (parent(path) and tree.get(parent(path), (0, b""))[1] is not None):
            raise Skip
        tree[path] = (op["mode"], None if kind == "mkdir" else b"")
        return tree
    if not here:
        raise Skip
    mode, data = here
    if kind == "rmdir":
        if data is not None or any(parent(p) == path for p in tree):
            raise Skip
        del tree[path]
    elif kind == "chmod":
        tree[path] = (op["mode"], data)
    elif kind == "rename":
        to, target = op["to"], tree.get(op["to"])
        if (to == path or to.startswith(path + "/") or (parent(to) and tree.get(parent(to), (0, b""))[1] is not None)
                or target and (data is None or target[1] is None)):
            raise Skip
        tree.pop(to, None)
        for old in [p for p in tree if p == path or p.startswith(path + "/")]:
            tree[to + old[len(path):]] = tree.pop(old)
    elif data is None:
        raise Skip
    elif kind == "unlink":
        del tree[path]
    else:
        # Content edits clear the set-ID bits. A truncate to the same
        # size, a punch past EOF and an empty copy change nothing.
        at, size, old = op.get("at", 0), op.get("size", 0), len(data)
        changed = True
        if kind == "write":
            data = patch(data, at, content(op, size))
        elif kind == "append":
            data += content(op, size)
        elif kind == "truncate":
            data = data[:size] + bytes(max(0, size - len(data)))
            changed = size != old
        elif kind == "punch":
            changed = at < old
            data = patch(data, at, bytes(min(size, old - at))) if changed else data
        elif kind == "zero":
            data = patch(data, at, bytes(size))
        elif kind == "copy":
            source = tree.get(op["source"])
            if not source or source[1] is None or op["source"] == path:
                raise Skip
            piece = source[1][op["from"]:op["from"] + size]
            changed = bool(piece)
            data = patch(data, at, piece) if changed else data
        tree[path] = (mode & ~0o6000 if changed else mode, data)
    return tree


def describe(tree):
    return {p: "dir" if d is None else len(d) for p, (m, d) in sorted(tree.items())}


def differ(a, b):
    for path in sorted(a.keys() | b.keys()):
        x, y = a.get(path), b.get(path)
        if x == y:
            continue
        if not x or not y:
            return f"{path}: only in the {'first' if x else 'second'}"
        if x[1] is None or y[1] is None or x[0] != y[0] or len(x[1]) != len(y[1]):
            return f"{path}: mode {x[0]:o}/{y[0]:o} size {x[1] and len(x[1])}/{y[1] and len(y[1])}"
        at = next(i for i, (m, n) in enumerate(zip(x[1], y[1])) if m != n)
        return f"{path}: data from byte {at} (page {at // PAGE})"
    return "equal"


class Run:
    def __init__(self, binary, setup, root):
        self.binary, self.setup, self.root = binary, setup, root
        self.members = [root / f"member-{i}" for i in range(4)]
        self.events, self.trace = 0, []
        self.count = dict(requests=0, no_space=0, kills=0, partial=0, detaches=0, lost=0, fullest=0)
        cli = binary / "shora"
        for path in self.members:
            self.command(cli, "native-member-create", path, setup["zone_mib"], 16,
                         512 if setup.get("grouped") else 64, 4096)
        self.command(cli, "native-array-create", setup["layout"], "test", setup["bands"], "--format", 9,
                     "--stripe-unit-kib", setup["unit"], *self.members)
        self.command(cli, "native-volume-create", "files", setup["zones"], *self.members)
        self.command(binary / "shorafs", "mkfs", "files", "--format", 3, "--metadata-pages",
                     49152 if setup.get("grouped") else 1024, *self.members)
        self.logs, self.daemon = [], None
        self.bind()
        # After a kill `base` must survive, plus the acknowledged
        # synchronous edits `owed` of the first step. A step is a batch
        # of edits and the tree after it (None if a kill cut it short).
        self.tree, self.base, self.steps, self.owed = {}, {}, [], []
        self.inodes, self.handles, self.orphans = {"": 1}, {}, []
        # Start the installation probe on a stable file. A racing
        # create or truncate can otherwise take its own counted turn.
        self.start(["--drain-log"] if setup.get("grouped") else ())

    def command(self, *args, fail=False):
        done = subprocess.run(list(map(str, args)), stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=120)
        require(fail or not done.returncode, f"{args[1]}: {done.stderr[-600:]!r}")

    def bind(self):
        for i in range(2):
            self.members[0].with_name(f"write-log-{i}").unlink(missing_ok=True)
        self.logs = bind_log(self.binary / "shora", self.members, 3, True,
                             size=self.setup["log"], legs=self.setup["legs"], log_block=self.setup.get("log_block", 4096))

    def start(self, extra, gate=None):
        self.daemon = Daemon(self.binary, self.members, [*self.logs, *self.setup["options"], *extra],
                             self.setup.get("delay", 0), gate)

    # -- requests ---------------------------------------------------------
    def issue(self, op):
        d, kind = self.daemon, op["op"]
        path = op.get("path", "")
        name = path.rpartition("/")[2].encode() + b"\0"
        up = self.inodes.get(parent(path))
        ino, fh = self.inodes.get(path), self.handles.get(path, 0)
        flags = os.O_RDWR | (os.O_DSYNC if op.get("sync") else 0)
        at, size = op.get("at", 0), op.get("size", 0)
        if kind == "create":
            return d.send(35, up, pack("IIII", os.O_RDWR, stat.S_IFREG | op["mode"], 0, 0) + name)
        if kind == "mkdir":
            return d.send(9, up, pack("II", op["mode"], 0) + name)
        if kind in ("unlink", "rmdir"):
            return d.send(10 if kind == "unlink" else 11, up, name)
        if kind == "rename":
            to = op["to"]
            return d.send(12, up, pack("Q", self.inodes[parent(to)]) + name + to.rpartition("/")[2].encode() + b"\0")
        if kind in ("write", "append"):
            at = len(self.tree[path][1]) if kind == "append" else at
            data = content(op, size)
            return d.send(16, ino, pack("QQIIQII", fh, at, size, 0, 0, flags, 0) + data)
        if kind == "truncate":
            return d.send(4, ino, pack("I12xQ64x", 8, size))
        if kind == "chmod":
            return d.send(4, ino, pack("I64xI16x", 1, op["mode"]))
        if kind in ("punch", "zero"):
            return d.send(43, ino, pack("QQQII", fh, at, size, 3 if kind == "punch" else 16, 0))
        if kind == "copy":
            source = op["source"]
            return d.send(47, self.inodes[source],
                          pack("7Q", self.handles[source], op["from"], ino, fh, at, size, 0))
        if kind == "fsync":
            return d.send(20, ino, pack("QII", fh, op["datasync"], 0))
        if kind == "fsyncdir":
            return d.send(30, 1, bytes(16))
        if kind == "read":
            return d.send(15, ino, pack("QQIIQII", fh, at, size, 0, 0, 0, 0))
        require(kind == "statfs", kind)
        return d.send(17, 1)

    def adopt(self, op, body):
        """Track inode numbers and handles of a request that succeeded."""
        kind, path = op["op"], op.get("path")
        if kind in ("create", "mkdir"):
            self.inodes[path] = unpack_from("Q", body)[0]
            if kind == "create":
                self.handles[path] = unpack_from("Q", body, 128)[0]
        elif kind in ("unlink", "rmdir", "rename"):
            to = op.get("to")
            gone = to if kind == "rename" else path
            if gone in self.handles:
                self.orphans.append((self.inodes[gone], self.handles.pop(gone), self.before[gone][1]))
            self.inodes.pop(gone, None)
            if to:
                for table in (self.inodes, self.handles):
                    for old in [p for p in table if p == path or p.startswith(path + "/")]:
                        table[to + old[len(path):]] = table.pop(old)

    def check_reply(self, op, code, body, batch):
        kind = op["op"]
        if code:
            allowed = {-errno.ENOSPC} if kind not in ("read", "statfs", *SYNCED) else set()
            require(code in allowed, f"{op}: {os.strerror(-code)}")
            self.count["no_space"] += 1
            return False
        if kind in ("write", "append"):
            require(unpack_from("I", body)[0] == op["size"], f"short write {op}")
        elif kind == "copy":
            source = self.before[op["source"]][1]
            require(unpack_from("I", body)[0] == len(source[op["from"]:op["from"] + op["size"]]), f"short copy {op}")
        elif kind == "read":
            path, end = op["path"], op["at"] + op["size"]
            old = self.before[path][1]
            raced = [e for e in batch if e["op"] in CONTENT and e["path"] == path and not (
                e["op"] == "append" and end <= len(old)
                or e["op"] == "write" and (end <= min(e["at"], len(old)) or e["at"] + e["size"] <= op["at"]))]
            # Each concurrent edit is either visible as a whole or not at all.
            seen = {t[path][1][op["at"]:end] for t in self.orders({path: self.before[path]}, raced)}
            require(body in seen, f"{'torn' if raced else 'wrong'} read {op}")
        elif kind == "statfs":
            blocks, free, avail = unpack_from("QQQ", body)
            require(blocks >= free >= avail, f"statfs {blocks} {free} {avail}")
            self.count["fullest"] = max(self.count["fullest"], 100 - 100 * avail // blocks)
        return True

    @staticmethod
    def racing(ops):
        """Two edits of one file, except writes of separate ranges."""
        files = {}
        for op in ops:
            if op["op"] in CONTENT:
                files.setdefault(op["path"], []).append(op)
        for edits in files.values():
            if len(edits) > 1:
                if any(op["op"] != "write" for op in edits):
                    return True
                edits.sort(key=lambda op: op["at"])
                if any(a["at"] + a["size"] > b["at"] for a, b in pairwise(edits)):
                    return True
        return False

    def serial(self, ops):
        """Only edits of one raced file do not commute. Try each order of those."""
        if not self.racing(ops):
            return [ops]
        raced = [op for op in ops if op["op"] in CONTENT]
        path = next(op["path"] for op in raced if sum(o["path"] == op["path"] for o in raced) > 1)
        raced = [op for op in raced if op["path"] == path]
        others = [op for op in ops if op not in raced]
        return [[*others, *order] for order in permutations(raced)]

    def orders(self, tree, batch, required=()):
        """All trees that some of a concurrent batch can produce."""
        free = [i for i, op in enumerate(batch) if op not in required]
        for n in range(len(free), -1, -1):
            for some in combinations(free, n):
                chosen = [op for i, op in enumerate(batch) if i in some or i not in free]
                for order in self.serial(chosen):
                    result = tree
                    try:
                        for op in order:
                            result = apply(result, op)
                    except Skip:
                        continue
                    yield result

    def explains(self, tree, batch, required, found):
        """Whether some part of a concurrent batch turns `tree` into `found`."""
        touched = {op[key] for op in batch for key in ("path", "to") if key in op}
        touched |= {path for path in {**tree, **found} if path.startswith(tuple(p + "/" for p in touched))}
        if any(tree.get(path) != found.get(path) for path in {**tree, **found} if path not in touched):
            return False
        if all(op["op"] in CONTENT and op["op"] != "copy" for op in batch) and found.keys() == tree.keys():
            # Edits of separate files are independent, so do not combine them.
            files = {}
            for op in batch:
                files.setdefault(op["path"], []).append(op)
            return all(any(t[path] == found[path] for t in self.orders({path: tree[path]}, edits, required))
                       for path, edits in files.items() if path in tree)
        return any(found == t for t in self.orders(tree, batch, required))

    def batch(self, ops, kill=None):
        usable, tree, self.before = [], self.tree, self.tree
        for op in ops:
            try:
                after = apply(tree, op)
                if op["op"] in ("read", "fsync") and self.tree.get(op["path"], (0, None))[1] is None:
                    raise Skip
                if op["op"] in ("write", "append") and op["size"] > self.daemon.max_write:
                    raise Skip
                usable, tree = [*usable, op], after
            except Skip:
                pass
        sent = [(op, self.issue(op)) for op in usable]
        self.count["requests"] += len(sent)
        if kill is not None:
            time.sleep(kill)
            self.daemon.kill()
            self.count["kills"] += 1
            replies = {seq: self.daemon.replies[seq] for _, seq in sent if seq in self.daemon.replies}
        else:
            replies = {seq: self.daemon.wait(seq) for _, seq in sent}
        good, unknown = [], []
        for op, seq in sent:
            if seq not in replies:
                unknown.append(op)
            elif self.check_reply(op, *replies[seq], usable):
                good.append(op)
        edits = [op for op in usable if op in good + unknown and op["op"] not in (*SYNCED, "read", "statfs")]
        synced = [op for op in good if op["op"] in SYNCED or op.get("sync")]
        if synced:
            self.base, self.steps = self.tree, []
            self.owed = [op for op in synced if op in edits]
        if kill is not None:
            self.steps.append((edits, None))
            return
        if self.racing(edits):
            # Reading the file back tells which order the daemon chose.
            path = next(op["path"] for op in edits if op["op"] in CONTENT)
            seen = self.content(path, max(len(t[path][1]) for t in self.orders(self.tree, edits, edits)))
            match = [t for t in self.orders(self.tree, edits, edits) if t[path][1] == seen]
            require(match, f"no serial order explains {edits}")
            self.tree = match[0]
        else:
            for op in edits:
                self.tree = apply(self.tree, op)
        for op, seq in sent:
            if op in edits:
                self.adopt(op, replies[seq][1])
        self.steps.append((edits, self.tree))

    # -- comparison -------------------------------------------------------
    def content(self, path, size=None, node=None):
        ino, fh = node or (self.inodes[path], self.handles.get(path, 0))
        size = size if size is not None else unpack_from("Q", self.daemon.call(3, ino, bytes(16)), 24)[0]
        parts = [self.daemon.send(15, ino, pack("QQIIQII", fh, at, 65536, 0, 0, 0, 0)) for at in range(0, size, 65536)]
        parts = [self.daemon.wait(seq) for seq in parts]
        require(not any(code for code, _ in parts), f"read {path} fails")
        return b"".join(body for _, body in parts)

    def listing(self, ino):
        fh = unpack_from("Q", self.daemon.call(27, ino, pack("II", os.O_DIRECTORY, 0)))[0]
        at = 0
        while buf := self.daemon.call(28, ino, pack("QQIIQII", fh, at, 65536, 0, 0, 0, 0)):
            while buf:
                child, at, n, _ = unpack_from("QQII", buf)
                name = buf[24:24 + n]
                if name not in (b".", b".."):
                    yield name.decode(), child
                buf = buf[(24 + n + 7) & ~7:]
        self.daemon.call(29, ino, pack("QIIQ", fh, os.O_DIRECTORY, 0, 0))

    def snapshot(self):
        """Read the whole tree from the daemon, replacing the inode table."""
        tree, inodes, todo = {}, {"": 1}, [("", 1)]
        while todo:
            path, ino = todo.pop()
            for name, child in self.listing(ino):
                here = f"{path}/{name}"
                attrs = self.daemon.call(3, child, bytes(16))
                size, mode = unpack_from("Q", attrs, 24)[0], unpack_from("I", attrs, 76)[0]
                inodes[here] = child
                if stat.S_ISDIR(mode):
                    tree[here] = (stat.S_IMODE(mode), None)
                    todo.append((here, child))
                else:
                    tree[here] = (stat.S_IMODE(mode), self.content(here, size, (child, 0)))
                    require(len(tree[here][1]) == size, f"{here}: size {size}, read {len(tree[here][1])}")
        self.inodes = inodes
        return tree

    def verify(self):
        found = self.snapshot()
        require(found == self.tree, f"live tree differs, {differ(self.tree, found)}")
        for ino, fh, data in self.orphans:
            require(self.content("orphan", None, (ino, fh)) == data, f"open victim {ino} differs")

    def reopen(self):
        """Compare the tree after a mount. Continue from what a kill left behind."""
        found = self.snapshot()
        if not self.steps:
            require(found == self.base and not self.owed, f"mount changed the tree, {differ(self.base, found)}")
        else:
            starts = [self.base, *(tree for _, tree in self.steps[:-1])]
            for i in range(len(self.steps) - 1, -1, -1):
                edits, after = self.steps[i]
                owed = self.owed if not i else ()
                if found == after or self.explains(starts[i], edits, owed, found):
                    self.count["partial"] += after is None and found != starts[i]
                    self.count["lost"] += len(self.steps) - 1 - i
                    break
            else:
                last = self.steps[-1][1] or starts[-1]
                raise RuntimeError(f"no prefix explains the recovered tree. Durable: {differ(self.base, found)}. "
                                   f"Newest: {differ(last, found)}. {len(self.steps)} steps, owed {self.owed}, "
                                   f"found {describe(found)}")
        self.tree, self.base, self.steps, self.owed, self.orphans = found, found, [], [], []
        self.handles = {
            path: unpack_from("Q", self.daemon.call(14, self.inodes[path], pack("II", os.O_RDWR, 0)))[0]
            for path, (_, data) in found.items() if data is not None}

    def settle(self):
        self.base, self.steps, self.owed = self.tree, [], []

    def grouped(self, seed):
        """Hold one member to build a backlog, then race the next group with a kill."""
        rng = Random(seed)
        path = "/group"
        self.batch([dict(op="create", path=path, mode=0o600)])
        self.batch([dict(op="truncate", path=path, size=8192*PAGE)])
        self.daemon.close()
        self.settle()
        gate = self.root / "gate"
        parent, child = socket.socketpair()
        with parent, child:
            self.start((), (gate, child.fileno()))
            self.reopen()
            parent.settimeout(30)
            ino, fh = self.inodes[path], self.handles[path]
            gate.symlink_to(self.members[0])
            for phase in range(2):
                # The edits commute. Keep only the synced tree instead of
                # one 32 MiB snapshot for each of the 7,168 requests.
                mode, data = self.tree[path]
                expected = bytearray(data)
                pending = []
                for pos in rng.sample(range(8192), 7168):
                    op = dict(op="write", path=path, at=pos*PAGE, size=PAGE, seed=rng.getrandbits(32))
                    pending.append((op, self.issue(op)))
                    expected[pos*PAGE:(pos+1)*PAGE] = content(op, PAGE)
                for op, seq in pending:
                    require(self.check_reply(op, *self.daemon.wait(seq), ()), "grouped write refused")
                self.count["requests"] += len(pending)
                self.daemon.call(20, ino, pack("QII", fh, 0, 0))
                self.tree = {**self.tree, path: (mode, bytes(expected))}
                self.settle()
                if phase:
                    require(parent.recv(1) == b"B", "no placement")
                    gate.unlink()
                    os.write(parent.fileno(), b"R")
                    time.sleep(rng.uniform(0, .2))
                    self.daemon.kill()
                    self.count["kills"] += 1
                    break
                # Sample fs_control v3 at every member barrier. A short
                # tail can retire before an ordinary polling loop sees
                # the group. Edits without pages can share a sample, so
                # require one with more than 16 MiB per batch.
                size = 800
                cmd = (3 << 30) | (size << 16) | (ord("S") << 8) | 0xb4
                control = pack("IIQQ", 3, 0, 0, 2**64 - 1).ljust(size, b"\0")
                deadline = time.monotonic() + 60
                seen = placed = 0
                while True:
                    held = select.select([parent], [], [], .05)[0]
                    reply = self.daemon.call(39, ino, pack("QIIQII", fh, 0, cmd, 0, size, size) + control)
                    dirty, _, _, _, _, batches, pages = unpack_from("7Q", reply, 16 + 152)
                    if held:
                        require(parent.recv(1) == b"B", "no member barrier")
                        os.write(parent.fileno(), b"R")
                    if pages - placed > 4096*(batches - seen):
                        break
                    seen, placed = batches, pages
                    require(pages < len(pending) and time.monotonic() < deadline,
                            ("no large installation", dirty, batches, pages))
        self.start(())
        self.reopen()
        self.count["grouped"] = 1

    def fold(self, seed):
        """Use the real worker and a small suffix budget. Time requests inside verified slices."""
        path = "/group"
        self.daemon.close()
        self.settle()
        self.daemon = d = Daemon(self.binary, self.members, [*self.logs, "--workers", "8", "--drain-log"],
                                 delay=2000, trace=self.logs[1])
        ino = dict(self.listing(1))["group"]
        self.inodes[path] = ino
        self.handles[path] = unpack_from("Q", d.call(14, ino, pack("II", os.O_RDWR, 0)))[0]
        mode, data = self.tree[path]
        expected = bytearray(data)
        waits, starts = {}, {}
        width = min(128 << 10, d.max_write)
        require(width > 65536, "direct stream too narrow")
        # Give the worker a cold prefix even if the last remount was clean.
        warmup = []
        for pos in range(128):
            at = (16 << 20) + pos * PAGE
            op = dict(op="write", path=path, at=at, size=PAGE, seed=pos)
            warmup.append((op, self.issue(op)))
            expected[at:at+PAGE] = content(op, PAGE)
        for op, seq in warmup:
            require(self.check_reply(op, *d.wait(seq), ()), "cold prefix refused")
        self.count["requests"] += len(warmup)
        # Keep the stream inside EOF so it cannot use inline append credit.
        for i in range(64):
            operations = dict(sync=dict(op="write", path=path, size=PAGE, at=0, seed=seed+i, sync=True),
                              read=dict(op="read", path=path, size=PAGE, at=len(data)-(i+1)*PAGE),
                              direct=dict(op="write", path=path, at=(i+1)*width, size=width, seed=i))
            batch = []
            for kind, op in operations.items():
                start = time.monotonic_ns()
                seq = self.issue(op)
                starts[seq] = start
                batch.append((kind, op, seq))
            for kind, op, seq in batch:
                code, body = d.wait(seq)
                require(not code, f"{op}: {os.strerror(-code)}")
                lo, hi = op["at"], op["at"]+op["size"]
                if kind == "read":
                    require(body == expected[lo:hi], "wrong concurrent read")
                else:
                    require(unpack_from("I", body)[0] == op["size"], "short write during fold")
                    expected[lo:hi] = content(op, op["size"])
                waits.setdefault(kind, []).append((starts[seq], d.completed[seq]))
            self.count["requests"] += len(batch)
            events = os.pread(d.log.fileno(), 8 << 20, 0)
            if events.count(b" fold\n") > 1 and events.rsplit(b" fold\n", 1)[1].count(b" done\n") >= 2:
                break
            # A stream defers the fold. Pause until the first slice, then
            # resume the stream while the others follow.
            pause = time.monotonic() + 3
            while i >= 16 and b" fold\n" not in events and time.monotonic() < pause:
                time.sleep(.001)
                events = os.pread(d.log.fileno(), 8 << 20, 0)
        d.close()
        d.log.seek(0)
        slices = []
        for line in d.log:
            fields = line.split()
            if len(fields) == 5 and fields[0] == b"wait":
                if fields[4] == b"turn":
                    begin = int(fields[1])
                if fields[4] == b"fold":
                    slices.append((begin, int(fields[1])))
        require(len(slices) > 1, f"missing sliced fold: {slices}")
        start, stop = slices[0][0], slices[-1][1]
        longest = {}
        # An idle worker may finish the whole fold before this client runs again.
        early = stop <= min(a for samples in waits.values() for a, _ in samples)
        for kind, samples in waits.items() if not early else ():
            overlap = [b-a for a, b in samples if start <= a < stop]
            require(overlap, (f"no {kind} request in fold", start, stop, samples))
            longest[kind] = round(max(overlap)/1e6, 3)
            require(max(overlap) < stop-start, f"{kind} blocked for whole fold")
        print(f"fold seed={seed} slices={len(slices)} ms={(stop-start)/1e6:.2f} longest_ms={longest}", flush=True)
        self.count["folds"] = 1
        self.count["early_folds"] = int(early)
        self.tree = {**self.tree, path: (mode, bytes(expected))}
        self.settle()
        self.start(())
        self.reopen()

    def maintenance(self, kind):
        if kind == "collect":
            size = 800
            cmd = (3 << 30) | (size << 16) | (ord("S") << 8) | 0xb4
            control = pack("IIQQ", 3, 5, 0, 2**64 - 1).ljust(size, b"\0")
            reply = self.daemon.call(39, self.inodes["/group"],
                                     pack("QIIQII", self.handles["/group"], 0, cmd, 0, size, size) + control)
            require(not unpack_from("Q", reply, 16 + 152)[0], "collection left dirty pages")
        else:
            self.daemon.close()
            self.settle()
            if kind == "repair":
                single = ["--single"] if self.setup["legs"] == 1 else []
                self.command(self.binary / "shora", "fs", "log-repair", "files", *single,
                             *self.logs[1::2], *self.members)
            else:
                self.command(self.binary / "shorafs", "check", "files", *self.logs, *self.members)
            self.start(())
            self.reopen()
        self.count[kind] = self.count.get(kind, 0) + 1

    def run(self, event):
        self.trace.append(event)
        kind = event["event"]
        if kind == "grouped":
            self.grouped(event["seed"])
        elif kind == "fold":
            self.fold(event["seed"])
        elif kind in ("collect", "repair", "scrub"):
            self.maintenance(kind)
        elif kind == "batch":
            self.batch(event["ops"], event.get("kill"))
            if event.get("kill") is not None:
                self.start(event["mount"])
                self.reopen()
        elif kind == "verify":
            self.verify()
        elif kind == "orphan" and self.orphans:
            # Edits of an unlinked open file leave no trace after a mount.
            i = event["seed"] % len(self.orphans)
            ino, fh, data = self.orphans[i]
            piece = content(event, event["size"])
            code, _ = self.daemon.wait(self.daemon.send(
                16, ino, pack("QQIIQII", fh, event["at"], len(piece), 0, 0, os.O_RDWR, 0) + piece))
            require(code in (0, -errno.ENOSPC), f"open victim: {code}")
            if not code:
                self.orphans[i] = (ino, fh, patch(data, event["at"], piece))
        elif kind == "release":
            for ino, fh, _ in self.orphans:
                self.daemon.call(18, ino, pack("QIIQ", fh, os.O_RDWR, 0, 0))
                self.daemon.send(2, ino, pack("Q", 1))
            self.orphans = []
        elif kind == "remount":
            self.daemon.close()
            self.settle()
            self.start(event["mount"])
            self.reopen()
        elif kind == "detach":
            self.daemon.close()
            self.settle()
            shora, shorafs = self.binary / "shora", self.binary / "shorafs"
            self.start(["--drain-log"])
            self.reopen()
            self.daemon.close()
            single = ["--single"] if self.setup["legs"] == 1 else []
            self.command(shora, "fs", "log-detach", "files", *single, *self.logs[1::2], *self.members)
            self.logs = []
            self.command(shorafs, "check", "files", *self.members)
            self.daemon = Daemon(self.binary, self.members, ["--read-only"])
            require(self.snapshot() == self.tree, "detached tree differs")
            self.daemon.close()
            self.bind()
            self.start(())
            self.reopen()
            self.count["detaches"] += 1

    def finish(self):
        """All space and credits must return once every file is gone."""
        self.run(dict(event="verify"))
        self.run(dict(event="release"))
        for path in sorted(self.tree, key=lambda p: -p.count("/")):
            op = "rmdir" if self.tree[path][1] is None else "unlink"
            self.run(dict(event="batch", ops=[dict(op=op, path=path)]))
        self.run(dict(event="remount", mount=["--drain-log"]))
        self.run(dict(event="batch", ops=[dict(op="create", path="/last", mode=0o600)]))
        before = self.count["no_space"]
        for i in range(16):
            self.run(dict(event="batch", ops=[dict(op="write", path="/last", at=i * 32768, size=32768, seed=i)]))
        require(self.count["no_space"] == before, "an empty volume has no space")
        self.run(dict(event="detach"))
        self.daemon.close()


class Generator:
    def __init__(self, rng, run):
        self.rng, self.run, self.stream, self.load = rng, run, None, 0
        self.hot = rng.random() < .5
        self.fill = run.setup["fill"]
        self.limit = (6 << 20) if self.fill else 768 << 10  # largest file

    def size(self):
        rng, top = self.rng, self.run.daemon.max_write
        return min(top, rng.choice((1, 511, 512, 700, PAGE, PAGE, PAGE, PAGE + 1, 3 * PAGE, 5000, 16 * PAGE,
                                    rng.randrange(1, 9 * PAGE), top, top)))

    def offset(self, data):
        rng = self.rng
        if self.hot and rng.random() < .5:
            return rng.randrange(4) * PAGE
        at = rng.randrange(len(data) + 1 + (rng.random() < .1) * 20 * PAGE)
        return at if rng.random() < .3 else at // PAGE * PAGE

    def name(self, busy):
        dirs = [""] + [p for p, (_, d) in self.run.tree.items() if d is None and p not in busy]
        for _ in range(20):
            up = self.rng.choice(dirs)
            path = f"{up}/{self.rng.choice('abcdefghijkl')}"
            if path not in busy and path.count("/") < 4:
                return path
        return None

    def edit(self, busy):
        """One request that commutes with everything in `busy`."""
        rng, tree = self.rng, self.run.tree
        files = [p for p, (_, d) in tree.items() if d is not None and p not in busy]
        seed = rng.getrandbits(32)
        kind = rng.choices(
            ("create", "mkdir", "unlink", "rmdir", "rename", "write", "append", "truncate", "punch", "zero",
             "copy", "chmod", "read", "fsync", "fsyncdir", "statfs"),
            (9, 2, 4, 2, 5, 34, 8, 5, 4, 3, 3, 2, 12, 3, 1, 1))[0]
        if kind in ("fsyncdir", "statfs"):
            return dict(op=kind), set()
        if kind in ("create", "mkdir"):
            path = self.name(busy)
            if not path or path in tree:
                return None
            return dict(op=kind, path=path, mode=rng.choice((0o600, 0o644, 0o700))), {path, parent(path)}
        if kind == "rmdir":
            empty = [p for p, (_, d) in tree.items() if d is None and p not in busy
                     and not any(parent(q) == p for q in tree)]
            path = rng.choice(empty or [None])
            return path and (dict(op=kind, path=path), {path, parent(path)})
        if kind == "rename":
            path, to = rng.choice([p for p in tree if p not in busy] or [None]), self.name(busy)
            if not path or not to:
                return None
            family = {p for p in tree if p.startswith((path + "/", to + "/"))}
            if family & busy:
                return None
            return dict(op=kind, path=path, to=to), {path, to, parent(path), parent(to)} | family
        if not files or self.fill and kind == "truncate" and rng.random() < .8:
            return None
        path = rng.choice(files)
        if kind == "unlink":
            if self.fill and rng.random() < .7:
                return None
            return dict(op=kind, path=path), {path, parent(path)}
        data = tree[path][1]
        op = dict(op=kind, path=path)
        if kind == "chmod":
            op["mode"] = rng.choice((0o600, 0o640, 0o4755))
        elif kind == "fsync":
            op["datasync"] = rng.randrange(2)
        elif kind == "read":
            op.update(at=self.offset(data), size=rng.choice((PAGE, 5 * PAGE, 65536)))
        elif kind == "truncate":
            op["size"] = rng.choice((0, rng.randrange(len(data) + 1), min(self.limit, len(data) + rng.randrange(9 * PAGE)),
                                     len(data) // PAGE * PAGE))
        elif kind == "copy":
            source = rng.choice(files)
            op.update(source=source, at=self.offset(data), size=rng.randrange(1, 2 * PAGE))
            op["from"] = self.offset(tree[source][1])
            if source == path:
                return None
            return op, {path, source}
        else:
            op.update(at=self.offset(data), size=self.size(), seed=seed, sync=rng.random() < .08)
            if kind == "punch":
                if tree[path][0] & 0o6000:  # a punch inside a hole keeps the bits, and the model has no holes
                    return None
                op.update(size=rng.randrange(1, 40 * PAGE), sync=False)
            if kind == "zero":
                op.update(size=rng.choice((PAGE, 100, 30 * PAGE)), sync=False)
            if op["at"] + op["size"] > self.limit or len(data) + op["size"] > self.limit:
                return dict(op="unlink", path=path), {path, parent(path)}
        return op, {path}

    def loaded(self, pages, stream):
        rng, tree = self.rng, self.run.tree
        top, ops = self.run.daemon.max_write, []
        if len(tree[stream][1]) + top > 8 << 20:
            ops.append(dict(op="truncate", path=stream, size=rng.choice((0, PAGE, 5000))))
        else:
            ops.append(dict(op="append", path=stream, size=top if rng.random() < .8 else rng.randrange(PAGE, top),
                            seed=rng.getrandbits(32), sync=rng.random() < .05))
            if rng.random() < .2:
                at = rng.randrange(max(1, len(tree[stream][1]) // PAGE)) * PAGE
                ops.append(dict(op="read", path=stream, at=at, size=min(65536, max(1, len(tree[stream][1]) - at))))
        size = max(len(tree[pages][1]), 64 * PAGE)
        used = set()
        for _ in range(rng.randrange(2, 9)):
            at = rng.randrange(size // PAGE) * PAGE
            if used.isdisjoint(range(at, at + 8 * PAGE, PAGE)):
                used.update(range(at, at + 8 * PAGE, PAGE))
                ops.append(dict(op="write", path=pages, at=at, size=rng.choice((PAGE, 4 * PAGE, 8 * PAGE)),
                                seed=rng.getrandbits(32), sync=rng.random() < .03))
        event = dict(event="batch", ops=ops)
        if rng.random() < .03:
            event.update(kill=rng.choice((0, rng.random() * .003, rng.random() * .03)), mount=[])
        return event

    def event(self):
        rng, tree = self.rng, self.run.tree
        draw = rng.random()
        if draw < .015:
            return dict(event="verify")
        if draw < .02:
            return dict(event="remount", mount=rng.choice(([], ["--drain-log"])))
        if draw < .022:
            return dict(event="detach")
        if draw < .035:
            return dict(event="orphan", seed=rng.getrandbits(32), at=rng.randrange(9) * 1000, size=self.size())
        if draw < .045:
            return dict(event="release")
        ops, busy = [], set()
        files = [p for p, (_, d) in tree.items() if d is not None]
        if self.load or not self.fill and len(files) > 1 and draw > .99:
            # Scattered writes fill the ring until it installs. Large
            # appends meanwhile queue behind the pack being installed.
            self.load = self.load - 1 if self.load else rng.randrange(20, 120)
            files = [p for p in files if not tree[p][0] & 0o6000]
            if len(files) > 1:
                return self.loaded(*sorted(files, key=lambda p: len(tree[p][1]))[-2:])
        if files and draw < .13:  # overlapping writes and reads of one file
            path = rng.choice(files)
            at = self.offset(tree[path][1])
            for _ in range(rng.randrange(2, 4)):
                where = max(0, at + rng.randrange(-2, 3) * rng.choice((512, PAGE)))
                ops.append(dict(op="write", path=path, at=where, size=rng.choice((PAGE, 1000, 6 * PAGE)),
                                seed=rng.getrandbits(32), sync=rng.random() < .1))
            ops.append(dict(op="read", path=path, at=at // PAGE * PAGE, size=2 * PAGE))
            busy = {path}
            if max(op["at"] + op["size"] for op in ops) > self.limit:
                return dict(event="batch", ops=[dict(op="unlink", path=path)])
        elif self.stream or rng.random() < (.5 if self.fill else .03):  # a run of large appends
            path, left = self.stream or (None, rng.randrange(4, 90 if self.fill else 30))
            if path is None and files:
                path = rng.choice(files)
            top = self.run.daemon.max_write
            if path in tree and tree[path][1] is not None and left and len(tree[path][1]) + top <= self.limit:
                ops.append(dict(op="append", path=path, size=top, seed=rng.getrandbits(32), sync=rng.random() < .02))
                busy = {path}
                self.stream = (path, left - 1)
            else:
                self.stream = None
        for _ in range(rng.choice((0, 1, 1, 2, 3, 5)) if ops else rng.choice((1, 1, 2, 4, 6))):
            picked = self.edit(busy)
            if picked:
                ops.append(picked[0])
                busy |= picked[1]
        event = dict(event="batch", ops=ops)
        if rng.random() < .02:
            event.update(kill=rng.choice((0, 0, rng.random() * .003, rng.random() * .03)),
                         mount=rng.choice(([], [], ["--drain-log"])))
        return event


def configure(rng):
    fill = rng.random() < .3
    options = ["--workers", str(rng.choice((1, 4, 8)))]
    options += rng.choice(([], ["--kernel-cache"]))
    if options[1] != "1":
        options += rng.choice(([], ["--parallel-reads"]))
    options += rng.choice(([], ["--cache-bytes", "0"]))
    return dict(layout=rng.choice(("raid10", "raid10", "raid5", "raid6", "raid0")), legs=rng.choice((1, 2)),
                unit=rng.choice((4, 64)), zone_mib=rng.choice((2, 4)) if fill else 16,
                log=rng.choice((4, 4, 8, 16)) << 20, zones=rng.choice((4, 6, 10)), fill=fill,
                bands=rng.choice((12, 14, 15)),  # of 16, so one to four are spare
                delay=rng.choice((0, 0, 300, 2000)), options=options)


def execute(binary, setup, events, name):
    """Run a trace or a generator. Return the failure (None if none), the events done and the counters."""
    with tempfile.TemporaryDirectory(prefix="shorafs-fuzz-") as tmp:
        run = None
        try:
            run = Run(binary, setup, Path(tmp))
            for event in events(run) if callable(events) else events:
                run.run(event)
            run.finish()
            return None, run.trace, run.count
        except Exception as e:  # every kind of failure must save its trace
            text = f"{type(e).__name__}: {e}"
            if run and run.daemon:
                text += "\n" + run.daemon.report()
            return text, run.trace if run else [], run.count if run else {}


def fuzz(binary, seed, steps, deadline, out, log_block, grouped):
    rng = Random(seed)
    setup = configure(rng)
    if grouped:
        setup.update(grouped=True, layout=("raid6", "raid10", "raid5")[seed % 3], unit=64, zone_mib=32,
                     log=512 << 20, zones=10, fill=False, delay=0, options=["--workers", "8"])
    setup["log_block"] = log_block or (512 if seed % 2 else 4096)

    def events(run):
        if grouped:
            yield dict(event="grouped", seed=seed)
            # Keep the suffix across native maintenance, mixed edits and
            # replay. Drain on close before the forced pressure pass.
            actions = ["collect", "repair", "scrub", "fold", "remount"]
            rng.shuffle(actions)
            # Detach can come at any point once the pressure test has
            # exercised the suffix. The next events use the new binding.
            actions.insert(rng.randrange(actions.index("fold") + 1, len(actions) + 1), "detach")
            for i, kind in enumerate(actions):
                path = f"/mixed-{i}"
                yield dict(event="batch", ops=[dict(op="create", path=path, mode=0o600)])
                yield dict(event="batch", ops=[dict(op="append", path=path, size=rng.choice([4, 16, 32])*PAGE,
                                                    seed=rng.getrandbits(32))])
                yield dict(event="batch", ops=[dict(op="truncate", path=path, size=rng.randrange(1, PAGE))])
                yield dict(event="batch", ops=[dict(op="rename", path=path, to=path+"-saved")])
                yield dict(event="batch", ops=[dict(op="unlink", path=path+"-saved")])
                yield dict(event="release")
                if kind == "fold":
                    yield dict(event="remount", mount=["--drain-log"])
                yield dict(event=kind, seed=seed, mount=rng.choice([[], ["--drain-log"]]))
            yield dict(event="batch", ops=[dict(op="unlink", path="/group")])
            yield dict(event="release")
        generator = Generator(rng, run)
        for _ in range(steps):
            if time.monotonic() > deadline:
                return
            yield generator.event()

    failure, trace, count = execute(binary, setup, events, seed)
    if failure:
        path = out / f"shorafs-fuzz-{seed}.json"
        path.write_text(json.dumps(dict(seed=seed, setup=setup, failure=failure, events=trace)))
        return seed, setup, f"{failure}\ntrace {path}", count
    return seed, setup, None, count


def reduce(binary, path, tries):
    """Drop ever smaller parts of a failing trace. Each part must fail again, twice if it depends on timing."""
    saved = json.loads(path.read_text())
    events, setup = saved["events"], saved["setup"]

    def fails(some):
        return any(execute(binary, setup, some, 0)[0] for _ in range(tries))

    require(fails(events), "the trace does not fail again")
    size = max(1, len(events) // 2)
    while size:
        at = 0
        while at < len(events):
            some = events[:at] + events[at + size:]
            if some and fails(some):
                events = some
            else:
                at += size
        print(f"{len(events)} events left after parts of {size}", flush=True)
        size //= 2
    failure = next(f for f in (execute(binary, setup, events, 0)[0] for _ in range(20)) if f)
    small = path.with_suffix(".small.json")
    small.write_text(json.dumps(dict(saved, failure=failure, events=events), indent=1))
    print(failure, "\nreduced trace", small)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--grouped", action="store_true", help="start with two random groups and a kill")
    parser.add_argument("--runs", type=int, default=6)
    parser.add_argument("--log-block", type=int, choices=(512, 4096), help="default alternates by seed")
    parser.add_argument("--steps", type=int, default=400)
    parser.add_argument("--jobs", type=int, default=3)
    parser.add_argument("--seconds", type=float, default=45, help="time limit of all runs")
    parser.add_argument("--out", type=Path, default=Path(tempfile.gettempdir()), help="directory for failing traces")
    parser.add_argument("--replay", type=Path)
    parser.add_argument("--reduce", type=Path)
    parser.add_argument("--tries", type=int, default=2, help="runs per part while reducing")
    args = parser.parse_args()
    signal.signal(signal.SIGPIPE, signal.SIG_IGN)
    binary = args.bindir.resolve()
    if args.reduce:
        return reduce(binary, args.reduce, args.tries)
    if args.replay:
        saved = json.loads(args.replay.read_text())
        failure, _, count = execute(binary, saved["setup"], saved["events"], 0)
        print(failure or f"PASS {count}")
        return sys.exit(bool(failure))
    deadline = time.monotonic() + args.seconds
    total, failed, done = {}, 0, 0
    blocks = set()
    with ThreadPoolExecutor(args.jobs) as pool:
        jobs = [pool.submit(lambda s: time.monotonic() < deadline and fuzz(
            binary, s, args.steps, deadline, args.out, args.log_block, args.grouped), s)
                for s in range(args.seed, args.seed + args.runs)]
        for job in as_completed(jobs):
            if not job.result():
                continue
            seed, setup, failure, count = job.result()
            done += 1
            blocks.add(setup["log_block"])
            for key, value in count.items():
                total[key] = max(total.get(key, 0), value) if key == "fullest" else total.get(key, 0) + value
            if failure:
                failed += 1
                print(f"FAIL seed {seed} {setup}\n{failure}", flush=True)
    print("FAIL" if failed else "PASS", f"{done} runs, {failed} failed, log blocks {sorted(blocks)},", total, flush=True)
    sys.exit(bool(failed))


if __name__ == "__main__":
    main()
