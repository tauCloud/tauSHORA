#!/usr/bin/env python3
"""Separate-process scrub/rebalance, foreground writes and HDD-only loss recovery."""
import os
import itertools
from pathlib import Path
import json
import subprocess
import sys
import tempfile

cli = str(Path(sys.argv[1]).resolve())


def run(*args, ok=True):
    result = subprocess.run([cli, *map(str, args)], capture_output=True)
    if ok and result.returncode:
        raise RuntimeError(result.stderr.decode())
    if not ok:
        assert result.returncode, args
    return result.stdout


for layout, width, tolerance in (("mirror", 2, 1), ("raid5", 3, 1), ("raid6", 4, 2)):
    with tempfile.TemporaryDirectory(prefix="taushora-maintenance-") as tmp:
        root = Path(tmp)
        members = [root / f"member-{i}" for i in range(width)]
        for path in members:
            run("native-member-create", path, 1, 8)
        run("native-array-create", layout, "maintenance", 6, *members)
        run("native-volume-create", "data", 2, *members)
        run("native-volume-create", "block", 4, *members)
        run("block-create", "block", 128, *members)
        payload = root / "input"
        expected = bytes(range(256)) * 1538
        for offset in range(0, len(expected), 128 * 1024):
            payload.write_bytes(expected[offset:offset + 128 * 1024])
            run("native-write", "data", offset // 512, payload, *members)
        block_value = bytes([41]) * 4096
        payload.write_bytes(block_value)
        run("block-write", "block", 3, payload, *members)

        def inspect():
            return json.loads(run("native-inspect", *members))

        for kind in ("scrub", "rebalance"):
            run("native-job-start", kind, *members)
            run("native-job-start", kind, *members, ok=False)
            run("native-job-pause", *members)
            paused = inspect()
            run("native-job-step", *members)
            # The step's writable assembly writes only its recovery checkpoint (RFC 0023 J4).
            stepped = inspect()
            assert stepped.pop("sequence") == paused["sequence"] + 1
            assert stepped == {key: value for key, value in paused.items() if key != "sequence"}
            assert paused["maintenance"]["kind"] == kind
            assert paused["maintenance"]["paused"]
            # Foreground writes remain available while a durable job is paused.
            suffix = bytes([53 if kind == "scrub" else 59]) * 512
            payload.write_bytes(suffix)
            run("native-write", "data", len(expected) // 512, payload, *members)
            expected += suffix
            run("native-job-resume", *members)
            assert inspect()["maintenance"] is None
            assert run("native-read", "data", 0, len(expected) // 512, *members) == expected
            assert run("block-read", "block", 3, 1, *members) == block_value

            # Each invocation reassembles and advances to a durable zone boundary.
            run("native-job-start", kind, *members)
            steps = 0
            while inspect()["maintenance"] is not None:
                run("native-job-step", *members)
                steps += 1
                assert steps <= 6
                block_value = bytes([70 + steps]) * 4096
                payload.write_bytes(block_value)
                run("block-write", "block", 3, payload, *members)
            assert steps == 6
            run("native-job-start", kind, *members)
            run("native-job-step", *members)
            run("native-job-cancel", *members)
            assert inspect()["maintenance"] is None
            run("native-scrub", *members)
            run("block-scrub", "block", *members)
            for missing in itertools.combinations(range(width), tolerance):
                survivors = [p for i, p in enumerate(members) if i not in missing]
                assert run("native-read", "data", 0, len(expected) // 512, *survivors) == expected
                assert run("block-read", "block", 3, 1, *survivors) == block_value
            run("native-job-start", kind, *members)
            run("native-job-pause", *members)
            replacement = root / f"replacement-{kind}"
            run("native-member-create", replacement, 1, 8)
            run("native-replace", 0, replacement, *members[1:])
            members[0] = replacement
            run("native-resume", *members)
            assert inspect()["maintenance"] is None and inspect()["rebuild"] is None
            assert run("native-read", "data", 0, len(expected) // 512, *members) == expected
            assert run("block-read", "block", 3, 1, *members) == block_value
            run("native-scrub", *members)
        print(f"PASS: native maintenance {layout}; pause/resume, process-per-zone steps, cancellation, foreground native/block writes, every maximal member-loss set and absent-member replacement preemption", flush=True)
