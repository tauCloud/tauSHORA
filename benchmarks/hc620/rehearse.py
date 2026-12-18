#!/usr/bin/env python3
"""Exercise S1-20 geometry and checkpoint fit on privately created sparse files only."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from acceptance import LAYOUTS, MIB, ZONE_MIB


def check(cli, layout, width, root):
    members = [root / f"member{i}" for i in range(4)]

    def run(*args):
        return subprocess.check_output([cli, *args], text=True, timeout=180)

    for member in members:
        run("native-member-create", member, str(ZONE_MIB), "155", "1024")
    run("native-array-create", layout, "lab", "152", "--stripe-unit-kib", "64", *members)
    run("native-volume-create", "data", "130", *members)
    run("native-volume-create", "meta", "22", *members)
    run("block-create", "meta", "131072", *members)
    state = json.loads(run("native-inspect", *members))
    data, meta = state["volumes"]
    sector = state["block_size"]
    capacity = width * ZONE_MIB
    length = 2 ** (width - 1).bit_length() * ZONE_MIB
    if (data["id"] != "data" or data["zones"] != 130 or meta["id"] != "meta" or meta["zones"] != 22
            or data["zone_blocks"] * sector != length * MIB
            or data["capacity_blocks"] * sector != capacity * MIB
            or not state["checkpoint_budget"]["fits"] or state["metadata_pending"]):
        raise ValueError(f"unexpected {layout} layout or metadata budget")
    return dict(layout=layout, zone_mib=length, capacity_mib=capacity, checkpoint=state["checkpoint_budget"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    args = parser.parse_args()
    for name, (shards, _) in LAYOUTS.items():
        with tempfile.TemporaryDirectory(prefix="s15c-") as directory:
            print(json.dumps(check(args.cli.resolve(strict=True), name, shards, Path(directory))))
