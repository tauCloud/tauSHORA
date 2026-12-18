#!/usr/bin/env python3
"""Read-only S1-20 inspection. stdout is anonymised JSON, stderr is private diagnostics."""
import argparse
from collections import Counter
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import sys

from acceptance import FIRST_SEQUENTIAL, MIB, ZONE_COUNT, ZONE_MIB

# Use the existing whole-disk, alias, mount, holder, signature and WCE checks.
source = Path(__file__).resolve().parents[1] / "cmr" / "cmr-bench.py"
spec = importlib.util.spec_from_file_location("cmr_bench", source)
cmr = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = cmr
spec.loader.exec_module(cmr)

MODEL = "HSH721414AL42M0"
ZONES = ZONE_COUNT


def inspect(system, paths, *, media_maps=None):
    if len(paths) != 4:
        raise ValueError("supply exactly four explicit /dev/disk/by-id/ paths")
    if not system.read_text("/proc/self/mountinfo") or not system.read_text("/proc/swaps"):
        raise ValueError("cannot establish mount and swap usage")
    args = argparse.Namespace(hdd=paths, optane=None, wce=())
    devices, errors = cmr.inspect_all(system, args)
    records = []
    for role, dev in devices.items():
        if not dev.zones:
            errors.append(f"{role}: no zone report")
            continue
        root = f"/sys/class/block/{dev.name}/"

        def attr(key):
            return (system.read_text(root + key) or "").strip()

        revision = attr("device/rev")
        wwn = (dev.identity.get("wwn") or "").strip().lower()
        model = (dev.identity.get("model") or "").strip()
        if model != MODEL or not wwn or not revision or not dev.dev_t:
            errors.append(f"{role}: expected HC620 model, firmware, WWN and device number")
        if (attr("ro") != "0" or attr("queue/physical_block_size") != "4096"
                or dev.logical_block != 4096 or dev.queue["rotational"] != "1"
                or dev.queue["max_open_zones"] != "128" or attr("queue/max_active_zones") != "0"
                or dev.queue["nr_zones"] != str(ZONES)):
            errors.append(f"{role}: unexpected queue geometry or read-only device")
        if len(dev.zones) != ZONES or any(
                z.start != i * ZONE_MIB * MIB or z.length != ZONE_MIB * MIB or z.capacity != z.length
                or z.type != (1 if i < FIRST_SEQUENTIAL else 2)
                for i, z in enumerate(dev.zones)):
            errors.append(f"{role}: expected 524 conventional then 51632 sequential 256 MiB zones")
        sequential = dev.zones[FIRST_SEQUENTIAL:]
        # Native initialisation requires empty members. A bounded media run
        # checks its entire write window separately and preserves other zones.
        if media_maps is not None:
            media_maps.append(dev.zones)
        elif any(z.cond != 1 or z.wptr for z in sequential):
            errors.append(f"{role}: sequential zones are not all empty")
        records.append(dict(role=role, model=model, firmware=revision, wce=dev.wce,
                            id_sha256=hashlib.sha256(wwn.encode()).hexdigest(),
                            queue=dev.queue, max_active_zones=attr("queue/max_active_zones"),
                            conventional_bytes=dev.conventional_bytes, size_bytes=dev.size,
                            sequential_conditions=Counter(z.cond for z in sequential)))
    if len({r["id_sha256"] for r in records}) != 4:
        errors.append("expected four distinct WWNs")
    if len({r["wce"] for r in records}) > 1:
        errors.append("inconsistent drive write cache configuration")
    return records, errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("members", nargs=4, metavar="BY_ID")
    args = parser.parse_args()
    os.environ["LC_ALL"] = "C"
    try:
        records, errors = inspect(cmr.System(), args.members)
    except (OSError, ValueError, cmr.HarnessError) as exc:
        parser.error(str(exc))
    for error in errors:
        print(error, file=sys.stderr)
    print(json.dumps(dict(kernel=os.uname().release, members=records, problems=len(errors),
                          conventional_contents_checked=False), indent=2))
    return int(bool(errors))


if __name__ == "__main__":
    sys.exit(main())
