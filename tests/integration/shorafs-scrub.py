#!/usr/bin/env python3
"""Diagnose and repair sealed shards and metadata through the job CLI or the mounted admin socket."""
import argparse
from contextlib import contextmanager
import errno
import json
from pathlib import Path
from random import Random
from runpy import run_path
from struct import pack
import subprocess
import tempfile
import time

from shorafs import mounted, require

packets = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))


def run(*args, status=0):
    r = subprocess.run(list(map(str, args)), capture_output=True, timeout=60)
    require(r.returncode == status, (args, r.stdout, r.stderr))
    return r


def exercise(binary, root, layout, dispatch):
    cli, fs = binary / "shora", binary / "shorafs"
    members = [root / name for name in "abcd"]
    endpoint = root / "admin"
    point = root / ("-" if dispatch else "mount")
    point.mkdir()
    for member in members:
        run(cli, "native-member-create", member, 1, 16, 16, 4096)
    run(cli, "native-array-create", layout, "pool", 8, "--format", 9, "--stripe-unit-kib", 4, *members)
    run(cli, "native-volume-create", "files", 6, *members)
    run(fs, "mkfs", "files", "--format", 3, "--metadata-pages", 128, *members)

    @contextmanager
    def mount(trace=None):
        flags = ["--admin", str(endpoint)]
        if dispatch:
            with packets["dispatch"](binary / "shorafs_dispatch", members, trace=trace) as send:
                packets["initialize"](send)
                yield send
        else:
            with mounted(fs, members, point, *flags):
                deadline = time.monotonic() + 10
                while not endpoint.is_socket():
                    require(time.monotonic() < deadline, "admin socket did not appear")
                    time.sleep(.01)
                yield None

    def admin(*args):
        return json.loads(run(cli, "fs", "admin", endpoint, *args).stdout)

    def finish_job():
        deadline = time.monotonic() + 60
        while admin("status")["job"] != "idle":
            require(time.monotonic() < deadline, "scrub stalled")
            time.sleep(.01)
        return admin("scrub-report")

    rng = Random(332)
    model = {name: rng.randbytes(49152) for name in ("alpha", "beta", "healthy")}
    with mount() as send:
        for name, data in model.items():
            if send:
                handle = packets["create"](send, name.encode())
                packets["write"](send, handle, 0, data)
            else:
                (point / name).write_bytes(data)
        if send:
            packets["sync"](send, handle)
        else:
            admin("sync")

    # Each file begins at a stripe boundary on every layout. Locate the
    # exact first shard in the data region without relying on a band number.
    first = members[0]
    raw = first.read_bytes()
    with first.open("r+b") as f:
        for name in ('alpha', 'beta'):
            data = model[name]
            pos = raw.rfind(data[:4096])
            require(pos >= 16 << 20, "missing sealed test shard")
            f.seek(pos)
            f.write(bytes([raw[pos] ^ 1]))
    damaged = first.read_bytes()

    def verify(report, files):
        require(report["complete"] and report["errors"] == 2 and not report["omitted"], report)
        require(report["unrepairable"] == (2 if layout == "raid0" else 0), report)
        require(all(r["member"] == 0 and r["kind"] == "data_shard" for r in report["findings"]), report)
        if files:
            rows = report["ranges"]
            require({bytes.fromhex(r["path_hex"]).decode() for r in rows} == {"/alpha", "/beta"}, report)
            require(len({r["ino"] for r in rows}) == 2 and all((r["first"], r["end"]) == (0, 4096)
                                                              for r in rows), report)

    verify(json.loads(run(cli, "native-scrub", *members, status=1).stdout), False)
    checked = run(fs, "check", "files", *members, status=int(layout == "raid0"))
    verify(json.loads(checked.stderr.splitlines()[0]), True)
    fsck = run(cli, "fs", "fsck", "files", *members, status=int(layout == "raid0"))
    verify(json.loads(fsck.stderr.splitlines()[0]), True)
    require(json.loads(fsck.stdout)["clean"] == (layout != "raid0"), "logical status changed")
    require(first.read_bytes() == damaged, "read-only diagnostics changed media")
    if dispatch:
        run(cli, "native-job-start", "scrub", *members)
        verify(json.loads(run(cli, "native-job-resume", *members, status=1).stdout), False)
        run(cli, "native-job-start", "repair", 0, *members, status=1)
        run(cli, "native-job-start", "repair", 8192, *members)
        run(cli, "native-job-pause", *members)
        job = json.loads(run(cli, "native-inspect", *members).stdout)["maintenance"]
        require(job["paused"] and job["repair_kib_per_second"] == 8192, job)
        repaired = json.loads(run(cli, "native-job-resume", *members, status=int(layout == "raid0")).stdout)
    with mount() as send:
        if not send:
            admin("scrub")
            verify(finish_job(), True)
            run(cli, "fs", "admin", endpoint, "scrub-repair", 0, status=1)
            job = admin("scrub-repair", 64)
            require(job["job"] == "scrub" and job["repair_kib_per_second"] == 64, job)
            if layout != "raid0":
                # Seal more stripes on the source while the repair is active.
                extra = rng.randbytes(49152)
                with (point / "healthy").open("ab") as f:
                    require(f.write(extra) == len(extra), "short foreground write")
                admin("sync")
                model["healthy"] += extra
            repaired = finish_job()
        verify(repaired, not dispatch)
        good = layout != "raid0"
        require(repaired["resolved"] == good and repaired["repaired_shards"] == (2 if good else 0), repaired)
        require(repaired["repaired_zones"] == int(good) and not repaired["failed_zones"], repaired)
        for name, data in model.items():
            lost = layout == "raid0" and name != "healthy"
            if send:
                handle = packets["opened"](send, name.encode())
                if lost:
                    send(15, handle[0], pack("QQIIQII", handle[1], 0, 4096, 0, 0, 0, 0), error=errno.EIO)
                else:
                    packets["compare"](send, handle, data)
            elif lost:
                try:
                    (point / name).read_bytes()
                except OSError as e:
                    require(e.errno == errno.EIO, e)
                else:
                    raise AssertionError("RAID0 lost data read successfully")
            else:
                require((point / name).read_bytes() == data, "incorrect reconstructed data")
    cold = json.loads(run(cli, "native-scrub", *members, status=int(not good)).stdout)
    require(cold["errors"] == (0 if good else 2), cold)
    run(cli, "native-job-start", "repair", 8192, *members)
    again = json.loads(run(cli, "native-job-resume", *members, status=int(not good)).stdout)
    require(again["errors"] == cold["errors"] and not again["repaired_zones"], again)
    def compare(send):
        for name, data in model.items():
            if send:
                packets["compare"](send, packets["opened"](send, name.encode()), data)
            else:
                require((point / name).read_bytes() == data, "incorrect cold file contents")

    def demand_repair(count):
        # Previous copies of this shard have a bad first byte. Start at
        # the only intact copy and damage consecutive member stripes.
        image = first.read_bytes()
        pos = image.rfind(model["alpha"][:4096])
        require(pos >= 16 << 20, "missing relocated shard")
        with first.open("r+b") as f:
            for i in range(count):
                offset = pos + i * 4096
                f.seek(offset)
                f.write(bytes([image[offset] ^ 1]))
        def checkpoint():
            with first.open("rb") as f:
                f.seek(2 * 4096)  # emulator labels
                return f.read(2 * (256 << 10))

        trace = bytearray()
        with mount(trace) as send:
            before = checkpoint()
            compare(send)
            deadline = time.monotonic() + 45
            if send:
                # The packet harness has no admin socket. Only the idle
                # worker can change a checkpoint bank during these reads.
                # The next request waits for that publication to finish.
                while checkpoint() == before:
                    require(time.monotonic() < deadline, "worker did not publish")
                    time.sleep(.05)
                compare(send)
            else:
                while True:
                    status = admin("status")["read_repair"]
                    member = status["members"][0]
                    if not status["depth"] and (member["repaired"] or member["failing"]):
                        break
                    require(time.monotonic() < deadline, status)
                    time.sleep(.02)
                if count == 8:
                    cleared = admin("clear-failing", 0)
                    require(not cleared["read_repair"]["members"][0]["failing"], cleared)
        if dispatch:
            status = json.loads(trace.splitlines()[-1])["read_repair"]
            member = status["members"][0]
        require(status["limit"] == 16 and not status["depth"] and status["kib_per_second"] == 16384, status)
        require(member["findings"] >= count and member["queued"] == 1, status)
        require(member["repaired"] == int(count == 1) and member["failing"] == (count == 8), status)
        if count == 8:
            require(member["dropped"] and not member["unrepairable"], status)

    def failing():
        return json.loads(run(cli, "native-inspect", *members).stdout)["read_repair"]["members"][0]["failing"]

    if good:
        demand_repair(1)
        run(cli, "native-scrub", *members)
        if layout == "raid5":
            demand_repair(8)
            require(json.loads(run(cli, "native-scrub", *members, status=1).stdout)["errors"] == 8,
                    "suspended repair changed the source")
            if dispatch:
                require(failing(), "failing slot was forgotten")
                run(cli, "native-clear-failing", 0, *members)
            require(not failing(), "operator clear was forgotten")
            run(cli, "native-job-start", "repair", 8192, *members)
            run(cli, "native-job-resume", *members)
            run(cli, "native-scrub", *members)
        # Damage one member's index pages, including the current tree
        # and retired generations. Only reachable copies count.
        image = first.read_bytes()
        with first.open("r+b") as f:
            for pos in range(8192, 16 << 20, 4096):
                if b"tauSHORA-index-page" in image[pos:pos + 64]:
                    f.seek(pos + 137)
                    f.write(bytes([image[pos + 137] ^ 1]))
        report = json.loads(run(cli, "native-scrub", *members, status=1).stdout)
        require(report["errors"] and all(r["kind"] == "index_page" for r in report["findings"]), report)
        if dispatch:
            run(cli, "native-job-start", "repair", 8192, *members)
            repaired = json.loads(run(cli, "native-job-resume", *members).stdout)
        with mount() as send:
            if not send:
                admin("scrub-repair", 8192)
                repaired = finish_job()
                admin("scrub")
                clean = finish_job()
                require(not clean["errors"] and clean["complete"], clean)
            require(repaired["resolved"] and repaired["repaired_metadata"] == report["errors"], repaired)
            compare(send)
        run(cli, "native-scrub", *members)
    print("PASS", layout, "three files, scrub, reads and cold repeat", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    parser.add_argument("--dispatch", action="store_true")
    args = parser.parse_args()
    for raid in ("raid10", "raid5", "raid6", "raid0"):
        with tempfile.TemporaryDirectory(prefix="scrub-") as tmp:
            exercise(args.bin.resolve(), Path(tmp), raid, args.dispatch)
