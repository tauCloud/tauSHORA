#!/usr/bin/env python3
"""Check history and crash recovery on disposable members."""
import argparse
import errno
import hashlib
import json
import os
from pathlib import Path
import random
import runpy
import stat
from struct import pack, unpack_from
import subprocess
import threading
import time
import tempfile

from shorafs import mounted, require


def fixture(bindir, root):
    cli, fs = bindir / "shora", bindir / "shorafs"
    members = [root / f"disk-{i}" for i in range(4)]
    quiet = dict(check=True, stdout=subprocess.DEVNULL, timeout=240)
    for member in members:
        subprocess.run([cli, "native-member-create", member, "4", "16", "32", "4096"], **quiet)
    subprocess.run([cli, "native-array-create", "raid10", "versions", "8", "--format", "9", *members], **quiet)
    subprocess.run([cli, "native-volume-create", "files", "8", *members], **quiet)
    return fs, members


def sync(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def identity(path):
    st = path.stat()
    return st.st_ino, st.st_size, st.st_mode, st.st_mtime_ns, st.st_ctime_ns


def library(bindir, root):
    fs, members = fixture(bindir, root)
    helper = bindir / "shora_test_history"
    point = root / "mnt"
    point.mkdir()

    def image():
        def digest(path):
            with path.open("rb") as f:
                return hashlib.file_digest(f, "sha256").digest()
        return [digest(path) for path in members]

    subprocess.run([helper, "seed"], cwd=root, check=True, timeout=240)
    before = image()
    subprocess.run([helper, "verify"], cwd=root, check=True, timeout=240)
    subprocess.run([fs, "check", "files", *members[::-1]], check=True, timeout=240)
    state = json.loads(subprocess.check_output([bindir / "shora", "fs", "status", "files", *members], timeout=90))
    require(state["used_bytes"] == state["kept_history_bytes"] == 2 << 20 and not state["live_bytes"],
            "incorrect offline charge")
    scratch = root / "scratch"
    for flags in (["--read-only", "--bounded"], ["--pipeline-writes"], ["--batch-appends"],
                  ["--stage", scratch, "131072"], ["--stripe-stage", scratch, "131072"], ["--tier", scratch]):
        probe = subprocess.run([fs, "mount", "files", point, *flags, *members],
                               capture_output=True, timeout=30)
        require(probe.returncode and b"Format 4" in probe.stderr, probe.stderr)
        require(not point.is_mount() and not scratch.exists(), "unsupported options accepted")

    def offline(action, *args, fail=False):
        result = subprocess.run([fs, "history", action, "--offline", "files", *map(str, args), *members],
                                capture_output=True, timeout=240)
        require(bool(result.returncode) == fail, (action, result.stderr))
        return result.stderr if fail else result.stdout

    if os.geteuid():
        require(b"Operation not permitted" in offline("points", fail=True), "unprivileged offline access")
    else:
        first, second = map(json.loads, offline("points").splitlines())
        kept = json.loads(offline("keeps"))
        require(kept["point"] == first["id"] and kept["path_hex"] == b"/source".hex(), "wrong keep")
        require(json.loads(offline("list", first["id"], "/"))["name_hex"] == b"source".hex(), "old name")
        require(json.loads(offline("stat", second["id"], "/dest"))["size"] == 2 << 20, "size")
        require(json.loads(offline("missing", first["id"], "/source"))["complete"], "lost bytes")
        require(offline("read", second["id"], "/dest", (1 << 20) - 2, 4) == bytes([19, 7, 8, 19]), "slice")
        saved = root / "copy"
        offline("copy", f"keep:{kept['id']}", "/source", saved)
        offline("copy", second["id"], "/dest", saved, fail=True)
        require(saved.read_bytes() == bytes([19]) * (2 << 20), "copy or overwrite")
        for args in (("point",), ("keep", "now", "/"), ("release", kept["id"])):
            require(b"read-only" in offline(*args, fail=True), "offline mutation")

    require(image() == before, "read-only verification or refused mount changed media")
    print("PASS Format 4 keep and release, restart, read-only check and option refusals")


def exercise(bindir, root, version):
    fs, members = fixture(bindir, root)
    subprocess.run([fs, "mkfs", "files", "--format", str(version), *members], check=True, timeout=240)
    point = root / "mnt"
    point.mkdir()
    old, new = point / "before", point / "after"
    page = 4096
    original = b"".join(i.to_bytes(4, "little") * 1024 for i in range(2048))
    expected = bytearray(original)
    pipeline = ["--pipeline-writes"] if version == 3 else []
    with mounted(fs, members, point, *pipeline, "--cache-bytes", "0") as daemon:
        old.mkdir()
        path = old / "data"
        require(path.write_bytes(original) == len(original), "short fill")
        sync(path)
        offset = 1025 * page
        with path.open("r+b", buffering=0) as f:
            for value in (11, 22, 33):
                patch = bytes([value]) * page
                require(os.pwrite(f.fileno(), patch, offset) == page, "short overwrite")
                expected[offset:offset + page] = patch
            os.fsync(f.fileno())
            require(path.read_bytes() == expected, "middle overwrite damaged live edges")
            end = offset + page + 13
            os.ftruncate(f.fileno(), end)
            os.ftruncate(f.fileno(), len(original))
            expected[end:] = bytes(len(original) - end)
            os.fsync(f.fileno())
        path.chmod(0o640)
        old.rename(new)
        path = new / "data"
        before = identity(path)
        report = json.loads(subprocess.check_output([fs, "gc", path], timeout=240))
        require(report["resets"] and report["relocated"], "no live evacuation")
        require(identity(path) == before and path.read_bytes() == expected, "relocation changed live file")
        # Hold a replaced file and lose the daemon after
        # sync. The next mount must resolve the new occupant of its name.
        target = new / "saved"
        target.write_bytes(b"prior")
        with target.open("rb", buffering=0) as held:
            os.replace(path, target)
            require(held.read() == b"prior" and os.fstat(held.fileno()).st_nlink == 0, "wrong orphan")
            require(path.write_bytes(b"replacement") == 11, "short replacement")
            require(path.stat().st_ino != before[0], "reused inode")
            for entry in (path, target, new, point):
                sync(entry)
            durable = identity(target)
            daemon.kill()
            require(daemon.wait(timeout=10) == -9, "writer did not exit")
    subprocess.run([fs, "check", "files", *members], check=True, timeout=240)
    bounded = ["--bounded"] if version == 3 else []
    for options in (["--read-only", *bounded], []):
        with mounted(fs, members[::-1], point, *options):
            require(not old.exists() and sorted(os.listdir(new)) == ["data", "saved"], "stale name")
            require(identity(target) == durable and target.read_bytes() == expected, "wrong recovered version")
            require(path.read_bytes() == b"replacement", "wrong replacement")
    # Repeat the clipped-page case without a volatile append window.
    with mounted(fs, members, point):
        with target.open("r+b", buffering=0) as held:
            target.unlink()
            require(os.fstat(held.fileno()).st_nlink == 0, "linked orphan")
            marker = b"x" * page
            require(os.pwrite(held.fileno(), marker, 0) == page, "short orphan write")
            os.ftruncate(held.fileno(), 17)
            os.ftruncate(held.fileno(), page)
            os.fsync(held.fileno())
            require(held.read() == marker[:17] + bytes(page - 17), "stale bytes after growth")
        sync(new)
    # Reopen before measuring so a late orphan release cannot change
    # the free block count during collection.
    with mounted(fs, members, point):
        churn = new / "churn"
        churn.write_bytes(original)
        sync(churn)
        baseline = os.statvfs(point).f_bfree
        for value in (91, 92):
            with churn.open("r+b", buffering=0) as f:
                block = bytes([value]) * page
                require(os.pwrite(f.fileno(), block, page) == page, "short GC overwrite")
                os.fsync(f.fileno())
            subprocess.run([fs, "gc", churn], check=True, timeout=240)
            require(os.statvfs(point).f_bfree == baseline, "GC charged displaced pages")
        sync(new)
    with mounted(fs, members, point, "--read-only"):
        require(not target.exists() and path.read_bytes() == b"replacement", "orphan reappeared")
        require(churn.read_bytes() == original[:page] + block + original[2 * page:], "GC changed live bytes")
    print(f"PASS Format {version} live edges, GC, clipped tail, rename, name reuse and cold recovery")


def pressure(zone, write, space, point, keep, read, release, missing, pin):
    """Use one whole zone for each generation so there is no fragmented tail."""
    original = b"a" * zone
    live = b"b" * zone
    write(0, original)
    cut = point()
    saved = keep(cut) if pin else None
    before = space()
    write(0, live)
    require(space() == before - (zone if pin else 0), "wrong keep charge")
    end = zone
    while end < 4 * zone:
        try:
            write(end, live)
        except OSError as exc:
            require(exc.errno == errno.ENOSPC, exc)
            break
        end += zone
    require(end == zone * (2 if pin else 3), f"unexpected full disk at {end} with zone {zone}")
    try:
        write(end, bytes(4096))
    except OSError as exc:
        require(exc.errno == errno.ENOSPC, exc)
    else:
        raise RuntimeError("allocated the evacuation reserve")
    if pin:
        require(read(saved) == original, "full disk damaged a keep")
        release(saved)
        require(space() == before - zone, "did not free kept space")
        write(end, live)
    gaps = missing(cut)
    cursor = 0
    for gap in gaps:
        require(gap["first"] == cursor and "zone reset" in gap["reason"], gap)
        cursor = gap["end"]
    require(cursor == zone, f"expected loss of one zone, got {gaps}")


def small_volume(binary, root):
    fs = binary / "shorafs"
    cli = binary / "shora"
    members = [root / f"member-{i}" for i in range(4)]
    quiet = dict(check=True, stdout=subprocess.DEVNULL, timeout=60)
    for member in members:
        subprocess.run([cli, "native-member-create", member, "1", "8", "16", "4096"], **quiet)
    subprocess.run([cli, "native-array-create", "raid10", "full", "5", "--format", "9", *members], **quiet)
    subprocess.run([cli, "native-volume-create", "files", "4", *members], **quiet)
    subprocess.run([fs, "mkfs", "files", "--format", "4", *members], **quiet)
    return fs, members


def dispatch_test(bindir, root):
    # Exercise libfuse with synthetic request headers, including the caller UID.
    transport = runpy.run_path(str(Path(__file__).with_name("shorafs-kernel-cache.py")))
    dispatch = transport["dispatch"]
    fs, members = fixture(bindir, root)
    subprocess.run([fs, "mkfs", "files", "--format", "4", "--history-seconds", "1", *members], check=True)
    daemon = bindir / "shorafs_dispatch"

    def start(send):
        transport["initialize"](send, 1 << 11)
        directory = unpack_from("Q", send(27, 1, pack("II", os.O_RDONLY | os.O_DIRECTORY, 0)))[0]

        def history(op, ident=0, path=b"", kept=False, length=0, error=0, uid=0, offset=0, incomplete=False):
            payload = bytearray()
            token = 0
            while True:
                msg = pack("IIQQQQII", op, kept, ident, offset, length, token, len(path), 0) + path.ljust(12288, b"\0")
                cmd = (3 << 30) | (len(msg) << 16) | 0x53b6
                packet = pack("QIIQII", directory, 16, cmd, 0, len(msg), len(msg)) + msg
                reply = send(39, 1, packet, error, uid=uid)
                if error:
                    return
                require(reply[:16] == bytes(16), "ioctl result")
                token, n, failed = unpack_from("QII", reply, 48)
                require(bool(failed) == (incomplete and not payload), "wrong history failure status")
                payload.extend(reply[64:64+n])
                if not token:
                    return bytes(payload) if op == 4 else list(map(json.loads, payload.splitlines()))
                op = 9
        return history

    def free():
        return unpack_from("Q", send(17, 1), 8)[0]

    create = pack("IIII", os.O_RDWR, stat.S_IFREG | 0o600, 0, 0)
    with dispatch(daemon, members, crash=True) as send:
        history = start(send)
        file = send(35, 1, create + b"f\0", uid=1000)
        ino, fh = unpack_from("Q", file)[0], unpack_from("Q", file, 128)[0]

        def write(value):
            send(16, ino, pack("QQIIQII", fh, 0, 4096, 0, 0, os.O_RDWR, 0) + value * 4096)

        write(b"a")
        for action in range(10):
            history(action, 1, b"/f", uid=1000, error=errno.EPERM)
        for _ in range(60):
            points = history(0)
            if points:
                break
            time.sleep(.05)
        require(len(points) == 1, "missing automatic sample")
        time.sleep(1.4)
        require(history(0) == points, "sampled unchanged files")
        first = points[0]["id"]
        history(6, first, b"/", error=errno.EINVAL)
        held, = history(6, first, b"/f")
        baseline = free()
        write(b"b")
        require(free() == baseline - 1, "statfs omitted kept page")
        second = history(1)[0]["id"]
        live, = history(6, 0, b"/f")
        write(b"c")
        send(10, 1, b"f\0")
        write(b"d")
        require(history(4, first, b"/f", length=4096) == b"a" * 4096, "lost old file")
        require(history(4, live["id"], b"/f", True, 4096) == b"b" * 4096, "lost live keep")
        require(history(3, second, b"/f")[0]["uid"] == 1000, "historical owner")
        require(history(5, second, b"/f")[0]["complete"], "unexpected gap")
        history(8, held["id"])
        history(4, held["id"], b"/f", True, 1, errno.ESTALE)
        require(free() == baseline - 1, "wrong release charge")
        folder = unpack_from("Q", send(9, 1, pack("II", 0o700, 0) + b"dir\0"))[0]
        for i in range(80):
            send(35, folder, create + f"long-name-{i}\0".encode())
        tree, = history(6, 0, b"/dir")
        require(tree["directory"] and tree["path_hex"] == b"/dir".hex(), "wrong keep scope")
        send(10, folder, b"long-name-0\0")
        last = history(1)[0]["id"]
        require(len(history(2, last, b"/dir")) == 79, "short multi-packet listing")
        # A second long report replaces the first, whose token then expires.
        def part(op, token, error=0):
            msg = pack("IIQQQQII", op, 0, last, 0, 0, token, 4, 0) + b"/dir".ljust(12288, b"\0")
            packet = pack("QIIQII", 0, 16, (3 << 30) | (len(msg) << 16) | 0x53b6, 0, len(msg), len(msg)) + msg
            reply = send(39, 1, packet, error, uid=0)
            return 0 if error else unpack_from("Q", reply, 48)[0]
        old, new = part(2, 0), part(2, 0)
        require(old and new and old != new, "reused report token")
        part(9, old, errno.ESTALE)
        part(9, new)
    # The read-only session below samples one keep. Check every retained run.
    subprocess.run([fs, "check", "files", *members], check=True, timeout=240)
    with dispatch(daemon, members, "--read-only") as send:
        history = start(send)
        require(history(7) == [live, tree] and history(0)[-1]["id"] == last, "lost acknowledged history")
        require(len(history(2, tree["id"], b"/dir", True)) == 80, "kept membership changed")
        require(history(4, live["id"], b"/f", True, 4096) == b"b" * 4096, "wrong kept data")
        for action in (1, 6, 8):
            history(action, live["id"], b"/f", error=errno.EROFS)
    with dispatch(daemon, members) as send:
        history = start(send)
        final = history(1)[0]
        send(35, 1, create + b"after-cut\0")
        send(38, 0)  # DESTROY, then leave the transport open for another interval.
        time.sleep(1.4)
    subprocess.run([fs, "check", "files", *members], check=True, timeout=240)
    with dispatch(daemon, members, "--read-only") as send:
        require(start(send)(0)[-1] == final, "sampled during clean unmount")
    work = root / "clock"
    work.mkdir()
    fs, members = fixture(bindir, work)
    subprocess.run([bindir / "shora_test_history", "future"], cwd=work, check=True)
    with dispatch(daemon, members) as send:
        history = start(send)
        for _ in range(100):
            points = history(0)
            if len(points) == 2:
                break
            time.sleep(.05)
        require(len(points) == 2 and points[1]["time_ns"] < points[0]["time_ns"], "a clock rollback stopped the timer")
    print("PASS history dispatch, UID, timer, space, release, pagination, SIGKILL and DESTROY")

    for pin in (False, True):
        work = root / f"pressure-{pin}"
        work.mkdir()
        fs, members = small_volume(bindir, work)
        with dispatch(daemon, members) as send:
            history = start(send)
            file = send(35, 1, create + b"f\0")
            ino, fh = unpack_from("Q", file)[0], unpack_from("Q", file, 128)[0]

            def fill(offset, data):
                for i in range(0, len(data), 65536):
                    block = data[i:i+65536]
                    msg = pack("QQIIQII", fh, offset+i, len(block), 0, 0, os.O_RDWR, 0) + block
                    result = send(16, ino, msg, error=None)
                    if result:
                        raise OSError(-result, os.strerror(-result))

            zone = unpack_from("Q", send(17, 1))[0] * 4096 // 4
            pressure(zone, fill, lambda: free() * 4096, lambda: history(1)[0]["id"],
                     lambda cut: history(6, cut, b"/f")[0]["id"],
                     lambda saved: b"".join(history(4, saved, b"/f", True, min(12288, zone-i), offset=i)
                                             for i in range(0, zone, 12288)),
                     lambda saved: history(8, saved), lambda cut: history(5, cut, b"/f"), pin)
            cut = history(0)[0]["id"]
            history(4, cut, b"/f", length=1, error=errno.EIO)
            require(history(6, cut, b"/f", incomplete=True) == history(5, cut, b"/f"), "partial promotion")
        subprocess.run([fs, "check", "files", *members], check=True)
        print(f"PASS full disk and reset, keep={pin}")


def command(fs, mount, action, *args, fail=False):
    result = subprocess.run([fs, "history", action, mount, *map(str, args)], capture_output=True, timeout=90)
    require(bool(result.returncode) == fail, (action, args, result.stderr))
    if fail:
        return result.stderr
    if action == "read":
        return result.stdout
    return list(map(json.loads, result.stdout.splitlines()))


def mounted_pressure(binary, root, pin):
    fs, members = small_volume(binary, root)
    mount = root / "mnt"
    mount.mkdir()
    target = mount / "f"

    def history(*args, **kwargs):
        return command(fs, mount, *args, **kwargs)

    def free():
        info = os.statvfs(mount)
        return info.f_bfree * info.f_frsize

    with mounted(fs, members, mount):
        info = os.statvfs(mount)
        zone = info.f_blocks * info.f_frsize // 4
        with target.open("xb", buffering=0) as f:
            def write(offset, data):
                # The kernel splits larger requests inside a page when the
                # buffer is unaligned. Rewriting that page needs space.
                for i in range(0, len(data), 65536):
                    block = data[i:i + 65536]
                    require(os.pwrite(f.fileno(), block, offset + i) == len(block), "short write before reserve")

            pressure(zone, write, free, lambda: history("point")[0]["id"],
                     lambda cut: history("keep", cut, "/f")[0]["id"],
                     lambda saved: history("read", f"keep:{saved}", "/f", 0, zone),
                     lambda saved: history("release", saved), lambda cut: history("missing", cut, "/f"), pin)
            os.fsync(f.fileno())
        cut = history("points")[0]["id"]
        copy = root / "incomplete"
        for args in (("copy", cut, "/f", copy), ("read", cut, "/f", 0, 1), ("keep", cut, "/f")):
            message = history(*args, fail=True)
            require(b"lost bytes [0, " in message and b"zone reset" in message, message)
        require(not copy.exists() and not history("keeps"), "partial copy or partial keep")
    with mounted(fs, members, mount, "--read-only"):
        require(target.read_bytes() == b"b" * (3 * zone), "wrong full disk after restart")
    print(f"PASS mounted disk full and missing ranges, keep={pin}")


def mounted_history(binary, root):
    """Each reference image is made before the writes, without reading the mount.

    A point racing a write can select either side. Bracket each request
    with the number of completed writes and allow one write in flight.
    Recover and check even a last cut that committed but lost its reply.
    """
    fs, members = fixture(binary, root)
    subprocess.run([fs, "mkfs", "files", "--format", "4", *members], check=True)
    mount = root / "mnt"
    mount.mkdir()
    folder = mount / "dir"
    rng = random.Random(4949)
    expected = {}
    keeps = {}
    names = ("one", "two")

    def history(*args, **kwargs):
        return command(fs, mount, *args, **kwargs)

    def contents(version, files):
        entries = history("list", version, "/dir")
        require({bytes.fromhex(e["name_hex"]).decode() for e in entries} == set(files), "wrong membership")
        return {name: history("read", version, f"/dir/{name}", 0, 4096) for name in files}

    for trial in range(4):
        reference = [{name: rng.randbytes(4096) for name in names}]
        changes = []
        for _ in range(192):
            name = rng.choice(names)
            data = rng.randbytes(4096)
            reference.append({**reference[-1], name: data})
            changes.append((name, data))
        with mounted(fs, members, mount, "--workers", "4") as daemon:
            folder.mkdir(exist_ok=True)
            for name, data in reference[0].items():
                (folder / name).write_bytes(data)
            initial = history("point")[0]["id"]
            expected[initial] = reference[0]
            saved = history("keep", initial, "/dir")[0]["id"]
            keeps[saved] = reference[0]
            saved = history("keep", "now", "/dir/one")[0]["id"]
            keeps[saved] = {"one": reference[0]["one"]}
            history("keep", "now", "/", fail=True)
            copies = {}
            done = 0
            failures = []
            killed = threading.Event()

            def kill():
                killed.set()
                daemon.kill()

            def write():
                nonlocal done
                try:
                    for name, data in changes:
                        if killed.is_set():
                            return
                        require(os.pwrite(handles[name], data, 0) == len(data), "short overwrite")
                        done += 1
                        time.sleep(.002)
                except OSError as e:
                    if not killed.is_set():
                        failures.append(e)
                except Exception as e:
                    failures.append(e)

            with (folder / "one").open("r+b", buffering=0) as a, (folder / "two").open("r+b", buffering=0) as b:
                handles = {"one": a.fileno(), "two": b.fileno()}
                worker = threading.Thread(target=write)
                worker.start()
                # Require one acknowledged racing point before scheduling the cut.
                acknowledged = history("point")[0]["id"]
                copies[acknowledged] = (0, done + 1)
                timer = threading.Timer(rng.uniform(.06, .19), kill)
                timer.start()
                pending = None
                try:
                    while not killed.is_set():
                        pending = done
                        result = subprocess.run([fs, "history", "point", mount], capture_output=True, timeout=90)
                        if result.returncode:
                            require(killed.is_set(), result.stderr)
                            break
                        copies[json.loads(result.stdout)["id"]] = (pending, done + 1)
                        pending = None
                        time.sleep(.007)
                finally:
                    timer.join()
                    worker.join(timeout=10)
                require(not worker.is_alive() and not failures and done > 0, (failures, done))
                require(daemon.wait(timeout=10) == -9, "writer did not exit")
        subprocess.run([fs, "check", "files", *members], check=True, timeout=240)
        with mounted(fs, members[::-1], mount, "--read-only"):
            history("point", fail=True)
            points = [p["id"] for p in history("points")]
            require(set(expected) | set(copies) <= set(points), "lost acknowledged point")
            extra = set(points) - set(expected) - set(copies)
            if extra:
                require(pending is not None and extra == {points[-1]}, "unexpected point")
                copies[points[-1]] = (pending, done + 1)
            previous = 0
            for point in points:
                actual = contents(point, names)
                if point in copies:
                    low, high = copies[point]
                    # Only complete, ordered snapshots inside the request window qualify.
                    previous = reference.index(actual, max(low, previous), high + 1)
                    expected[point] = reference[previous]
                require(actual == expected[point], "changed historical contents")
            require({k["id"] for k in history("keeps")} == set(keeps), "lost keep")
            for saved, files in keeps.items():
                require(contents(f"keep:{saved}", files) == files, "wrong kept contents")
            copy = root / f"copy-{trial}"
            history("copy", initial, "/dir/one", copy)
            require(copy.read_bytes() == reference[0]["one"], "wrong copy")
        print(f"PASS SIGKILL {trial + 1}, {done} writes, {len(expected)} points and {len(keeps)} keeps")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--offline", action="store_true", help="skip FUSE mounts")
    parser.add_argument("--dispatch", action="store_true", help="run the libfuse pipe test only")
    args = parser.parse_args()
    binary = args.bindir.resolve()
    if not (args.dispatch or args.offline) and os.geteuid():
        parser.error("mounted history requires UID 0, use unshare --map-root-user --mount --propagation private")
    if args.dispatch:
        with tempfile.TemporaryDirectory(prefix="shorafs-dispatch-") as directory:
            dispatch_test(binary, Path(directory))
    else:
        with tempfile.TemporaryDirectory(prefix="shorafs-versions-") as directory:
            library(binary, Path(directory))
        if not args.offline:
            for version in (3, 4):
                with tempfile.TemporaryDirectory(prefix="shorafs-live-") as directory:
                    exercise(binary, Path(directory), version)
            with tempfile.TemporaryDirectory(prefix="shorafs-crash-") as directory:
                mounted_history(binary, Path(directory))
            for pin in (False, True):
                with tempfile.TemporaryDirectory(prefix="shorafs-full-") as directory:
                    mounted_pressure(binary, Path(directory), pin)
