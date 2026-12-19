"""S1-20 raw measurements on a freshly provisioned four-member HC620 array.

The site supervisor supplies exclusively reserved members and starts its own
native export. This module has no disk selection, provisioning or CLI entry point.
"""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import time

import acceptance as a
from media import counters, report, require, save

DEVICE = Path("/dev/ublkb28")
ZONES = 130


def geometry(layout):
    capacity = a.LAYOUTS[layout][0] * a.ZONE_MIB * a.MIB
    return 1 << (capacity - 1).bit_length(), capacity


def check_queue(layout, queue):
    length, _ = geometry(layout)
    expected = dict(zoned="host-managed", logical_block_size="4096", nr_zones=str(ZONES),
                    chunk_sectors=str(length // 512), max_open_zones="125", max_active_zones="128",
                    write_cache="write back", fua="1")
    require(all(queue.get(k) == v for k, v in expected.items()), f"unexpected export queue: {queue}")


def check_extent(layout, zones, written):
    """blkzone reports a relative write pointer, including on the short RAID5 zones."""
    length, capacity = geometry(layout)
    require(len(zones) == ZONES, "unexpected exported zone count")
    for i, zone in enumerate(zones):
        expected = min(capacity, max(0, written - i * capacity))
        require(zone.type == 2 and zone.start == i * length and zone.length == length
                and zone.capacity == capacity, f"unexpected geometry at zone {i}")
        if expected == capacity:
            require(zone.cond == 14 and zone.wptr in (capacity, length), f"zone {i} is not full")
        elif not expected:
            require(zone.cond == 1 and zone.wptr == 0, f"zone {i} is not empty")
        else:
            require(zone.cond in (2, 3, 4) and zone.wptr == expected, f"unexpected tail at zone {i}")


def edge_offsets(layout):
    length, capacity = geometry(layout)
    zone, offset = divmod(a.SIZE - 4096, capacity)
    return 0, zone * length + offset


def edges(layout):
    with DEVICE.open("rb", buffering=0) as stream:
        data = [os.pread(stream.fileno(), 4096, pos) for pos in edge_offsets(layout)]
    require(all(len(buf) == 4096 for buf in data), "short edge read")
    return hashlib.sha256(b"".join(data)).hexdigest()


def errors(members):
    return [{key: int((Path("/sys/class/block") / node.name / "device" / key).read_text(), 0)
             for key in ("ioerr_cnt", "iotmo_cnt")} for node in members]


def memory(pid):
    """Sample the owned export outside fio's timed interval. Sizes are in KiB."""
    proc = Path("/proc") / str(pid)
    fields = {"VmRSS", "VmHWM", "RssAnon", "AnonHugePages", "VmSize", "Private_Dirty", "Threads"}
    result = {}
    for filename in ("status", "smaps_rollup"):
        for line in (proc / filename).read_text().splitlines():
            key, _, value = line.partition(":")
            if key in fields:
                result[key] = int(value.split()[0])
    require("VmRSS" in result and "VmHWM" in result, "missing export RSS")
    return result


def measure(root, members, layout, rep, op, log):
    name = f"{layout}-raw-{rep}-{op}"
    opts, targets = a.job(layout, "raw", op)
    job = a.template(name, opts, targets)
    (root / f"{name}.fio.in").write_text(job)
    output = root / "results" / f"{name}.json"
    require(not output.exists(), "refusing to overwrite fio output")
    command = ["fio", "--eta=never", "--output-format=json", f"--output={output}"]
    if op == "read":
        command.append("--readonly")
    log("START", name)
    err = errors(members)
    before = counters(members)
    start = time.monotonic_ns()
    proc = subprocess.run([*command, "-"], input=job.replace("@EXPORT@", str(DEVICE)),
                          text=True, timeout=7200)
    elapsed = time.monotonic_ns() - start
    delta = [[y - x for x, y in zip(b, e)] for b, e in zip(before, counters(members))]
    after = errors(members)
    save(root / f"{name}.stats.json", dict(elapsed_ns=elapsed, diskstats_delta=delta,
                                           errors_before=err, errors_after=after))
    proc.check_returncode()
    require(after == err, f"{name} SCSI error or timeout counter changed")
    raw = json.loads(output.read_text())
    rate, p99 = a.sample(raw, name, layout, "raw", op)
    check_extent(layout, report(DEVICE), a.SIZE)
    log("PASS", name, round(rate, 3), "MiB/s", round(p99, 3), "ms p99")


def check_reopen(layout, digest):
    check_extent(layout, report(DEVICE), a.SIZE)
    require(edges(layout) == digest, "edge data changed on reassembly")


def exercise(root, layout, members, export, log):
    """Run three fresh write/read pairs. Only reset extents written by this run."""
    require(len(set(members)) == len(members) == 4, "expected four dedicated members")
    _, capacity = geometry(layout)
    count = (a.SIZE + capacity - 1) // capacity
    digest = None
    for rep in a.ROUNDS:
        prefix = f"{layout}-raw-{rep}"
        with export(prefix) as process:
            queue = Path("/sys/class/block") / DEVICE.name / "queue"
            attrs = {k: (queue / k).read_text().strip() for k in (
                "zoned", "logical_block_size", "nr_zones", "chunk_sectors", "max_open_zones",
                "max_active_zones", "write_cache", "fua", "max_sectors_kb", "scheduler")}
            save(root / f"{prefix}.queue.json", attrs)
            check_queue(layout, attrs)
            if digest is not None:
                check_reopen(layout, digest)
                require(process.poll() is None, "lost owned export")
                subprocess.run(["blkzone", "reset", "-c", str(count), DEVICE], check=True, timeout=600)
            check_extent(layout, report(DEVICE), 0)
            for op in ("write", "read"):
                require(process.poll() is None, "lost owned export")
                measure(root, members, layout, rep, op, log)
                require(process.poll() is None, "lost owned export")
                save(root / f"{prefix}-{op}.memory.json", memory(process.pid))
            digest = edges(layout)
            save(root / f"{prefix}.edges.json", {"sha256": digest})
    with export(f"{layout}-verify"):
        check_reopen(layout, digest)
    log("VERIFIED", layout)
