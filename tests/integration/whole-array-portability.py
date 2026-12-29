#!/usr/bin/env python3
"""Move disposable shoraFS arrays across independent hosts using member files alone."""
import argparse
from contextlib import contextmanager, ExitStack
import errno
import fcntl
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import tempfile
import time


LAYOUTS = ("raid0", "raid10", "raid5", "raid6")
ORDER = (2, 0, 3, 1)
NO_CACHE = ("--no-stripe-cache", "--cache-bytes", "0")
FAR = 2**32 + 4094
PATCH = b"staged-overwrite"
SECOND = b"destination-commit"
TIMES = (1_670_000_000_123_456_789, 1_680_000_000_012_345_678)


def require(ok, what):
    if not ok:
        raise RuntimeError(what)


def run(*args, reject=None):
    result = subprocess.run(args, capture_output=True, text=True, timeout=60)
    if reject:
        require(result.returncode > 0 and reject in result.stderr,
                f"{args[1]} expected {reject!r}, got {result.returncode} {result.stderr}")
    else:
        require(result.returncode == 0, f"{args[1]} failed: {result.stderr}")
    return result.stdout


def sync_path(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


@contextmanager
def mounted(fs, members, point, *options):
    stats = {}
    with tempfile.TemporaryFile(mode="w+t") as log:
        daemon = subprocess.Popen([fs, "mount", "files", point, *options, *members], stderr=log)
        try:
            for _ in range(300):
                if os.path.ismount(point):
                    break
                if daemon.poll() is not None:
                    log.seek(0)
                    raise RuntimeError("mount exited: " + log.read())
                time.sleep(.1)
            require(os.path.ismount(point), "mount timeout")
            try:
                yield stats
            finally:
                cmd = ["fusermount3", "-u", point] if os.geteuid() else ["umount", point]
                subprocess.run(cmd, check=True, timeout=30)
                status = daemon.wait(timeout=30)
                log.seek(0)
                lines = log.readlines()
                require(status == 0, f"unclean daemon exit {status}: {lines}")
                for line in lines:
                    if line.startswith("{"):
                        stats.update(json.loads(line))
        finally:
            if daemon.poll() is None:
                daemon.kill()
                daemon.wait()


def expected(layout, changed=False):
    data = bytearray(layout.encode() + bytes(range(256)) * 800)
    data[4094:4094 + len(PATCH)] = PATCH
    if changed:
        data[8191:8191 + len(SECOND)] = SECOND
    return data


def attributes(path):
    st = path.stat()
    return [st.st_ino, st.st_mode, st.st_uid, st.st_gid, st.st_size,
            st.st_atime_ns, st.st_mtime_ns, st.st_ctime_ns]


def members_at(directory, layout):
    return [directory / f"{layout}-{n}.member" for n in range(4)]


def create_array(cli, members, layout, v9):
    geometry = ("1", "12", "32", "4096") if v9 else ("1", "8", "16")
    options = ("--format", "9", "--stripe-unit-kib", "64") if v9 else ()
    for member in members:
        run(cli, "native-member-create", member, *geometry)
    run(cli, "native-array-create", layout, "portable", "5", *options, *members)


def prepare(cli, fs, transfer, root, layout, v3, stripe_stage, v9):
    members = [root / f"slot-{n}" for n in range(4)]
    create_array(cli, members, layout, v9)
    run(cli, "native-volume-create", "files", "3", *members)
    format_options = ("--format", "3") if v3 else ()
    run(fs, "mkfs", "files", *format_options, *members)
    point, tier, stage = root / "mount", root / "read-cache", root / "stage"
    stripe = root / "partial-stripes"
    stripe_options = ("--stripe-stage", stripe, "131072") if stripe_stage else ()
    point.mkdir()
    run(cli, "cache-file-create", tier, "64")
    directory = point / "nested"
    item = directory / "payload"
    with mounted(fs, members, point, "--pipeline-writes", "--stage", stage, "131072",
                 "--cache-bytes", "262144", "--tier", tier, "--tier-direct", *stripe_options) as stats:
        directory.mkdir()
        with item.open("x+b", buffering=0) as file:
            file.write(layout.encode() + bytes(range(256)) * 800)
            os.fsync(file.fileno())
            require(os.pwrite(file.fileno(), PATCH, 4094) == len(PATCH), "short staged patch")
            os.fsync(file.fileno())
        with (directory / "sparse").open("xb", buffering=0) as file:
            require(os.pwrite(file.fileno(), b"tail", FAR) == 4, "short sparse write")
            os.fsync(file.fileno())
        require(item.read_bytes() == expected(layout), "source bytes")
        pin = json.loads(run(fs, "cache", "pin", item))
        require(pin["pinned"] >= len(expected(layout)), "source pin")
        if v3:
            os.chmod(item, 0o640)
            if os.geteuid() == 0:
                os.chown(item, 12001, 12002)
                require(attributes(item)[2:4] == [12001, 12002], "ownership change lost")
            os.utime(item, ns=TIMES)
        sync_path(item)
        # Store the original inode and clock values inside the filesystem.
        # Payload and sparse content are always regenerated independently.
        (point / "attributes").write_text(json.dumps(attributes(item)))
        for path in (point / "attributes", directory, point):
            sync_path(path)
    require(stats.get("staged") and not stats["dirty"] and stats["tier_writes"], f"unused cache: {stats}")
    tier.unlink()
    stage.unlink()
    if stripe_stage:
        require(stats["stripe_staged_bytes"] > 0, "RAID staging never exercised")
        require(not stats["stripe_stage_errors"] and not stats["stripe_stage_corrupt"]
                and not stats["stripe_stage_used_bytes"] and stats["stripe_stage_peak_bytes"] <= 131072,
                f"RAID staging did not drain: {stats}")
        stripe.unlink()
        print(f"{layout} stripe_staged_bytes={stats['stripe_staged_bytes']} remaining=0", flush=True)
    with ExitStack() as stack:
        for member in members:
            fd = stack.enter_context(member.open("r+b"))
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        for member, dest in zip(members, members_at(transfer, layout)):
            shutil.copyfile(member, dest)
            sync_path(dest)
    sync_path(transfer)
    print(f"{layout} clean release, staged={stats['staged']} dirty=0 tier_writes={stats['tier_writes']}, "
          "only four member files exported", flush=True)


def verify_contents(point, layout, v3, changed):
    directory = point / "nested"
    name = "updated" if changed else "payload"
    item = directory / name
    require(set(os.listdir(point)) == {"nested", "attributes"}, "unexpected root entries")
    require(set(os.listdir(directory)) == {name, "sparse"}, "unexpected nested entries")
    before = json.loads((point / "attributes").read_text())
    after = attributes(item)
    require(after == before, f"inode attributes changed: {before} -> {after}")
    require(stat.S_ISREG(after[1]) and after[4] == len(expected(layout, changed)), "mode or size")
    if v3:
        require(stat.S_IMODE(after[1]) == 0o640 and after[7] > 0, "mode or ctime")
        if not changed:
            require(tuple(after[5:7]) == TIMES, "nanosecond times")
    require(item.read_bytes() == expected(layout, changed), "payload mismatch")
    with (directory / "sparse").open("rb", buffering=0) as file:
        require(os.fstat(file.fileno()).st_size == FAR + 4, "sparse size")
        require(os.pread(file.fileno(), 4100, FAR - 4096) == bytes(4096) + b"tail", "hole or tail")


def identical(source, copy):
    with source.open("rb") as a, copy.open("rb") as b:
        while True:
            chunk = a.read(1024 * 1024)
            if chunk != b.read(1024 * 1024):
                return False
            if not chunk:
                return True


def read_only(cli, fs, point, members, layout, v3, v9, changed=False):
    with ExitStack() as stack:
        # An O_RDWR assembly would fail its exclusive flock even when run as root.
        for member in members:
            file = stack.enter_context(member.open("rb"))
            fcntl.flock(file, fcntl.LOCK_SH | fcntl.LOCK_NB)
        state = json.loads(run(cli, "native-inspect", *members))
        require(state["format_version"] == (9 if v9 else 8) and state["layout"].lower() == layout,
                "unexpected native version or layout")
        require(state["redundancy_restored"] and state["maintenance"] is None, "unhealthy import")
        result = run(fs, "check", "files", *members)
        if v3:
            require("format=3" in result, "unexpected filesystem version")
        with mounted(fs, members, point, "--read-only", *NO_CACHE):
            require(os.statvfs(point).f_flag & os.ST_RDONLY, "writable mount")
            verify_contents(point, layout, v3, changed)
            try:
                (point / "forbidden").touch()
            except OSError as exc:
                require(exc.errno == errno.EROFS, f"expected EROFS: {exc}")
            else:
                raise RuntimeError("write accepted on read-only mount")


def reject_mixed(cli, fs, members, root, layout, v9):
    duplicate = root / "duplicate"
    foreign = [root / f"foreign-{n}" for n in range(4)]
    create_array(cli, foreign, layout, v9)
    # Two valid independent commits at the same generation and incarnation.
    fork = [root / f"fork-{n}" for n in range(4)]
    for member, clone in zip(members, fork):
        shutil.copyfile(member, clone)
    states = []
    for side, devices in (("left", members), ("right", fork)):
        run(cli, "native-volume-create", side, "1", *devices)
        state = json.loads(run(cli, "native-inspect", *devices))
        require({v["id"] for v in state["volumes"]} == {"files", side}, "fork not published")
        states.append(state["sequence"])
    require(states[0] == states[1], "unequal fork generations")
    # A duplicate must be current so a stale certificate cannot explain rejection.
    shutil.copyfile(members[0], duplicate)
    for invalid, reason in (
        ([*members[:3], duplicate], "invalid/duplicate device supplied"),
        ([*members[:3], foreign[-1]], "conflicting pool"),
        ([*members[:2], *fork[2:]], "conflicting certificates at same generation"),
    ):
        run(cli, "native-inspect", *invalid, reject=reason)
        run(fs, "check", "files", *invalid, reject=reason)
        run(cli, "native-volume-create", "unwanted", "1", *invalid, reject=reason)
    for devices in (members, fork):
        state = json.loads(run(cli, "native-inspect", *devices))
        require(state["sequence"] == states[0], "mixed set changed a valid history")
    print(f"{layout} rejected duplicate, foreign and divergent generation {states[0]}", flush=True)


def verify(cli, fs, transfer, root, layout, v3, stripe_stage, v9):
    originals = members_at(transfer, layout)
    members = [root / f"replacement-{n}" for n in range(4)]
    for member, index in zip(members, ORDER):
        shutil.copyfile(originals[index], member)
    point = root / "mount"
    point.mkdir()
    scratch = root / "forbidden-stage"
    incompatible = [("--stage", scratch, "131072"), ("--tier", scratch)]
    if stripe_stage:
        incompatible.append(("--stripe-stage", scratch, "131072"))
    for option in incompatible:
        # Keep the directory absent so a parser regression cannot leave a live mount.
        run(fs, "mount", "files", root / "absent", "--read-only", *option, *members,
            reject="read-only mount")
    require(not scratch.exists(), "read-only probe created scratch")
    read_only(cli, fs, point, members, layout, v3, v9)
    require(all(identical(originals[n], member) for member, n in zip(members, ORDER)), "read-only mutation")
    directory = point / "nested"
    with mounted(fs, members[::-1], point, *NO_CACHE):
        verify_contents(point, layout, v3, False)
        item = directory / "updated"
        (directory / "payload").rename(item)
        with item.open("r+b", buffering=0) as file:
            require(os.pwrite(file.fileno(), SECOND, 8191) == len(SECOND), "short destination patch")
            os.fsync(file.fileno())
        (point / "attributes").write_text(json.dumps(attributes(item)))
        for path in (point / "attributes", directory, point):
            sync_path(path)
    read_only(cli, fs, point, members[1:] + members[:1], layout, v3, v9, changed=True)
    print(f"{layout} read-only byte comparison, EROFS, cacheless update, fsync and remount passed", flush=True)
    reject_mixed(cli, fs, members, root, layout, v9)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("--phase", choices=("prepare", "verify", "both"), default="both")
    parser.add_argument("--transfer", type=Path, help="new export directory on prepare, read-only input on verify")
    parser.add_argument("--format3", action="store_true", help="exercise persistent ownership, mode and timestamps")
    parser.add_argument("--native-v9", action="store_true", help="use native v9 and 4 KiB member sectors")
    parser.add_argument("--stripe-stage", action="store_true", help="also discard the source's RAID staging file")
    args = parser.parse_args()
    if args.phase != "both" and not args.transfer:
        parser.error("--transfer is required across separate hosts")
    binaries = args.binaries.resolve(strict=True)
    print(f"native={9 if args.native_v9 else 8} format={3 if args.format3 else 2} "
          f"stripe_stage={int(args.stripe_stage)} order={ORDER}", flush=True)
    with tempfile.TemporaryDirectory(prefix="portable-") as temp:
        transfer = args.transfer.resolve() if args.transfer else Path(temp) / "media"
        for action in (prepare, verify):
            if args.phase not in ("both", action.__name__):
                continue
            if action == prepare:
                transfer.mkdir(mode=0o700)
            else:
                files = [file for layout in LAYOUTS for file in members_at(transfer, layout)]
                require(set(transfer.iterdir()) == set(files) and all(stat.S_ISREG(f.lstat().st_mode) for f in files),
                        "expected exactly sixteen regular member files")
            for layout in LAYOUTS:
                with tempfile.TemporaryDirectory(prefix=action.__name__ + "-") as workspace:
                    root = Path(workspace)
                    home = root / "home"
                    home.mkdir()
                    os.environ.update(HOME=str(home), XDG_CONFIG_HOME=str(home / ".config"),
                                      XDG_CACHE_HOME=str(home / ".cache"))
                    action(binaries / "shora", binaries / "shorafs", transfer, root, layout,
                           args.format3, args.stripe_stage, args.native_v9)
    print(f"whole-array portability {args.phase} passed on {os.uname().nodename}")


if __name__ == "__main__":
    main()
