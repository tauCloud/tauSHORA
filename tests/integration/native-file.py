#!/usr/bin/env python3
"""Persistent native stripes, replicated tails and volume ownership across processes."""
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
        result = subprocess.run([str(binary), *map(str, args)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if result.returncode:
            raise RuntimeError(f"{args[0]} failed: {result.stderr.decode(errors='replace')}")
        return result.stdout

    with tempfile.TemporaryDirectory(prefix="taushora-native-files-") as temp:
        root = Path(temp)
        for layout, width, tolerance in [("mirror", 2, 1), ("raid5", 3, 1), ("raid6", 4, 2)]:
            members = [root / f"{layout}-{i}" for i in range(width)]
            for member in members:
                run("native-member-create", member, 1, 8)
            run("native-array-create", layout, "native-test", 4, *members)
            run("native-volume-create", "a", 2, *members)
            run("native-volume-create", "b", 1, *members)
            expected = bytes((i * 31 + 19) % 256 for i in range(128 * 1024 + 512))
            source = root / "payload"
            source.write_bytes(expected)
            run("native-write", "a", 0, source, *members)
            source.write_bytes(bytes([93]) * 512)
            run("native-write", "b", 0, source, *reversed(members))
            assert run("native-read", "a", 0, len(expected) // 512, *members) == expected
            run("native-scrub", *members)
            run("native-grow-pool", 1, *members)
            run("native-grow-volume", "a", 2, *members)
            state = json.loads(run("native-inspect", *members))
            assert state.get("paged_checksums") is True
            # File members report 0/0 limits, so v8 enforces the unlimited-device caps (RFC 0023 3.3).
            assert state["logical_max_open"] == 128 and state["logical_max_active"] == 128
            assert 1 <= state["reserved_spares"] <= 2
            budget = state["checkpoint_budget"]
            assert budget["limit_bytes"] == 192 * 1024 and budget["replacement_bytes"] == 4096
            assert budget["fits"] and budget["replacement_bytes"] < budget["required_bytes"] <= budget["limit_bytes"]
            assert json.loads(run("native-inspect", *members[1:]))["checkpoint_budget"] == budget
            volumes = {v["id"]: v for v in state["volumes"]}
            assert volumes["a"]["zones"] == 4 and volumes["b"]["zones"] == 1
            final_zone = volumes["a"]["zone_blocks"] * 3
            source.write_bytes(expected)
            run("native-write", "a", final_zone, source, *members)
            run("native-reset", "a", 0, *members)
            run("native-scrub", *members)
            for lost in itertools.combinations(range(width), tolerance):
                survivors = [m for i, m in enumerate(members) if i not in lost]
                assert run("native-read", "a", 0, 1, *survivors) == bytes(512)
                assert run("native-read", "b", 0, 1, *survivors) == bytes([93]) * 512
                assert run("native-read", "a", final_zone, len(expected) // 512, *survivors) == expected
            print(f"PASS {layout}: persistent stripes/tails, process restart, isolated reset/growth, {tolerance}-member loss")


if __name__ == "__main__":
    main()
