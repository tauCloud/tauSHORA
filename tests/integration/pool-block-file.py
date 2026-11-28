#!/usr/bin/env python3
"""Pool block translation, separate-process reopen, migration and independent loss."""
import itertools
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

binary = str(Path(sys.argv[1]).resolve(strict=True))

def run(*args):
    if os.environ.get("TAUSHORA_PAGED_CHECKSUMS") == "1" and args[0] == "native-array-create":
        args = ("native-array-create-paged", *args[1:])
    if os.environ.get("TAUSHORA_CHECKPOINTED_RECOVERY") == "1" and args[0] in ("block-create", "pool-block-create"):
        args = (args[0] + "-checkpointed", *args[1:])
    elif os.environ.get("TAUSHORA_PAGED_MAP") == "1" and args[0] in ("block-create", "pool-block-create"):
        args = (args[0] + "-paged", *args[1:])
    result = subprocess.run([binary, *map(str, args)], capture_output=True)
    if result.returncode:
        raise RuntimeError(f"{args[0]}: {result.stderr.decode(errors='replace')}")
    return result.stdout

for layout, width, tolerance in (("mirror", 2, 1), ("raid5", 3, 1), ("raid6", 4, 2)):
    with tempfile.TemporaryDirectory(prefix="taushora-pool-block-") as tmp:
        root = Path(tmp)
        groups = [[root/f"g{g}-m{m}" for m in range(width)] for g in range(2)]
        for index, members in enumerate(groups):
            for member in members:
                run("native-member-create", member, 1, 12)
            run("native-array-create", layout, f"g{index}", 10, *members)
        run("pool-create", "translated", *groups[0])
        run("pool-add-group", *groups[0], "--new", *groups[1])
        args = [*groups[0], "--group", *groups[1]]
        run("pool-volume-create", "metadata", 5, *args)
        run("pool-volume-create", "data", 2, *args)
        run("pool-block-create", "metadata", 32, *args)
        info = json.loads(run("pool-block-inspect", "metadata", *args))
        assert info["blocks"] == 32 and info["block_size"] == 4096
        assert info.get("paged_mapping", False) == (os.environ.get("TAUSHORA_PAGED_MAP") == "1" or os.environ.get("TAUSHORA_CHECKPOINTED_RECOVERY") == "1")
        assert info["checkpointed_recovery"] == (os.environ.get("TAUSHORA_CHECKPOINTED_RECOVERY") == "1")
        if info["checkpointed_recovery"]:
            assert info["recovery_records_read"] == 0
        value = bytes((i*37+11)%256 for i in range(32*4096))
        source = root/"payload"; source.write_bytes(value)
        run("pool-block-write", "metadata", 0, source, *args)
        source.write_bytes(bytes([81])*4096)
        run("pool-block-write", "metadata", 3, source, *args)
        value = value[:3*4096]+source.read_bytes()+value[4*4096:]
        run("pool-block-discard", "metadata", 7, 2, *args)
        value = value[:7*4096]+bytes(2*4096)+value[9*4096:]
        run("pool-write", "data", 0, source, *args)
        run("pool-block-gc", "metadata", *args)
        state = json.loads(run("pool-inspect", *args))
        denied = subprocess.run([binary, "pool-grow-volume", "metadata", "1", *map(str, args)], capture_output=True)
        assert denied.returncode and b"cannot grow a translated backing volume" in denied.stderr
        assert json.loads(run("pool-inspect", *args)) == state
        assert run("pool-block-read", "metadata", 0, 32, *args) == value
        # Move every backing zone so live records are covered regardless of GC placement.
        for zone in range(5):
            state = json.loads(run("pool-inspect", *args))
            volume = next(v for v in state["volumes"] if v["name"] == "metadata")
            target = state["groups"][1-volume["extents"][zone]["group"]]["id"]
            run("pool-move-start", "metadata", zone, target, *args)
            run("pool-move-pause", *args)
            run("pool-move-resume", *args)
            assert run("pool-block-read", "metadata", 0, 32, *args) == value
        run("pool-block-scrub", "metadata", *args)
        losses = list(itertools.combinations(range(width), tolerance))
        for pair in itertools.product(losses, repeat=2):
            survivors = [[p for i,p in enumerate(g) if i not in lost] for g,lost in zip(groups,pair)]
            selected = [*survivors[0], "--group", *survivors[1]]
            assert run("pool-block-read", "metadata", 0, 32, *selected) == value
            assert run("pool-read", "data", 0, 8, *selected) == bytes([81])*4096
        print(f"PASS {layout}: pool block overwrite/discard/GC, separate-process reopen, header/data migration, unrelated zoned data, {len(losses)**2} independent maximum-loss combinations", flush=True)
