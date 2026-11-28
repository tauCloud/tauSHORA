#!/usr/bin/env python3
"""Rebuild persistent native members while preserving zoned and translated volumes."""
import os
import argparse
import itertools
import json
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
        result = subprocess.run([str(binary), *map(str, args)], capture_output=True)
        if result.returncode:
            raise RuntimeError(f"{args[0]} failed: {result.stderr.decode(errors='replace')}")
        return result.stdout

    with tempfile.TemporaryDirectory(prefix="taushora-native-rebuild-") as temp:
        root = Path(temp)
        for layout, width, tolerance in [("mirror", 2, 1), ("raid5", 3, 1), ("raid6", 4, 2)]:
            original = [root / f"{layout}-{i}" for i in range(width)]
            replacement = root / f"{layout}-new"
            for member in original:
                run("native-member-create", member, 1, 10)
            run("native-member-create", replacement, 1, 14)
            run("native-array-create", layout, "native-rebuild", 8, *original)
            run("native-volume-create", "raw", 2, *original)
            run("native-volume-create", "block", 5, *original)
            run("block-create", "block", 64, *original)
            source = root / "payload"
            raw = bytes((i * 17 + 31) % 256 for i in range(128 * 1024 + 512))
            source.write_bytes(raw)
            run("native-write", "raw", 0, source, *original)
            block = bytes((i * 7 + 43) % 256 for i in range(128 * 1024))
            source.write_bytes(block)
            run("block-write", "block", 0, source, *original)
            # The failed old member is absent at enrollment. The new member is
            # explicitly a rebuilding destination, not a healthy replacement.
            for suffix, zone_mib, count in [("short", 1, 9), ("different-zone-size", 2, 14)]:
                candidate = root / f"{layout}-{suffix}"
                run("native-member-create", candidate, zone_mib, count)
                result = subprocess.run([str(binary), "native-replace", "0", str(candidate),
                                         *map(str, original[1:])], capture_output=True)
                assert result.returncode and b"replacement" in result.stderr, result.stderr
                assert json.loads(run("native-inspect", *original))["rebuild"] is None
            run("native-replace", 0, replacement, *original[1:])
            members = [replacement, *original[1:]]
            state = json.loads(run("native-inspect", *members))
            assert state["rebuild"] and not state["redundancy_restored"]
            run("native-pause", *members)
            state = json.loads(run("native-inspect", *members))
            assert state["rebuild"]["paused"] and not state["metadata_pending"]
            # Foreground operations on both interfaces remain possible while
            # copying is paused. New data is durable on the enrolled roster.
            source.write_bytes(bytes([197]) * 4096)
            run("block-write", "block", 3, source, *members)
            block = block[:3 * 4096] + source.read_bytes() + block[4 * 4096:]
            raw_zone = next(v["zone_blocks"] for v in state["volumes"] if v["id"] == "raw")
            source.write_bytes(bytes([199]) * 512)
            run("native-write", "raw", raw_zone, source, *members)
            run("native-resume", *members)
            run("native-resume", *members)  # Idempotent after completion.
            state = json.loads(run("native-inspect", *members, original[0]))
            assert state["rebuild"] is None and state["redundancy_restored"]
            over_prefix = subprocess.run([str(binary), "native-grow-pool", "2", *map(str, members)], capture_output=True)
            assert over_prefix.returncode and b"spare band" in over_prefix.stderr, over_prefix.stderr
            run("native-scrub", *members)
            run("block-scrub", "block", *members)
            for lost in itertools.combinations(range(width), tolerance):
                survivors = [m for i, m in enumerate(members) if i not in lost]
                assert run("native-read", "raw", 0, len(raw) // 512, *survivors) == raw
                assert run("native-read", "raw", raw_zone, 1, *survivors) == bytes([199]) * 512
                assert run("block-read", "block", 0, 32, *survivors) == block
            print(f"PASS {layout}: absent-member enrollment, durable pause/resume, concurrent-volume mutations, data/tail rebuild, stale-member quarantine, {tolerance}-member loss", flush=True)

            # After retiring the last original member there is no shorter disk
            # left to constrain growth. Only the persisted prefix may do so.
            for slot in range(1, width):
                candidate = root / f"{layout}-new-{slot}"
                run("native-member-create", candidate, 1, 14 + slot)
                survivors = members[:slot] + members[slot + 1:]
                run("native-replace", slot, candidate, *survivors)
                members[slot] = candidate
                run("native-resume", *members)
            run("native-grow-pool", 1, *members)
            blocked = subprocess.run([str(binary), "native-grow-pool", "1", *map(str, reversed(members))],
                                     capture_output=True)
            assert blocked.returncode and b"spare band" in blocked.stderr, blocked.stderr
            run("native-scrub", *members)
            for lost in itertools.combinations(range(width), tolerance):
                survivors = [m for i, m in enumerate(members) if i not in lost]
                assert run("native-read", "raw", 0, len(raw) // 512, *survivors) == raw
                assert run("block-read", "block", 0, 32, *survivors) == block
            print(f"PASS {layout}: all {width} members replaced with 14+ zones, original 10-zone "
                  "prefix preserved after reopening and growth, short and incompatible disks rejected", flush=True)

            # Each native-step invocation is a new process. A destination prefix
            # larger than its 1 MiB scan quantum must not trap it in repeated
            # read-only verification with no durable progress.
            large = [root / f"{layout}-step-{i}" for i in range(width)]
            target = root / f"{layout}-step-new"
            for member in [*large, target]:
                run("native-member-create", member, 4, 4)
            run("native-array-create", layout, "step-rebuild", 2, *large)
            run("native-volume-create", "raw", 2, *large)
            chunks = [bytes((i * 19 + block * 23) % 256 for i in range(128 * 1024)) for block in range(24)]
            chunks.append(bytes([239]) * 512)
            lba = 0
            for chunk in chunks:
                source.write_bytes(chunk)
                run("native-write", "raw", lba, source, *large)
                lba += len(chunk) // 512
            run("native-replace", 0, target, *large[1:])
            members = [target, *large[1:]]
            for step in range(64):
                before = json.loads(run("native-inspect", *members))
                if before["rebuild"] is None:
                    break
                run("native-step", *members)
                after = json.loads(run("native-inspect", *members))
                if not before["metadata_pending"]:
                    assert after["sequence"] > before["sequence"], "native-step must reach a durable checkpoint"
            else:
                raise AssertionError("separate-process native-step did not finish")
            assert json.loads(run("native-inspect", *members))["redundancy_restored"]
            run("native-scrub", *members)
            for lost in itertools.combinations(range(width), tolerance):
                survivors = [m for i, m in enumerate(members) if i not in lost]
                lba = 0
                for chunk in chunks:
                    assert run("native-read", "raw", lba, len(chunk) // 512, *survivors) == chunk
                    lba += len(chunk) // 512
            print(f"PASS {layout}: separate-process native-step crosses multi-quantum prefixes, completes and survives member loss", flush=True)


if __name__ == "__main__":
    main()
