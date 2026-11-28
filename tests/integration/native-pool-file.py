#!/usr/bin/env python3
"""Multi-group HDD-only pool assembly and cross-group movement, separate CLI processes."""
import os
import itertools
import json
from pathlib import Path
import subprocess
import sys
import tempfile

cli = str(Path(sys.argv[1]).resolve())


def run(*args, ok=True):
    if os.environ.get("TAUSHORA_PAGED_CHECKSUMS") == "1" and args[0] == "native-array-create":
        args = ("native-array-create-paged", *args[1:])
    result = subprocess.run([cli, *map(str, args)], capture_output=True)
    if ok and result.returncode:
        raise RuntimeError(result.stderr.decode())
    if not ok:
        assert result.returncode, args
    return result.stdout


def joined(groups):
    args = []
    for group in groups:
        if args:
            args.append("--group")
        args.extend(group)
    return args


for layout, width, tolerance in (("mirror", 2, 1), ("raid5", 3, 1), ("raid6", 4, 2)):
    with tempfile.TemporaryDirectory(prefix="taushora-pool-") as tmp:
        root = Path(tmp)
        groups = [[root / f"group-{g}-member-{m}" for m in range(width)] for g in range(3)]
        for g, members in enumerate(groups):
            for member in members:
                run("native-member-create", member, 1, 12)
            run("native-array-create", layout, f"group-{g}", 10, *members)
        run("pool-create", "pool", *groups[0])
        run("pool-volume-create", "a", 2, *groups[0])
        payload = root / "payload"
        expected = bytes(range(256)) * 18
        payload.write_bytes(expected)
        run("pool-write", "a", 0, payload, *groups[0])
        original = json.loads(run("pool-inspect", *groups[0]))["volumes"][0]
        run("pool-add-group", *groups[0], "--new", *groups[1])
        args = joined(groups[:2])
        run("pool-grow-volume", "a", 3, *args)
        info = json.loads(run("pool-inspect", *args))
        assert info["volumes"][0]["uuid"] == original["uuid"]
        assert info["volumes"][0]["extents"][:2] == original["extents"]
        target = info["groups"][1]["id"]
        length = info["groups"][0]["zone_blocks"]
        run("pool-move-start", "a", 0, target, *args)
        run("pool-move-pause", *args)
        paused = json.loads(run("pool-inspect", *args))
        run("pool-move-step", *args)
        assert json.loads(run("pool-inspect", *args)) == paused
        run("pool-write", "a", len(expected) // 512, payload, *args, ok=False)
        other = bytes([43]) * 512
        payload.write_bytes(other)
        run("pool-write", "a", length, payload, *args)
        run("pool-move-resume", *args)
        assert run("pool-read", "a", 0, len(expected) // 512, *args) == expected
        assert run("pool-read", "a", length, 1, *args) == other
        info = json.loads(run("pool-inspect", *args))
        assert info["move"] is None and info["volumes"][0]["extents"][0]["group"] == 1
        run("pool-move-start", "a", 0, info["groups"][0]["id"], *args)
        run("pool-move-cancel", *args)
        assert run("pool-read", "a", 0, len(expected) // 512, *args) == expected
        run("pool-move-start", "a", 0, info["groups"][0]["id"], *args)
        run("pool-move-step", *args)
        run("pool-add-group", *args, "--new", *groups[2])
        args = joined(groups)
        run("pool-grow-volume", "a", 3, *args)
        run("pool-scrub", *args)
        # Recovery uses only member files. Group order and member order are not identities.
        assert run("pool-read", "a", 0, len(expected) // 512, *joined([list(reversed(g)) for g in reversed(groups)])) == expected
        loss_sets = list(itertools.combinations(range(width), tolerance))
        checks = 0
        for missing in itertools.product(loss_sets, repeat=3):
            survivors = [[p for m, p in enumerate(group) if m not in lost] for group, lost in zip(groups, missing)]
            assert run("pool-read", "a", 0, len(expected) // 512, *joined(survivors)) == expected
            assert run("pool-read", "a", length, 1, *joined(survivors)) == other
            checks += 1
        partial = joined([groups[0], groups[2]])
        assert run("pool-read", "a", 0, len(expected) // 512, *partial) == expected
        partial_info = json.loads(run("pool-inspect", *partial))
        assert not partial_info["groups"][1]["available"]
        failed_zone = next(i for i, x in enumerate(partial_info["volumes"][0]["extents"]) if x["group"] == 1)
        run("pool-read", "a", failed_zone * length, 1, *partial, ok=False)
        run("pool-inspect", *joined(groups[1:]), ok=False)
        print(f"PASS: {layout} multi-group pool; stable growth, frozen-source migration, unrelated writes, cancellation, reordered discovery, {checks} independent maximal-loss combinations and unavailable-group isolation", flush=True)
