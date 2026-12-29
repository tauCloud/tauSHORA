#!/usr/bin/env python3
"""Run a Git workload on disposable Format 3 or 4 file members or in a local directory."""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, suppress
import errno
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time

from shorafs import bind_log, format_option


MIB = 1 << 20
SEED = 0x53484F52
REF_LOCK = re.compile(r"(?:packed-refs|refs/[^'\n]+)\.lock'?: File exists"
                      r"|cannot lock ref 'refs/[^']+': is at [0-9a-f]+ but expected [0-9a-f]+")


def require(ok, what):
    if not ok:
        raise RuntimeError(what)


class Commands:
    def __init__(self, log, counts):
        self.log = log
        log.mkdir(parents=True, exist_ok=True)
        self.counts = counts
        self.lock = threading.Lock()
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        self.env.update(LC_ALL="C", GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_SYSTEM=os.devnull,
                        GIT_ALLOW_PROTOCOL="file", GIT_TERMINAL_PROMPT="0",
                        GIT_AUTHOR_NAME="Test Author", GIT_AUTHOR_EMAIL="author@example.invalid",
                        GIT_COMMITTER_NAME="Test Committer", GIT_COMMITTER_EMAIL="committer@example.invalid")

    def record(self, row):
        line = json.dumps(row)
        with self.lock, (self.log / "commands.jsonl").open("a") as out:
            print(line, file=out)
            self.counts["commands"] += 1
            if row["exit_code"] != 0:
                self.counts["failures"] += 1
                print(line, file=sys.stderr)
            if row.get("retry"):
                self.counts["retries"] += 1

    def start(self, command, **options):
        try:
            return subprocess.Popen(command, env=self.env, **options)
        except OSError as error:
            self.record(dict(command=list(map(str, command)), exit_code=None, stderr=str(error)))
            raise

    def __call__(self, *args, race=False, observe=False):
        command = list(map(str, args))
        for attempt in range(3):
            # A file transport can leave receive-pack or upload-pack running
            # if only the client is stopped on timeout.
            proc = self.start(command, start_new_session=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True, errors="replace")
            try:
                stdout, stderr = proc.communicate(timeout=180)
            except BaseException:
                with suppress(ProcessLookupError):
                    os.killpg(proc.pid, signal.SIGKILL)
                stdout, stderr = proc.communicate(timeout=20)
                self.record(dict(command=command, exit_code=proc.returncode, stderr=stderr, interrupted=True))
                raise
            retry = race and proc.returncode > 0 and attempt < 2 and bool(REF_LOCK.search(stderr))
            self.record(dict(command=command, exit_code=proc.returncode, stdout=stdout, stderr=stderr, retry=retry))
            if not retry:
                require(observe or proc.returncode == 0, f"{command} exited {proc.returncode}: {stderr}{stdout}")
                return subprocess.CompletedProcess(command, proc.returncode, stdout, stderr)
            time.sleep(.1 * (attempt + 1))

    def git(self, directory, *args, **options):
        return self("git", "-c", "gc.auto=0", "-c", "maintenance.auto=false", "-C", directory, *args, **options)


def format_members(cmd, args, root):
    members = [root / f"disk-{i}" for i in range(4)]
    for member in members:
        cmd(args.shora, "native-member-create", member, "4", "44", "64", "4096")
    cmd(args.shora, "native-array-create", args.layout, "git", "40", "--format", "9",
        "--stripe-unit-kib", "64", *members)
    cmd(args.shora, "native-volume-create", "files", "40", *members)
    cmd(args.shorafs, "mkfs", "files", "--format", args.format, "--metadata-pages", "1024", *members)
    args.write_log = bind_log(args.shora, members, args.format, args.logged)
    return members


@contextmanager
def mounted(cmd, args, point, members, phase, crash=False):
    if args.baseline:
        yield
        return

    def unmount(lazy):
        if os.geteuid():
            cmd("fusermount3", "-uz" if lazy else "-u", point)
        else:
            cmd("umount", *(["-l"] if lazy else []), point)

    flags = ["--stage", point.parent / f"stage-{phase}", str(16 * MIB)] if args.stage else []
    command = [args.shorafs, "mount", "files", point, *args.write_log, *flags, *members]
    with (cmd.log / f"daemon-{phase}.log").open("a+") as log:
        offset = log.tell()
        daemon = cmd.start(command, stdout=log, stderr=log)
        ready = killed = detached = False
        try:
            deadline = time.monotonic() + 180
            while not point.is_mount():
                require(daemon.poll() is None and time.monotonic() < deadline, "mount failed or timed out")
                time.sleep(.1)
            ready = True
            os.listdir(point)
            cmd.counts["mounts"] += 1
            yield
            if crash:
                daemon.kill()
                require(daemon.wait(timeout=30) == -signal.SIGKILL, "daemon did not stop abruptly")
                killed = True
                cmd.counts["kills"] += 1
        finally:
            try:
                # stat can fail on a disconnected FUSE mount. Remember that
                # it was mounted even after the daemon has been reaped.
                if ready or point.is_mount():
                    unmount(killed)
                    detached = True
                    daemon.wait(timeout=120)
            finally:
                if daemon.poll() is None:
                    daemon.kill()
                    daemon.wait(timeout=20)
                if ready and not detached:
                    unmount(True)
                if daemon.returncode != (-signal.SIGKILL if killed else 0):
                    log.seek(offset)
                    output = log.read()
                    cmd.record(dict(command=list(map(str, command)), exit_code=daemon.returncode, stderr=output))
                    raise RuntimeError(f"mount exited {daemon.returncode}: {output}")
    report = cmd(args.shorafs, "check", "files", *args.write_log, *members)
    require(f"format={args.format}" in report.stdout, "wrong format")
    cmd.counts["checks"] += 1


def fsync_tree(repo, counts):
    def sync(path, flags):
        fd = os.open(path, os.O_RDONLY | flags)
        try:
            os.fsync(fd)
            counts["fsyncs"] += 1
        finally:
            os.close(fd)

    def visit(directory):
        for path in directory.iterdir():
            if path.is_dir():
                visit(path)
            else:
                sync(path, 0)
        sync(directory, os.O_DIRECTORY)

    visit(repo)
    sync(repo.parent, os.O_DIRECTORY)


def hashes(tree):
    result = {}
    for path in tree.iterdir():
        if path.name == ".git":
            continue
        result[path.name] = hashes(path) if path.is_dir() else hashlib.sha256(path.read_bytes()).hexdigest()
    return result


def local_clones(cmd, repo, baseline):
    if not baseline:
        try:
            os.link(repo / "HEAD", repo / "link-probe")
        except OSError as exc:
            require(exc.errno == errno.EPERM, f"expected EPERM from link: {exc}")
        else:
            raise RuntimeError("hard link succeeded on shoraFS")

    # These two temporary destinations must be on the same filesystem
    # as the source so that EXDEV cannot mask the link callback.
    objects = repo / "objects"
    files = [p.relative_to(objects) for p in objects.glob("*/*") if p.is_file() and p.parent.name != "info"]
    require(files, "no objects to copy")
    for flags in ([], ["--no-hardlinks"]):
        with tempfile.TemporaryDirectory(dir=repo.parent) as tmp:
            dest = Path(tmp)
            cmd.git(repo.parent, "clone", *flags, repo, dest)
            cmd.git(dest, "fsck", "--full")
            shared = sum((objects / p).samefile(dest / ".git" / "objects" / p) for p in files)
            require((baseline and not flags) or shared == 0, f"clone shared {shared} object files")
            cmd.counts["local_clones"] += 1
            cmd.counts["shared_object_files"] += shared


def run(args, root, local, summary):
    counts = summary["counts"]
    cmd = Commands(args.log or local / "log", counts)
    git = cmd.git
    summary["git"] = git(local, "--version").stdout.strip()
    point = root / "mount"
    point.mkdir()
    members = [] if args.baseline else format_members(cmd, args, root)
    repo = point / "remote.git"
    url = repo.as_uri()
    source = local / "source"
    sources = {"main": source}
    expected = {}
    rng = random.Random(SEED)

    def commit(tree, message):
        (tree / "message").write_text(message + "\n")
        git(tree, "add", "-A")
        git(tree, "commit", "-m", message)
        return git(tree, "rev-parse", "HEAD").stdout.strip()

    def push(branch, oid, race=False, unsynced=False):
        ref = f"refs/heads/{branch}"
        flags = ["--receive-pack=git -c core.fsync=none receive-pack"] if unsynced else []
        git(sources[branch], "push", *flags, url, f"{oid}:{ref}", race=race)
        with cmd.lock, (cmd.log / "updates.jsonl").open("a") as out:
            expected[ref] = oid
            print(json.dumps(dict(ref=ref, oid=oid)), file=out)
            counts["pushes"] += 1

    def verify(observe=False):
        refs = git(repo, "for-each-ref", "--format=%(refname) %(objectname)", observe=observe)
        fsck = git(repo, "fsck", "--full", observe=observe)
        counts["bare_fscks"] += 1
        wanted = sorted(f"{ref} {oid}" for ref, oid in expected.items())
        actual = sorted(refs.stdout.splitlines())
        if observe:
            summary["unsynced"] = dict(expected=wanted, observed=actual,
                                       refs_match=refs.returncode == 0 and actual == wanted,
                                       refs_exit=refs.returncode, fsck_exit=fsck.returncode,
                                       diagnostics=refs.stderr + fsck.stdout + fsck.stderr)
        else:
            require(actual == wanted, f"refs differ: expected {wanted}, got {actual}")

    def concurrent_round(pool, operation):
        tips = {}
        for branch in ("left", "right"):
            tips[branch] = commit(sources[branch], f"{operation[0]} on {branch}")
        start = threading.Barrier(3, timeout=30)

        def client(branch):
            start.wait()
            push(branch, tips[branch], race=True)
            git(sources[branch], "fetch", "origin", race=True)

        tasks = [pool.submit(client, branch) for branch in tips]
        start.wait()
        git(repo, *operation, race=True)
        for task in tasks:
            task.result()
        counts["fetches"] += len(tasks)
        verify()
        counts["concurrent_rounds"] += 1

    def replace_refs():
        old = commit(source, "loose main")
        push("main", old)
        git(repo, "pack-refs", "--all", "--no-prune")
        verify()
        new = commit(source, "replace main")
        loose, packed = repo / "refs/heads/main", repo / "packed-refs"
        with loose.open("rb", buffering=0) as loose_fd, packed.open("rb", buffering=0) as packed_fd:
            old_loose, old_packed = loose_fd.read(), packed_fd.read()
            require(old_loose == f"{old}\n".encode() and f"{old} refs/heads/main".encode() in old_packed.splitlines(),
                    "wrong loose or packed ref before push")
            push("main", new)
            require(loose.read_bytes() == f"{new}\n".encode(), "replacement loose ref not visible")
            git(repo, "pack-refs", "--all")
            require(not loose.exists() and f"{new} refs/heads/main".encode() in packed.read_bytes().splitlines(),
                    "replacement packed ref not visible")
            loose_fd.seek(0)
            packed_fd.seek(0)
            require(loose_fd.read() == old_loose, "open loose ref changed during replacement")
            require(packed_fd.read() == old_packed, "open packed-refs changed during replacement")
            verify()
        counts["held_refs"] += 2

    def recovered(phase):
        verify()
        clone = local / phase
        git(local, "clone", url, clone)
        for branch, tree in sources.items():
            if branch != "main":
                git(clone, "checkout", "--detach", f"refs/remotes/origin/{branch}")
            oid = git(clone, "rev-parse", "HEAD").stdout.strip()
            require(oid == expected[f"refs/heads/{branch}"], f"{phase}: wrong tip for {branch}")
            require(hashes(clone) == hashes(tree), f"{phase}: content mismatch on {branch}")
            counts["trees_compared"] += 1
        counts["fresh_clones"] += 1

    with mounted(cmd, args, point, members, "initial"):
        git(point, "init", "--bare", "-b", "main", repo)
        # A transport helper can discard the caller's command-line config.
        git(repo, "config", "gc.auto", "0")
        git(repo, "config", "maintenance.auto", "false")
        git(local, "init", "-b", "main", source)
        small = source / "small"
        small.mkdir()
        for i in range(args.rounds):
            for j in range(16):
                (small / f"file-{j}").write_bytes(rng.randbytes(128 + j * 97))
            (source / f"blob-{i}").write_bytes(rng.randbytes(3 * MIB))
            push("main", commit(source, f"serial {i}"))
            verify()
            counts["serial_rounds"] += 1

        for branch in ("left", "right"):
            sources[branch] = local / branch
            git(local, "clone", url, sources[branch])
            git(sources[branch], "checkout", "-b", branch)
        with ThreadPoolExecutor(2) as pool:
            concurrent_round(pool, ("repack", "-ad"))
            concurrent_round(pool, ("gc",))
        replace_refs()
        local_clones(cmd, repo, args.baseline)
        fsync_tree(repo, counts)

    with mounted(cmd, args, point, members, "clean", crash=True):
        recovered("after-clean")
        push("main", commit(source, "before synced kill"))
        verify()
        fsync_tree(repo, counts)

    with mounted(cmd, args, point, members, "synced", crash=True):
        recovered("after-sync")
        push("main", commit(source, "before unsynced kill"), unsynced=True)

    with mounted(cmd, args, point, members, "unsynced"):
        verify(observe=not args.baseline)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("shora", type=Path, nargs="?")
    parser.add_argument("shorafs", type=Path, nargs="?")
    parser.add_argument("--layout", choices=("raid0", "raid10", "raid5", "raid6"), default="raid10")
    parser.add_argument("--stage", action="store_true", help="use a fresh 16 MiB staging file per mount")
    parser.add_argument("--rounds", type=int, default=3, help="number of serial pushes")
    parser.add_argument("--log", type=Path, metavar="DIR", help="retain command, update and daemon logs")
    parser.add_argument("--baseline", action="store_true", help="use a local directory without mounting")
    format_option(parser)
    args = parser.parse_args()
    if args.logged and (args.stage or args.baseline):
        parser.error("--logged requires a mount without --stage")
    if not args.baseline:
        if not (args.shora and args.shorafs):
            parser.error("supply paths to shora and shorafs or use --baseline")
        args.shora = args.shora.resolve()
        args.shorafs = args.shorafs.resolve()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    summary = dict(kernel=platform.release(), git=None, layout=args.layout, format=args.format,
                   options=dict(baseline=args.baseline, stage=args.stage, logged=args.logged, rounds=args.rounds, seed=SEED),
                   counts=Counter(failures=0, retries=0, mounts=0, kills=0, checks=0), passed=False)
    try:
        with tempfile.TemporaryDirectory(prefix="shorafs-git-") as root, \
                tempfile.TemporaryDirectory(prefix="git-clients-") as local:
            run(args, Path(root).resolve(), Path(local).resolve(), summary)
        summary["passed"] = True
    finally:
        print(json.dumps(summary))
