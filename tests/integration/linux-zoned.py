#!/usr/bin/env python3
"""Disposable QEMU VM only: create memory-backed null_blk scratch, then remove it.
No pre-existing device path is accepted. This tests Linux ioctl/direct-I/O behavior,
not drive firmware, power-loss persistence, or host block devices.
"""
import argparse
from contextlib import contextmanager
import itertools
import json
import mmap
import os
from pathlib import Path
import subprocess
import tempfile
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("adapter_test", type=Path)
    parser.add_argument("--shorafs-only", type=Path, help="only run the mounted Linux member and staging matrix")
    parser.add_argument("--s6-sequence", nargs=4, metavar=("LAYOUT", "STACK", "MODE", "ROUND"),
                        help="use the S6 file sequence on four new memory-backed devices")
    parser.add_argument("--s6-stripe-reads", action="store_true",
                        help="also bracket each S6 phase with native stripe read counters")
    parser.add_argument("--ublk", type=Path, help="also exercise reserved export 31 through this VM daemon")
    parser.add_argument("--pool-block-budget-only", action="store_true",
                        help="exercise four-member RAID5 with the HC620 open-zone budget")
    parser.add_argument("--require-uring", action="store_true",
                        help="fail unless the adapter test drives its io_uring queue checks (RFC 0023 S1-10); "
                             "build the core with --uring=y and link both binaries with -luring")
    args = parser.parse_args()
    if args.s6_stripe_reads and not args.s6_sequence:
        parser.error("--s6-stripe-reads requires --s6-sequence")
    if args.s6_sequence and (not args.shorafs_only or args.ublk or args.require_uring):
        parser.error("--s6-sequence requires --shorafs-only without other adapters")
    if args.pool_block_budget_only and not args.ublk:
        parser.error("--pool-block-budget-only requires --ublk")
    binary, adapter = args.binary.resolve(strict=True), args.adapter_test.resolve(strict=True)
    daemon = args.ublk.resolve(strict=True) if args.ublk else None
    product = Path("/sys/class/dmi/id/product_name").read_text()
    if os.geteuid() != 0 or not Path("/etc/taushora-disposable-vm").exists() or not any(s in product for s in ("QEMU", "KVM", "Standard PC")):
        raise SystemExit("requires root inside the designated disposable QEMU VM")
    subprocess.run(["modprobe", "null_blk", "nr_devices=0"], check=True)
    base = Path("/sys/kernel/config/nullb")
    if not base.is_dir():
        subprocess.run(["mount", "-t", "configfs", "none", "/sys/kernel/config"], check=True)
    sequence = itertools.count()

    def run(*cmd):
        result = subprocess.run([str(binary), *map(str, cmd)], capture_output=True)
        if result.returncode:
            raise RuntimeError(f"{cmd[0]}: {result.stderr.decode(errors='replace')}")
        return result.stdout

    @contextmanager
    def scratch(sector, zones=10, limits=False, max_open=0, conventional=1, max_active=0):
        config = base / f"taushora-linux-{os.getpid()}-{next(sequence)}"
        config.mkdir()
        try:
            for name, value in {"memory_backed": 1, "blocksize": sector, "size": 8*(zones+conventional),
                                "zoned": 1, "zone_size": 8, "zone_capacity": 6, "zone_nr_conv": conventional,
                                "zone_max_open": 2 if limits else max_open,
                                "zone_max_active": 3 if limits else max_active,
                                "power": 1}.items():
                (config/name).write_text(str(value))
            candidates = [Path("/dev")/config.name, Path("/dev/nullb" + (config/"index").read_text().strip())]
            device = candidates[0]
            for _ in range(100):
                found = [p for p in candidates if p.is_block_device()]
                if found:
                    device = found[0]
                    break
                time.sleep(.02)
            if not device.is_block_device():
                raise RuntimeError("null_blk device did not appear")
            # A visible node can still be under udev's initial blkid flock.
            # Wait for discovery of this newly created scratch device; never
            # weaken the adapter's exclusive-open or writer-lock checks.
            subprocess.run(["udevadm", "settle", "--timeout=30"], check=True)
            yield config, device
        finally:
            (config/"power").write_text("0")
            config.rmdir()

    def kernel_io(mode, volume, members, offset, before, value, zone_limit=None):
        if daemon is None:
            return False
        subprocess.run(["modprobe", "ublk_drv"], check=True)
        device = Path("/dev/ublkb31")
        if device.exists() or Path("/dev/ublkc31").exists():
            raise RuntimeError("reserved export 31 already exists")
        with tempfile.TemporaryFile(mode="w+") as log:
            process = subprocess.Popen([str(daemon), "--disposable-vm", "31", mode, volume, *map(str, members)], stdout=log, stderr=subprocess.STDOUT)
            try:
                for _ in range(600):
                    log.seek(0)
                    if device.exists() and f"pid={process.pid}\n" in log.read():
                        break
                    if process.poll() is not None:
                        raise RuntimeError("Linux member export exited during startup")
                    time.sleep(.1)
                else:
                    raise RuntimeError("Linux member export startup timeout")
                if zone_limit is not None:
                    queue = Path("/sys/class/block") / device.name / "queue"
                    for attribute in ("max_open_zones", "max_active_zones"):
                        assert int((queue / attribute).read_text()) == zone_limit, attribute
                    sectors = int((queue / "chunk_sectors").read_text())
                    subprocess.run(["blkzone", "open", "-c", str(zone_limit), device], check=True)
                    extra = subprocess.run(["blkzone", "open", "-o", str(zone_limit * sectors),
                                            "-c", "1", device], capture_output=True)
                    if extra.returncode == 0:
                        raise AssertionError("an extra zone opened past the exported budget")
                    subprocess.run(["blkzone", "reset", device], check=True)
                fd = os.open(device, os.O_RDWR | os.O_DIRECT)
                try:
                    with mmap.mmap(-1, 4096) as buf:
                        view = memoryview(buf)[:len(before)]
                        try:
                            assert os.preadv(fd, [view], 0) == len(before)
                            assert bytes(view) == before
                        finally:
                            view.release()
                        buf[:len(value)] = value
                        view = memoryview(buf)[:len(value)]
                        try:
                            assert os.pwrite(fd, view, offset) == len(value)
                        finally:
                            view.release()
                        os.fsync(fd)
                finally:
                    os.close(fd)
                process.kill()
                process.wait(timeout=30)
            except BaseException:
                log.seek(0)
                print(log.read(), flush=True)
                raise
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait(timeout=30)
                for _ in range(300):
                    if not device.exists():
                        break
                    time.sleep(.1)
                else:
                    raise RuntimeError("Linux member export remained after daemon exit")
                # SIGKILL removes the block disk but can leave a DEAD control
                # object. Only this invocation's initially unused ID is ours;
                # the daemon additionally verifies DEAD state and ownership.
                control = Path("/dev/ublkc31")
                deadline = time.monotonic() + 10
                deleted = False
                while control.exists():
                    if time.monotonic() >= deadline:
                        raise TimeoutError("owned ublk 31 did not complete kernel teardown")
                    if not deleted:
                        result = subprocess.run([str(daemon), "--disposable-vm", "31", "--delete-dead"],
                                                capture_output=True, text=True)
                        deleted = result.returncode == 0
                        # The block node can disappear before GET_DEV_INFO reports DEAD.
                        # Keep the daemon's ownership, PID and state checks on every try.
                        if not deleted and control.exists() and result.stderr.strip() != (
                            "ublk lab: refusing to remove a live, initializing, quiesced or foreign device"
                        ):
                            result.check_returncode()
                    if control.exists():
                        time.sleep(.1)
        return True

    from contextlib import ExitStack
    if args.s6_sequence:
        import s6zoned
        s6zoned.capture(binary, args.shorafs_only.resolve(strict=True), scratch, *args.s6_sequence,
                        stripe_reads=args.s6_stripe_reads)
        return
    if args.shorafs_only:
        from concurrent.futures import ThreadPoolExecutor
        from shorafs import mounted, require
        fs = args.shorafs_only.resolve(strict=True)

        def close_policy(counts, deferred, automatic):
            require(counts["band_close_auto"] == int(automatic)
                    and counts.get("defer_band_close") == (1 if deferred else None)
                    and counts.get("immediate_band_close") == (None if deferred else 1),
                    "wrong member CLOSE policy")

        def device_sample(sample, previous=None):
            require(set(sample) == {"begin_ns", "inputs", "end_ns"} and
                    0 < sample["begin_ns"] <= sample["end_ns"] and len(sample["inputs"]) == 4,
                    "invalid member timing snapshot")
            if previous:
                require(sample["begin_ns"] >= previous["end_ns"], "member time moved backwards")
            for index, device in enumerate(sample["inputs"]):
                require(set(device) == {"data_read", "data_write", "data_fua", "metadata_read", "metadata_write",
                                        "metadata_fua", "flush", "zone_report", "zone_open", "zone_close",
                                        "zone_finish", "zone_reset"}, "missing Linux operation")
                for name, op in device.items():
                    require(set(op) == {"calls", "failures", "bytes", "failed_bytes", "total_ns", "max_ns"}
                            and all(type(n) is int and n >= 0 for n in op.values()), "invalid operation counters")
                    require(not op["failures"] and not op["failed_bytes"] and op["total_ns"] >= op["max_ns"]
                            and (op["calls"] or not any(op.values())), "failed or inconsistent Linux operation")
                    if previous:
                        old = previous["inputs"][index][name]
                        require(all(n >= old[k] for k, n in op.items()), "member counters moved backwards")
            return sample

        for layout, (version, fmt) in itertools.product(("raid0", "raid10", "raid5", "raid6"), ((8, 2), (9, 3))):
            with ExitStack() as stack, tempfile.TemporaryDirectory() as work:
                members = [stack.enter_context(scratch(4096, 12, max_open=8, max_active=8, conventional=4))[1]
                           for _ in range(4)]
                for device in members:
                    run("linux-member-create", "--confirm-empty", device)
                run("native-array-create", layout, "fs-test", 8, "--format", version, "--stripe-unit-kib", 64, *members)
                require(json.loads(run("native-inspect", *members))["format_version"] == version, "native version")
                run("native-volume-create", "files", 6, *members)
                subprocess.run([fs, "mkfs", "files", "--format", str(fmt), "--linux", *members], check=True)
                point = Path(work) / "mnt"
                point.mkdir()
                spool = Path(work) / "raid"
                staging = ["--stripe-stage", spool, "1048576"] if version == 9 else []
                stage = Path(work) / "dirty"
                tier = Path(work) / "clean"
                run("cache-file-create", tier, 128)
                close = ["--defer-band-close"]
                immediate = ["--no-defer-band-close"]
                pipeline = ["--pipeline-writes"]
                invalid = [close, close + ["--batch-appends"], close + pipeline + ["--read-only"],
                           close * 2 + pipeline, immediate * 2 + pipeline,
                           close + immediate + pipeline, immediate + close + pipeline]
                if version == 8:
                    invalid.append(close + pipeline)
                for flags in invalid:
                    rejected = subprocess.run([fs, "mount", "files", point, "--linux", *flags, *members],
                                              capture_output=True, timeout=15)
                    require(rejected.returncode == 1 and b"--defer-band-close" in rejected.stderr
                            and not point.is_mount(), "invalid deferred CLOSE accepted")
                for flags in (["--member-stats"], ["--linux", "--member-stats", "--member-stats"]):
                    bad = subprocess.run([fs, "mount", "files", point, *flags, *members],
                                         capture_output=True, timeout=15)
                    require(bad.returncode == 1 and b"--member-stats" in bad.stderr and
                            not point.is_mount(), "invalid member timing accepted")
                endpoint = Path(work) / "members"
                timing = ["--member-stats", "--admin", endpoint]
                file = point / "data"
                expected = bytearray(bytes(range(256)) * 2048)
                with mounted(fs, members, point, "--linux", *pipeline, "--stage", stage, "2097152",
                             "--tier", tier, "--tier-direct", "--pace-resets", *staging, *timing) as proc:
                    def snapshot():
                        return json.loads(run("fs", "admin", endpoint, "member-io"))

                    opening = device_sample(snapshot())
                    bad = subprocess.run([binary, "fs", "admin", endpoint, "member-io", "begin"],
                                         capture_output=True, timeout=15)
                    require(bad.returncode > 0 and b"member-io" in bad.stderr, "member reset accepted")
                    if version == 9:
                        expected.clear()
                        with file.open("wb", buffering=0) as output, mmap.mmap(-1, 1048576) as buf:
                            for i in range(3):
                                buf[:] = bytes([51 + i]) * len(buf)
                                require(output.write(buf) == len(buf), "short deferred-CLOSE append")
                                expected.extend(buf[:])
                            os.fsync(output.fileno())
                            if layout == "raid10":
                                synced = device_sample(snapshot(), opening)
                                for start, end in zip(opening["inputs"], synced["inputs"]):
                                    require(end["zone_close"]["calls"] - start["zone_close"]["calls"] == 1,
                                            "expected one CLOSE per member through sync")
                    else:
                        file.write_bytes(expected)
                    conflict = subprocess.run([fs, "check", "files", "--linux", *members], capture_output=True)
                    require(conflict.returncode > 0, "exclusive Linux member opened twice")
                    with file.open("r+b", buffering=0) as handle:
                        for offset, size, value in ((0, 65536, 11), (65534, 7, 12), (196608, 131072, 13),
                                                    (131072, 4096, 14)):
                            payload = bytes([value]) * size
                            require(os.pwrite(handle.fileno(), payload, offset) == size, "short overwrite")
                            expected[offset:offset + size] = payload
                            require(os.pread(handle.fileno(), size, offset) == payload, "read after write")
                        os.fsync(handle.fileno())
                        done = device_sample(snapshot(), opening)
                        for ops in done["inputs"]:
                            require(ops["flush"]["calls"] and ops["flush"]["total_ns"]
                                    and (ops["data_write"]["bytes"] or ops["data_fua"]["bytes"]),
                                    "missing Linux write or flush")
                        require(any(m["metadata_write"]["bytes"] + m["metadata_fua"]["bytes"]
                                    for m in done["inputs"]), "missing shared metadata timing")
                        require(os.pwrite(handle.fileno(), b"z" * 4096, 0) == 4096, "volatile overwrite")
                    proc.kill()
                    require(proc.wait(timeout=10) == -9, "daemon did not stop")
                stage.unlink()
                tier.unlink()
                if staging:
                    spool.unlink()
                members.reverse()
                subprocess.run([fs, "check", "files", "--linux", *members], check=True)
                parallel = ["--workers", "4", "--parallel-reads", "--request-stats"] if version == 9 else []
                report = Path(work) / "read.log"
                with report.open("xb") as log, mounted(fs, members, point, "--linux", "--member-stats",
                                                       *pipeline, *parallel, stats=log):
                    if parallel:
                        with file.open("rb", buffering=0) as src, ThreadPoolExecutor(4) as pool:
                            offsets = range(1048576, 3 * 1048576, 65536)
                            reads = [pool.submit(os.pread, src.fileno(), 4096, at) for at in offsets]
                            for at, read in zip(offsets, reads):
                                require(read.result() == expected[at:at + 4096], "parallel Linux read mismatch")
                    data = file.read_bytes()
                    require(data[4096:] == expected[4096:] and data[:4096] in (expected[:4096], b"z" * 4096),
                            "committed bytes lost without T1")
                counts = json.loads(report.read_text().splitlines()[-1])
                close_policy(counts, version == 9, True)
                reads = device_sample(counts["member_io"])
                require(any(m["data_read"]["bytes"] for m in reads["inputs"]), "no Linux reads measured")
                if parallel:
                    require("append_window_bytes" not in counts, "unexpected append window")
                    require(counts["request_read_hints"] > 0 and counts["request_read_errors"] == 0,
                            "no successful Linux hint path")
                if version == 9:
                    for flags, deferred, automatic in (([], False, True), (pipeline + immediate, False, False),
                                                       (pipeline + close, True, False)):
                        with report.open("wb") as log, mounted(fs, members, point, "--linux", *flags, stats=log):
                            require(file.read_bytes() == data, "changed data across CLOSE policies")
                        close_policy(json.loads(report.read_text().splitlines()[-1]), deferred, automatic)
                    readonly = Path(work) / "ro.log"
                    with readonly.open("xb") as log, mounted(fs, members, point, "--linux", "--read-only",
                                                            "--member-stats", stats=log):
                        require(file.read_bytes() == data, "changed member timing readback")
                    counts = json.loads(readonly.read_text().splitlines()[-1])
                    close_policy(counts, False, True)
                    ro = device_sample(counts["member_io"])
                    require(any(m["data_read"]["bytes"] for m in ro["inputs"]) and
                            all(not m[op]["calls"] for m in ro["inputs"] for op in
                                ("metadata_write", "metadata_fua", "data_write", "data_fua", "zone_reset")),
                            "incorrect read-only timing")
                print("PASS", layout, f"v{version}/F{fmt} Linux HM-SMR null_blk, finite limits, direct T1, exclusive open, "
                      "fsync, volatile overwrite, SIGKILL, T1 loss, check and remount", flush=True)
        return
    if daemon:
        with ExitStack() as stack:
            members = [stack.enter_context(scratch(4096, 132, max_open=128, conventional=12))[1]
                       for _ in range(4)]
            for device in members:
                queue = Path("/sys/class/block") / device.name / "queue"
                assert int((queue / "max_open_zones").read_text()) == 128
                assert int((queue / "max_active_zones").read_text()) == 0
                run("linux-member-create", "--confirm-empty", device)
            run("native-array-create", "raid5", "finite-raid5", 12, *members)
            run("pool-create", "finite-pool", *members)
            run("pool-volume-create", "block", 4, *members)
            run("pool-block-create", "block", 64, *members)
            value = bytes([171]) * 4096
            kernel_io("--pool-block", "block", members, 0, bytes(4096), value)
            assert run("pool-block-read", "block", 0, 1, *members) == value
            print("PASS four-member RAID5 --pool-block: max_open=128 per member, "
                  "max_active=0, 4Kn, direct 4K write/fsync and independent reopen", flush=True)
        if args.pool_block_budget_only:
            return
        with ExitStack() as stack:
            members = [stack.enter_context(scratch(4096, max_open=8, max_active=8, conventional=2))[1]
                       for _ in range(2)]
            for device in members:
                run("linux-member-create", "--confirm-empty", device)
            run("native-array-create", "mirror", "zone-budget", 9, *members)
            run("native-volume-create", "raw", 8, *members)
            value = bytes([172]) * 4096
            kernel_io("--native", "raw", members, 0, bytes(4096), value, zone_limit=6)
            assert run("native-read", "raw", 0, 1, *members) == value
            print("PASS native ublk: physical 8/8, sysfs 6/6, last open, refusal, reset and reuse", flush=True)
            run("native-volume-create", "sibling", 1, *members)
            with tempfile.NamedTemporaryFile() as payload:
                payload.write(value)
                payload.flush()
                run("native-write", "sibling", 0, payload.name, *members)
            # After reopen the sibling's partial zone is closed but active. The partial zone
            # inside raw counts towards its own five slots. Reset only the exported range.
            kernel_io("--native", "raw", members, 0, bytes(4096), value, zone_limit=5)
            assert run("native-read", "sibling", 0, 1, *members) == value
            print("PASS native ublk: closed sibling leaves 5/5, data survives export reset", flush=True)

    with tempfile.TemporaryDirectory(prefix="taushora-linux-test-") as temp:
        root = Path(temp)
        for sector in (512, 4096):
            with scratch(sector, 4, True) as (config, _):
                subprocess.run([str(adapter), str(config), *(["--require-uring"] if args.require_uring else [])],
                               check=True)
            for layout, width, tolerance in (("mirror", 2, 1), ("raid5", 3, 1), ("raid6", 4, 2)):
                with ExitStack() as stack:
                    # Two 8 MiB conventional zones: the native journal (RFC 0023) needs at least 4 MiB,
                    # 1 MiB-aligned, after the checksum arena, which one zone cannot hold for RAID5/6.
                    devices = [stack.enter_context(scratch(sector, conventional=2))[1] for _ in range(width+1)]
                    for device in devices:
                        run("linux-member-create", "--confirm-empty", device)
                    original, replacement = devices[:-1], devices[-1]
                    run("native-array-create", layout, "linux-test", 8, *original)
                    run("native-volume-create", "raw", 2, *original)
                    run("native-volume-create", "block", 5, *original)
                    run("block-create", "block", 64, *original)
                    raw = bytes((i*17+31) % 256 for i in range(128*1024+sector))
                    source = root/"payload"
                    source.write_bytes(raw)
                    run("native-write", "raw", 0, source, *original)
                    block = bytes((i*7+43) % 256 for i in range(128*1024))
                    source.write_bytes(block)
                    run("block-write", "block", 0, source, *original)
                    assert run("native-read", "raw", 0, len(raw)//sector, *reversed(original)) == raw
                    if kernel_io("--native", "raw", original, len(raw), raw[:sector], bytes([151])*sector):
                        raw += bytes([151])*sector
                    if kernel_io("--block", "block", original, 3*4096, block[:4096], bytes([153])*4096):
                        block = block[:3*4096]+bytes([153])*4096+block[4*4096:]
                    run("native-scrub", *original)
                    for lost in itertools.combinations(range(width), tolerance):
                        survivors = [m for i, m in enumerate(original) if i not in lost]
                        assert run("native-read", "raw", 0, len(raw)//sector, *survivors) == raw
                        assert run("block-read", "block", 0, 32, *survivors) == block
                    run("native-replace", 0, replacement, *original[1:])
                    members = [replacement, *original[1:]]
                    run("native-pause", *members)
                    state = json.loads(run("native-inspect", *members))
                    assert state["rebuild"]["paused"]
                    zone = next(v["zone_blocks"] for v in state["volumes"] if v["id"] == "raw")
                    source.write_bytes(bytes([199])*sector)
                    run("native-write", "raw", zone, source, *members)
                    source.write_bytes(bytes([197])*4096)
                    run("block-write", "block", 3, source, *members)
                    block = block[:3*4096]+source.read_bytes()+block[4*4096:]
                    run("native-resume", *members)
                    state = json.loads(run("native-inspect", *members, original[0]))
                    assert state["rebuild"] is None and state["redundancy_restored"]
                    run("native-scrub", *members)
                    run("block-scrub", "block", *members)
                    for lost in itertools.combinations(range(width), tolerance):
                        survivors = [m for i, m in enumerate(members) if i not in lost]
                        assert run("native-read", "raw", 0, len(raw)//sector, *survivors) == raw
                        assert run("native-read", "raw", zone, 1, *survivors) == bytes([199])*sector
                        assert run("block-read", "block", 0, 32, *survivors) == block
                    run("native-reset", "raw", 0, *members)
                    assert run("native-read", "raw", 0, 1, *members) == bytes(sector)
                    source.write_bytes(raw)
                    run("native-write", "raw", 0, source, *members)
                    run("native-scrub", *members)
                    print(f"PASS Linux {sector} {layout}: process reopen, stripes/tails, translated overwrite, all {tolerance}-member loss combinations, absent-member replacement/pause/mutation/resume, stale member, reset/reuse; ublk={bool(daemon)}", flush=True)

            for layout, width, tolerance in (("mirror", 2, 1), ("raid5", 3, 1), ("raid6", 4, 2)):
                with ExitStack() as stack:
                    groups = [[stack.enter_context(scratch(sector, 12, conventional=2))[1] for _ in range(width)] for _ in range(2)]
                    for index, members in enumerate(groups):
                        for device in members:
                            run("linux-member-create", "--confirm-empty", device)
                        run("native-array-create", layout, f"linux-group-{index}", 10, *members)
                    run("pool-create", "linux-pool", *groups[0])
                    run("pool-volume-create", "data", 2, *groups[0])
                    source = root/"pool-payload"
                    payload = bytes((i*29+23) % 256 for i in range(32768+sector))
                    source.write_bytes(payload)
                    run("pool-write", "data", 0, source, *groups[0])
                    original = json.loads(run("pool-inspect", *groups[0]))["volumes"][0]
                    run("pool-add-group", *groups[0], "--new", *groups[1])
                    pool_args = [*groups[0], "--group", *groups[1]]
                    run("pool-grow-volume", "data", 4, *pool_args)
                    state = json.loads(run("pool-inspect", *pool_args))
                    volume = state["volumes"][0]
                    assert volume["uuid"] == original["uuid"] and volume["extents"][:2] == original["extents"]
                    target = state["groups"][1]["id"]
                    zone = state["groups"][0]["zone_blocks"]
                    run("pool-move-start", "data", 0, target, *pool_args)
                    run("pool-move-pause", *pool_args)
                    assert json.loads(run("pool-inspect", *pool_args))["move"]["paused"]
                    source.write_bytes(bytes([87])*sector)
                    run("pool-write", "data", zone, source, *pool_args)
                    run("pool-move-resume", *pool_args)
                    state = json.loads(run("pool-inspect", *pool_args))
                    assert state["move"] is None and state["volumes"][0]["extents"][0]["group"] == 1
                    if kernel_io("--pool", "data", pool_args, len(payload), payload[:sector], bytes([155])*sector):
                        payload += bytes([155])*sector
                    run("pool-scrub", *pool_args)
                    combinations = list(itertools.combinations(range(width), tolerance))
                    for losses in itertools.product(combinations, repeat=2):
                        surviving = [[m for i, m in enumerate(group) if i not in lost] for group, lost in zip(groups, losses)]
                        members = [*surviving[0], "--group", *surviving[1]]
                        assert run("pool-read", "data", 0, len(payload)//sector, *members) == payload
                        assert run("pool-read", "data", zone, 1, *members) == bytes([87])*sector
                    print(f"PASS Linux pool {sector} {layout}: add group, stable growth, paused cross-group move, unrelated write, resume/readback, {len(combinations)**2} independent maximum-loss combinations; ublk={bool(daemon)}", flush=True)



if __name__ == "__main__":
    main()
