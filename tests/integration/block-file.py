#!/usr/bin/env python3
"""Conventional random I/O and physical segment GC across independent processes."""
import argparse
import itertools
import json
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    binary = parser.parse_args().binary.resolve(strict=True)

    def run(*args):
        if os.environ.get("TAUSHORA_PAGED_CHECKSUMS") == "1" and args[0] == "native-array-create":
            args = ("native-array-create-paged", *args[1:])
        if os.environ.get("TAUSHORA_CHECKPOINTED_RECOVERY") == "1" and args[0] in ("block-create", "pool-block-create"):
            args = (args[0] + "-checkpointed", *args[1:])
        elif os.environ.get("TAUSHORA_PAGED_MAP") == "1" and args[0] in ("block-create", "pool-block-create"):
            args = (args[0] + "-paged", *args[1:])
        result = subprocess.run([str(binary), *map(str, args)], capture_output=True)
        if result.returncode:
            raise RuntimeError(f"{args[0]} failed: {result.stderr.decode(errors='replace')}")
        return result.stdout

    with tempfile.TemporaryDirectory(prefix="taushora-block-files-") as temp:
        root = Path(temp)
        for layout, width, tolerance in [("mirror", 2, 1), ("raid5", 3, 1), ("raid6", 4, 2)]:
            members = [root / f"{layout}-{i}" for i in range(width)]
            for member in members:
                run("native-member-create", member, 1, 6)
            run("native-array-create", layout, "block-test", 5, *members)
            run("native-volume-create", "block", 5, *members)
            run("block-create", "block", 64, *members)
            info = json.loads(run("block-inspect", "block", *members))
            assert info["block_size"] == 4096 and info["blocks"] == 64
            assert info.get("paged_mapping", False) == (os.environ.get("TAUSHORA_PAGED_MAP") == "1" or os.environ.get("TAUSHORA_CHECKPOINTED_RECOVERY") == "1")
            assert info["checkpointed_recovery"] == (os.environ.get("TAUSHORA_CHECKPOINTED_RECOVERY") == "1")
            if info["checkpointed_recovery"]:
                assert info["recovery_records_read"] == 0
            oracle = [bytes(32 * 4096), bytes(32 * 4096)]
            source = root / "payload"
            # More than a complete ring of records. No explicit collection in
            # the loop: allocation must invoke physical GC to make progress.
            for step in range(80):
                half = step % 2
                oracle[half] = bytes((i * 13 + step * 7) % 256 for i in range(32 * 4096))
                source.write_bytes(oracle[half])
                run("block-write", "block", half * 32, source, *members)
            run("block-discard", "block", 0, 32, *members)
            oracle[0] = bytes(32 * 4096)
            run("block-gc", "block", *members)
            run("block-scrub", "block", *members)
            for lost in itertools.combinations(range(width), tolerance):
                survivors = [m for i, m in enumerate(members) if i not in lost]
                for half in range(2):
                    assert run("block-read", "block", half * 32, 32, *survivors) == oracle[half]
            print(f"PASS {layout}: random overwrite, discard, physical GC, process recovery, {tolerance}-member loss", flush=True)


if __name__ == "__main__":
    main()
