#!/usr/bin/env python3
"""Recover native v9 in new processes using only four persistent member files.

--full uses sparse files of about 12.74 TiB each and writes two 4 KiB
pointer records per zone per member. Use a local sparse filesystem.
"""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import time


def checksum_reserve(binary):
    # 128 logical bands x 4096 stripes yield 8192 leaves plus their paths.
    # The members are sparse. No workload files are stored outside this root.
    files = ("a", "b", "c", "d")
    for rotating, requested in ((False, 4096), (True, 8192)):
        with tempfile.TemporaryDirectory(prefix="shora-v9-budget-") as root:
            def call(*args, reject=False):
                result = subprocess.run([binary, *map(str, args)], cwd=root, capture_output=True, timeout=90)
                assert result.returncode == int(reject), (args, result.returncode, result.stderr)
                return result.stdout

            def labels():
                result = []
                for name in files:
                    with Path(root, name).open("rb") as f:
                        result.append(f.read(1 << 20))
                return result

            for name in files:
                call("native-member-create", name, 16, 132, 192, 4096)
            command = ("native-array-create-rotating", "raid5") if rotating else ("native-array-create", "raid10")
            create = (*command, "reserve", 128, "--stripe-unit-kib", 4)
            option = "--checksum-dirty-pages"
            before = labels()
            for flags in ((option, 8192), ("--format", 8, option, 8192),
                          ("--format", 9, option, 4096, option, 8192),
                          *(("--format", 9, option, v) for v in (0, 1, -1, 16385, 2**32))):
                call(*create, *flags, *files, reject=True)
            assert labels() == before
            flags = (option, requested, "--format", 9) if rotating else ("--format", 9)
            call(*create, *flags, *files)
            call("native-volume-create", "data", 128, *files)
            payload = b"A" * 4096
            Path(root, "source").write_bytes(payload)
            call("native-write", "data", 0, "source", *files)
            info = json.loads(call("native-inspect", *files[::-1]))
            assert info["checksum_dirty_pages"] == requested
            assert call("native-read", "data", 0, 1, *files[::-1]) == payload
            print(f"PASS {info['layout']} persisted v9 checksum reserve {requested}", flush=True)


def cross_version(previous, binary, layout):
    with tempfile.TemporaryDirectory(prefix="shora-old-") as root:
        def call(exe, *args):
            return subprocess.run([exe, *map(str, args)], cwd=root, check=True, capture_output=True).stdout

        files = ("one", "two", "three", "four")
        for name in files:
            call(previous, "native-member-create", name, 2, 12, 32)
        call(previous, "native-array-create", layout, "legacy", 6, *files)
        call(previous, "native-volume-create", "data", 6, *files)
        payload = bytes(range(256)) * 530
        Path(root, "source").write_bytes(payload)
        call(previous, "native-write", "data", 0, "source", *files)
        assert json.loads(call(binary, "native-inspect", *files))["format_version"] == 8
        assert call(binary, "native-read", "data", 0, len(payload) // 512, *files) == payload
        call(binary, "native-write", "data", len(payload) // 512, "source", *files)
        assert call(previous, "native-read", "data", 0, len(payload) // 256, *files) == payload * 2
        print(f"PASS {layout} v8 previous writer, current reader/writer, previous reader", flush=True)


def exercise(binary, layout, width, full, previous):
    count, mib, cmr = (51632, 256, 134144) if full else (1032, 1, 768)
    logical = count - 4
    files = ("a", "b", "c", "d")
    with tempfile.TemporaryDirectory(prefix="shora-v9-") as root:
        def run(*args, reject=False):
            result = subprocess.run([binary, *map(str, args)], cwd=root, capture_output=True)
            if result.returncode != (1 if reject else 0):
                raise AssertionError((layout, args, result.returncode, result.stderr))
            return result.stdout

        def inspect():
            return json.loads(run("native-inspect", *files[::-1]))

        def previous_error():
            old = subprocess.run([previous, "native-inspect", *files], cwd=root, capture_output=True)
            assert old.returncode == 1 and not old.stdout, (old.returncode, old.stdout, old.stderr)
            return old.stderr

        run("native-member-create", "bad", mib, count, cmr, 2048, reject=True)
        for path in files:
            run("native-member-create", path, mib, count, cmr, 4096)
        # The v8-only file adapter capped a member at 1 TiB. Check what
        # it rejects before there is any checkpoint to interpret.
        blank = previous_error() if previous and full else None
        command = "native-array-create-rotating" if layout == "raid5" else "native-array-create"
        for flags in (("--format", 10), ("--format", 9, "--format", 8),
                      ("--stripe-unit-kib", 64, "--stripe-unit-kib", 64)):
            run(command, layout, "test", 100, *flags, *files, reject=True)
        run(command, layout, "test", 1025, "--format", 8, *files, reject=True)
        run(command, layout, "test", logical + 1, "--format", 9, *files, reject=True)
        flags = ("--format", 9, "--stripe-unit-kib", 64)
        if width == 2:
            flags = flags[2:] + flags[:2]
        run(command, layout, "test", 900, *flags, *files)
        run("native-volume-create", "data", 900, *files)
        run("native-grow-pool", logical - 900, *files)
        run("native-grow-volume", "data", logical - 900, *files)
        if previous:
            error = previous_error()
            if full and b"both device bootstrap copies are invalid" in blank:
                assert all(Path(root, path).stat().st_size > 1 << 40 for path in files)
                assert error == blank, (error, blank)
                print(f"PASS {layout} previous file adapter rejected oversized members before and after format",
                      flush=True)
            else:
                assert b"unsupported native checkpoint version" in error, error
                print(f"PASS {layout} previous reader rejected the v9 checkpoint", flush=True)
        info = inspect()
        assert info["layout"] == layout
        assert info["format_version"] == 9 and info["reserved_spares"] == 4
        assert 0 < info["checksum_dirty_pages"] <= 4096
        assert (info["checksum_dirty_pages"] == 4096) == full
        assert info["logical_zone_limit"] == logical and info["block_size"] == 4096
        assert info["metadata_bytes"] <= cmr * 2**20
        budget = info["checkpoint_budget"]
        assert budget["fits"] and budget["map_limit_bytes"] >= budget["map_required_bytes"] > 192 * 1024
        assert budget["required_bytes"] <= budget["limit_bytes"] == 192 * 1024
        zone = info["volumes"][0]
        assert zone["zones"] == logical and zone["capacity_blocks"] == width * mib * 256
        assert zone["zone_blocks"] == 1 << (zone["capacity_blocks"] - 1).bit_length()
        limit = logical * zone["zone_blocks"]
        start = limit - zone["zone_blocks"]
        expected = bytes(range(256)) * (256 * width + 16)
        Path(root, "source").write_bytes(expected)
        run("native-write", "data", start, "source", *files)
        run("native-grow-pool", 1, *files, reject=True)
        run("native-grow-pool", 2**32 - 1, *files, reject=True)
        run("native-write", "data", limit, "source", *files, reject=True)
        run("native-read", "data", limit, 1, *files, reject=True)
        started = time.monotonic()
        assert run("native-read", "data", start, len(expected) // 4096, "c", "a", "d", "b") == expected
        elapsed = time.monotonic() - started
        end = start + zone["capacity_blocks"]
        assert run("native-read", "data", end - 1, 1, *files) == bytes(4096)
        if end != limit:
            run("native-write", "data", end, "source", *files, reject=True)
        print(f"PASS {layout} {logical} zones, {logical * zone['capacity_blocks']} blocks, metadata {info['metadata_bytes']} B/member, "
              f"root budget {budget['required_bytes']} B, reopen+read {elapsed:.3f} s", flush=True)


def main():
    if not __debug__:
        raise SystemExit("assertions required")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin_dir", type=Path)
    parser.add_argument("--full", action="store_true")
    parser.add_argument("--previous", type=Path, help="v8-only shora executable for cross-version tests")
    args = parser.parse_args()
    previous = args.previous.resolve(strict=True) if args.previous else None
    binary = (args.bin_dir / "shora").resolve(strict=True)
    checksum_reserve(binary)
    for layout, width in (("raid0", 4), ("raid10", 2), ("raid5", 3), ("raid6", 2)):
        if previous:
            cross_version(previous, binary, layout)
            if args.full:
                # Always exercise the version check on members that even
                # the size-limited previous adapter can open.
                exercise(binary, layout, width, False, previous)
        exercise(binary, layout, width, args.full, previous)


if __name__ == "__main__":
    main()
