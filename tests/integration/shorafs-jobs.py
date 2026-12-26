#!/usr/bin/env python3
"""Online shoraFS maintenance on fresh simulated v9 file members."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time

from shorafs import mounted, require

LAYOUTS = ("raid10", "raid5", "raid6")
GROW = ("grow", "--zones", 28, "--metadata-pages", 768)


def run(*args, reject=False):
    result = subprocess.run(list(map(str, args)), capture_output=True, text=True, timeout=60)
    if reject:
        require(result.returncode > 0, f"unexpected success or signal for {args}: {result.stdout}")
        return
    require(result.returncode == 0, f"command failed {args}: {result.stderr}")
    return result.stdout


def wait_for(operation, ready, message):
    deadline = time.monotonic() + 90
    while True:
        value = operation()
        if ready(value):
            return value
        require(time.monotonic() < deadline, f"{message}: {value}")
        time.sleep(.01)


def verify_socket_conflicts(fs, point, members, endpoint):
    def refuses():
        inode = endpoint.lstat().st_ino
        run(fs, "mount", "files", point, "--admin", endpoint, *members, reject=True)
        require(not point.is_mount() and endpoint.lstat().st_ino == inode, "overwrote existing path")

    endpoint.write_bytes(b"keep")
    refuses()
    require(endpoint.read_bytes() == b"keep", "truncated existing file")
    endpoint.unlink()
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
        listener.bind(str(endpoint))
        listener.listen()
        refuses()
        require(endpoint.is_socket(), "removed existing socket")


@contextmanager
def managed(cli, fs, members, point, endpoint, *, timing=False):
    def admin(*args, reject=False):
        response = run(cli, "fs", "admin", endpoint, *args, reject=reject)
        if reject:
            return
        result = json.loads(response)
        if args[0] not in ("grow", "requests", "stripe-reads"):
            require(result["volume"] == "files" and result["fs_format"] == 3 and not result["failed"],
                    f"invalid online state {result}")
        return result

    with tempfile.TemporaryFile() as log:
        try:
            flags = ("--request-stats",) if timing else ()
            with mounted(fs, members, point, "--admin", endpoint, "--workers", "4",
                         "--pipeline-writes", *flags, stats=log) as daemon:
                wait_for(endpoint.is_socket, bool, "admin socket not created")
                yield daemon, admin
            if daemon.returncode == 0:
                require(not endpoint.exists(), "socket survived clean unmount")
        except BaseException:
            log.seek(0)
            print(log.read().decode(errors="replace"), flush=True)
            raise


def capacity(point):
    stats = os.statvfs(point)
    require(0 <= stats.f_bavail <= stats.f_bfree <= stats.f_blocks, "invalid statfs free space")
    return stats.f_frsize * stats.f_blocks


def stripe_reads(cli, endpoint, prior=None):
    row = json.loads(run(cli, "fs", "admin", endpoint, "stripe-reads"))
    totals = {"member_reads", "cache_hits", "prefetched", "prefetch_dropped", "degraded", "retries"}
    require(row.keys() == totals | {"begin_ns", "end_ns", "cached_bytes"}
            and all(type(v) is int and v >= 0 for v in row.values())
            and 0 < row["begin_ns"] <= row["end_ns"], "invalid stripe read sample")
    if prior is not None:
        require(prior["end_ns"] <= row["begin_ns"] and all(row[k] >= prior[k] for k in totals),
                "stripe read counters regressed")
    return row


def request_windows(cli, fs, members, point, endpoint, seed):
    def observe(*args, reject=False):
        text = run(cli, "fs", "admin", endpoint, "requests", *args, reject=reject)
        if not reject:
            return json.loads(text)

    with tempfile.TemporaryFile() as log:
        with mounted(fs, members, point, "--read-only", "--admin", endpoint, "--request-stats",
                     "--workers", "4", "--fair-requests", stats=log):
            wait_for(endpoint.is_socket, bool, "timing socket not created")
            require(observe()["window"] == 0, "missing lifetime view")
            observe("begin", "extra", reject=True)
            observe("clear", reject=True)
            run(cli, "fs", "admin", endpoint, "stripe-reads", "begin", reject=True)
            before = stripe_reads(cli, endpoint)
            count = 0
            for window in (1, 2):
                opening = observe("begin")
                require(opening["window"] == window and opening["request_read_count"] == 0
                        and opening["started_ns"] == opening["sampled_ns"], "interval did not reset")
                require((point / "seed").read_bytes() == seed, "live request data mismatch")
                row = wait_for(observe, lambda s: s["in_flight"] == 0, "unfinished reads")
                require(row["window"] == window and row["started_ns"] == opening["started_ns"]
                        and row["sampled_ns"] >= row["request_read_worst_entered_ns"] >= row["started_ns"]
                        and not row["crossed"] and not row["request_read_errors"]
                        and not row["request_write_count"] and row["request_read_count"] > 0,
                        "misattributed read interval")
                count += row["request_read_count"]
                after = stripe_reads(cli, endpoint, before)
                require(before["end_ns"] <= opening["started_ns"] <= row["sampled_ns"] <= after["begin_ns"],
                        "stripe samples did not enclose request window")
                if window == 1:
                    require(after["member_reads"] > before["member_reads"], "missing fresh member reads")
                before = after
                require(observe()["request_read_count"] == row["request_read_count"], "destructive inspection")
        log.seek(0)
        stats, = [json.loads(line) for line in log if line.startswith(b"{")]
        require(stats["request_read_count"] == count, "lifetime counters lost at window boundary")
    print("PASS two read-only FUSE timing windows and lifetime reconciliation", flush=True)


def paused(admin, job):
    state = admin("status")
    require(state["job"] == job and state["paused"] and state["writable"] and not state["enrolling"],
            f"expected writable paused {job}: {state}")
    return state["zone"], state["copied_bytes"]


def finish(admin, job):
    def poll():
        state = admin("status")
        require(state["job"] in (job, "idle") and not state["paused"], f"unexpected job: {state}")
        return state
    result = wait_for(poll, lambda s: s["job"] == "idle", f"{job} did not complete")
    require(result["writable"] and not result["enrolling"], "job left filesystem read-only")


def record(index):
    return index.to_bytes(8, "little") * 512


def replace(admin, path, spare):
    # Every append has a unique value and a successful fsync before it is counted.
    stop = threading.Event()
    committed = []

    def writer():
        with path.open("xb", buffering=0) as f:
            while not stop.is_set():
                require(len(committed) < 4096, "rebuild failed to make progress")
                data = record(len(committed) + 1)
                require(f.write(data) == len(data), "short foreground write")
                os.fsync(f.fileno())
                committed.append(data)
                stop.wait(.005)

    with ThreadPoolExecutor(max_workers=1) as pool:
        task = pool.submit(writer)

        def await_ack(count):
            wait_for(lambda: len(committed), lambda n: n > count or task.done(), "foreground fsync stalled")
            if task.done():
                task.result()

        try:
            await_ack(0)
            state = admin("replace", 0, spare)
            require(state["job"] == "rebuild" and state["enrolling"] and not state["writable"],
                    "replacement did not enter enrollment")
            wait_for(lambda: admin("status"), lambda s: not s["enrolling"], "enrollment stalled")
            admin("pause")
            position = paused(admin, "rebuild")
            before = len(committed)
            await_ack(before + 1)
            admin("sync")
            admin(*GROW, "--apply", reject=True)
            admin("cancel", reject=True)
            require(position == paused(admin, "rebuild"), "paused rebuild advanced")
        finally:
            stop.set()
        task.result()
    require(path.read_bytes() == b"".join(committed), "live records lost during enrollment")
    return committed, position


def exercise(binary, root, layout):
    cli, fs = binary / "shora", binary / "shorafs"
    point = root / "mount"
    point.mkdir()
    original = [root / f"member-{i}" for i in range(4)]
    spare = root / "spare"
    roster = [json.loads(run(cli, "native-member-create", member, 1, 40, 32))["member"]
              for member in [*original, spare]]
    run(cli, "native-array-create", layout, "pool", 24, "--format", 9, "--stripe-unit-kib", 64, *original)
    run(cli, "native-volume-create", "files", 24, *original)
    run(fs, "mkfs", "files", "--format", 3, "--metadata-pages", 512, *original)
    if layout == "raid10":
        verify_socket_conflicts(fs, point, original, root / "occupied")

    seed = b"".join(bytes([index + 1]) * (128 << 10) for index in range(96))
    old, new, extra = point / "seed", point / "log", point / "grown"
    with managed(cli, fs, original, point, root / "one") as (daemon, admin):
        admin("requests", reject=True)
        admin("member-io", reject=True)
        admin("stripe-reads", "reset", reject=True)
        stripe_reads(cli, root / "one")
        require(admin("status")["job"] == "idle", "new volume has work")
        require(admin("status")["roster"] == roster[:4], "incorrect slot list")
        old.write_bytes(seed)
        admin("sync")
        admin("scrub")
        admin("pause")
        position = paused(admin, "scrub")
        admin("scrub", reject=True)
        admin(*GROW, "--apply", reject=True)
        require(paused(admin, "scrub") == position, "paused scrub advanced")
        daemon.kill()
        require(daemon.wait(timeout=30) == -9, "daemon kill failed")
    print(layout, "reopen paused scrub", position, flush=True)

    with managed(cli, fs, original, point, root / "two") as (_, admin):
        require(paused(admin, "scrub") == position, "lost scrub checkpoint")
        before = stripe_reads(cli, root / "two")
        require(old.read_bytes() == seed, "lost synced seed")
        after = stripe_reads(cli, root / "two", before)
        require(after["member_reads"] > before["member_reads"], "missing reads after daemon restart")
        require(admin("cancel")["job"] == "idle", "scrub did not cancel")
        admin("scrub")
        finish(admin, "scrub")
        admin("replace", 0, spare.name, reject=True)
        admin("replace", 4, spare, reject=True)
        require(admin("status")["job"] == "idle", "rejected replacement started a job")
        committed, position = replace(admin, new, spare)
    print(layout, "reopen paused rebuild", position, len(committed), "confirmed records", flush=True)

    original[0].unlink()
    members = [spare, *original[1:]]
    with managed(cli, fs, members, point, root / "three", timing=True) as (_, admin):
        require(paused(admin, "rebuild") == position, "lost rebuild checkpoint")
        reads = stripe_reads(cli, root / "three")
        opening = admin("requests", "begin")
        require(new.read_bytes() == b"".join(committed), "lost synced foreground writes")
        admin("resume")
        with new.open("ab", buffering=0) as f:
            data = record(len(committed) + 1)
            require(f.write(data) == len(data), "short write after resume")
            os.fsync(f.fileno())
            committed.append(data)
        timing = wait_for(lambda: admin("requests"), lambda s: not s["in_flight"], "unfinished callbacks")
        require(timing["window"] == opening["window"] == 1 and not timing["crossed"]
                and all(timing[f"request_{op}_count"] > 0 and not timing[f"request_{op}_errors"]
                        for op in ("read", "write", "sync")), "missing foreground work during replacement")
        finish(admin, "rebuild")
        stripe_reads(cli, root / "three", reads)
        state = admin("status")
        require(state["roster"] == [roster[4], *roster[1:4]], "unexpected roster after replacement")
        before = capacity(point)
        require(before == state["capacity_bytes"], "statfs capacity before growth")
        plan = admin(*GROW)
        require(plan["changed"] and not plan["applied"] and plan["target_volume_zones"] == 28
                and plan["target_metadata_pages"] == 768 and plan["target_capacity_bytes"] > state["capacity_bytes"],
                f"wrong preview: {plan}")
        require(admin("status")["volume_zones"] == 24 and capacity(point) == before,
                "preview mutated volume")
        require(admin(*GROW, "--apply") == dict(plan, applied=True), "apply differs from preview")
        require(not admin(*GROW, "--apply")["changed"], "growth retry not idempotent")
        admin("grow", "--zones", 23, "--apply", reject=True)
        current = admin("status")
        require((current["volume_zones"], current["metadata_pages"], current["capacity_bytes"]) ==
                (28, 768, plan["target_capacity_bytes"]), "online growth did not take effect")
        require(capacity(point) == current["capacity_bytes"] > before, "statfs did not reflect growth")
        extra.write_bytes(b"after growth")
        admin("sync")

    if layout == "raid10":
        request_windows(cli, fs, members, point, root / "timings", seed)
    with mounted(fs, list(reversed(members)), point, "--read-only"):
        require(capacity(point) == plan["target_capacity_bytes"], "lost statfs capacity after remount")
        require(old.read_bytes() == seed and new.read_bytes() == b"".join(committed)
                and extra.read_bytes() == b"after growth", "replacement-only readback mismatch")
    status = json.loads(run(cli, "fs", "status", "files", *members))
    require(status["array_format"] == 9 and status["fs_format"] == 3 and status["zones"] == 28
            and status["metadata_pages"] == 768 and status["capacity_bytes"] == plan["target_capacity_bytes"]
            and status["redundancy_restored"] and not status["rebuilding"] and not status["maintenance"],
            f"offline status mismatch: {status}")
    check = json.loads(run(cli, "fs", "fsck", "files", *members))
    media = json.loads(run(cli, "fs", "media", *members))
    require(check["complete"] and check["clean"] and not check["findings"], "filesystem audit failed")
    require(media["complete"] and media["clean"] and not media["verified"] and media["stripes"] > 0 and media["zones"] == 28
            and not media["missing_members"] and not media["repaired_zones"] and not media["repaired_replicas"],
            f"physical audit failed: {media}")
    print(f"PASS {layout} v9/F3 scrub, replacement, {len(committed)} fsyncs, growth 24/512 -> 28/768, "
          f"fsck, media {media['stripes']} stripes", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("--layout", choices=LAYOUTS, nargs="+", default=LAYOUTS)
    args = parser.parse_args()
    for layout in args.layout:
        with tempfile.TemporaryDirectory(prefix="sj-") as tmp:
            exercise(args.bin.resolve(), Path(tmp), layout)
