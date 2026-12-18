#!/usr/bin/env python3
"""HC620 media ceiling. Dry-run unless explicitly authorised to consume empty zones."""
import argparse
from contextlib import ExitStack
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time

import acceptance as a
import inventory as inv

SPAN = a.MEDIA_SPAN
SECTORS = a.ZONE_MIB * a.MIB // 512


def require(ok, message):
    if not ok:
        raise ValueError(message)


def empty(z):
    return z.type == 2 and z.cond == 1 and z.wptr == 0


def windows(maps):
    """Reserve a common band. Interleave placements, not execution order."""
    require(len(maps) == 4 and all(len(m) == inv.ZONES for m in maps), "incomplete zone map")
    run = 0
    for i in range(a.FIRST_SEQUENTIAL, inv.ZONES):
        run = run + 1 if all(empty(m[i]) for m in maps) else 0
        if run == 2 * len(a.ROUNDS) * SPAN:
            start = i + 1 - run
            return {f"{stack}-{rep}": start + (2 * (rep - 1) + slot) * SPAN
                    for slot, stack in enumerate(("single", "parallel")) for rep in a.ROUNDS}
    raise ValueError("no common empty band for six disjoint windows")


def check_window(zones, first, full):
    require(a.FIRST_SEQUENTIAL <= first <= inv.ZONES - SPAN, "outside sequential area")
    require(len(zones) == SPAN, "incomplete window report")
    for i, z in enumerate(zones, first):
        require(z.start == i * SECTORS * 512 and z.length == z.capacity == SECTORS * 512
                and z.type == 2 and (z.cond == 14 if full else empty(z)), f"unexpected zone {i}")


def report(path, first=None):
    args = [] if first is None else ["--offset", str(first * SECTORS), "--count", str(SPAN)]
    text = subprocess.check_output(["blkzone", "report", *args, path], text=True, timeout=180)
    return inv.cmr.parse_blkzone_report(text)


def identity(path):
    return hashlib.sha256(path.name.removeprefix("wwn-").lower().encode()).hexdigest()


def counters(paths):
    return [[int(v) for v in (Path("/sys/class/block") / p.resolve().name / "stat").read_text().split()]
            for p in paths]


def save(path, value):
    with path.open("x") as stream:
        json.dump(value, stream, indent=2)
        stream.write("\n")


def run_job(root, devices, stack, rep, op, first):
    name = f"media-{stack}-{rep}-{op}"
    opts, targets = a.job("media", stack, op)
    opts["offset"] = f"{first * a.ZONE_MIB}M"
    text = a.template(name, opts, targets)
    (root / f"{name}.fio.in").write_text(text)
    active = devices[:len(targets)]
    for target, path in zip(targets, active):
        check_window(report(path, first), first, op == "read")
        text = text.replace(f"@{target}@", str(path))
    out = root / "results" / f"{name}.json"
    command = ["fio", "--eta=never", "--output-format=json", f"--output={out}"]
    if op == "read":
        command.append("--readonly")
    print("START", name, first, time.time(), flush=True)
    before = counters(devices)
    start = time.monotonic_ns()
    subprocess.run([*command, "-"], input=text, text=True, check=True, timeout=1800)
    elapsed = time.monotonic_ns() - start
    after = counters(devices)
    delta = [[y - x for x, y in zip(b, e)] for b, e in zip(before, after)]
    save(root / f"{name}.stats.json", {"elapsed_ns": elapsed, "diskstats_delta": delta})
    for i, change in enumerate(delta):
        expected = a.SIZE // 512 if i < len(active) and op == "write" else 0
        require(change[6] == expected and change[13] == 0, f"unexpected member writes/discards on hdd{i}")
        if i < len(active) and op == "read":
            require(change[2] >= a.SIZE // 512, f"incomplete member reads on hdd{i}")
    for path in active:
        check_window(report(path, first), first, True)
    raw = json.loads(out.read_text())
    rate, p99 = a.sample(raw, name, "media", stack, op, first_zone=first)
    print("PASS", name, round(rate, 3), "MiB/s", round(p99, 3), "ms p99", flush=True)


def verify_final(original, final, plan):
    for i, (old, new) in enumerate(zip(original, final, strict=True)):
        written = {z for key, first in plan.items() if not i or key.startswith("parallel-")
                   for z in range(first, first + SPAN)}
        for n, (prev, now) in enumerate(zip(old, new, strict=True)):
            if n in written:
                require(empty(prev) and now.cond == 14, f"unexpected written zone hdd{i} {n}")
            else:
                require(prev == now, f"outside zone changed hdd{i} {n}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inventory", type=Path)
    parser.add_argument("--sha256", required=True)
    parser.add_argument("--write-empty-zones", type=Path, metavar="NEW_RESULTS_DIR",
                        help="consume 192 GiB on HDD0 and 96 GiB on each other member")
    args = parser.parse_args()
    os.environ.update(LC_ALL="C", PATH="/usr/sbin:/usr/bin:/sbin:/bin")
    source = args.inventory.read_bytes()
    require(hashlib.sha256(source).hexdigest() == args.sha256, "changed reference inventory")
    ref = json.loads(source)
    available = {identity(p): p for p in Path("/dev/disk/by-id").glob("wwn-*") if p.is_symlink()}
    paths = [available[m["id_sha256"]] for m in ref["members"]]
    nodes = [path.resolve(strict=True) for path in paths]
    numbers = [node.stat().st_rdev for node in nodes]
    system = inv.cmr.System()
    maps = []
    records, errors = inv.inspect(system, list(map(str, paths)), media_maps=maps)
    require(not errors, "device checks failed: " + "; ".join(errors))
    require(os.uname().release == ref["kernel"] and json.loads(json.dumps(records)) == ref["members"],
            "member identity, queue settings or zone counts changed")
    plan = windows(maps)
    print(json.dumps(plan), flush=True)
    root = args.write_empty_zones
    if not root:
        return
    root.mkdir()
    (root / "results").mkdir()
    save(root / "windows.json", plan)
    with ExitStack() as locks:
        # Keep claims against new mounts / stacked block users through the last check.
        for path, node, number, zones in zip(paths, nodes, numbers, maps, strict=True):
            require(path.resolve(strict=True) == node, "WWN link changed during inspection")
            fd = os.open(node, os.O_RDONLY | os.O_EXCL | os.O_CLOEXEC | os.O_NOFOLLOW)
            locks.callback(os.close, fd)
            require(os.fstat(fd).st_rdev == number, "device changed")
            require(report(node) == zones, "zone state changed during preflight")
        for stack in ("single", "parallel"):
            for rep in a.ROUNDS:
                first = plan[f"{stack}-{rep}"]
                for op in ("write", "read"):
                    for path, node, number in zip(paths, nodes, numbers, strict=True):
                        require(path.resolve(strict=True) == node and node.stat().st_rdev == number,
                                "member changed between jobs")
                    run_job(root, nodes, stack, rep, op, first)
        verify_final(maps, [report(p) for p in nodes], plan)
    save(root / "completed.json", {"outside_unchanged": True, "jobs": 12})
    print("COMPLETE", flush=True)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, OSError, subprocess.SubprocessError) as exc:
        sys.exit(f"STOP: {exc}")
