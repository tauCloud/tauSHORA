#!/usr/bin/env python3
"""Offline repairing scrub with a bound write log on disposable files."""
import argparse
from contextlib import contextmanager
import json
from pathlib import Path
from runpy import run_path
import struct
import subprocess
import tempfile

from shorafs import mounted, require


def damage_map(member):
    # Both slots can still contain a native page. Pick one from the
    # newest generation, immediately after a successful checkpoint.
    image = member.read_bytes()
    magic = b"tauSHORA-native-page"
    pages = []
    for pos in range(0, len(image), 4096):
        if image.startswith(magic, pos + 4):
            at = pos + 4 + len(magic) + 4
            size, = struct.unpack_from("<I", image, at)
            generation, = struct.unpack_from("<Q", image, at + 4 + size)
            pages.append((generation, pos))
    require(pages, "missing native map")
    at = max(pages)[1] + 137
    with member.open("r+b") as out:
        out.seek(at)
        out.write(bytes([image[at] ^ 1]))


def exercise(binary, root, layout, frontend):
    cli, fs = binary / "shora", binary / "shorafs"
    helper = binary / "shora_test_logged_session"
    members = [root / name for name in "abcd"]
    logs = [root / name for name in ("first", "second")]
    options = ["--write-log", logs[0], "--write-log", logs[1]]
    point = root / "mnt"
    point.mkdir()

    def run(*args, refusal=None):
        result = subprocess.run(list(map(str, args)), cwd=root, capture_output=True, timeout=60)
        if refusal is None:
            require(result.returncode == 0, (args, result.stderr))
        else:
            require(result.returncode == 1 and refusal in result.stderr, (args, result.stderr))
        return result.stdout

    @contextmanager
    def mount(*flags):
        if frontend == "dispatch":
            packets = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))
            with packets["dispatch"](binary / "shorafs_dispatch", members, *flags) as send:
                packets["initialize"](send)
                yield lambda: packets["compare"](send, packets["opened"](send, b"destination"), expected)
        else:
            with mounted(fs, members, point, *flags):
                yield lambda: require((point / "destination").read_bytes() == expected, "wrong mounted file")

    def repair():
        before = [log.read_bytes() for log in logs]
        run(cli, "fs", "log-detach", "files", *logs, *members,
            refusal=b"write log requires clean native media and journal")
        run(cli, "fs", "media", "--repair", *members, refusal=b"write log required")
        run(helper, "verify")
        report = json.loads(run(cli, "fs", "log-repair", "files", *logs, *members))
        require(report["resolved"] and report["errors"] == report["repaired_metadata"] == 1, report)
        require([log.read_bytes() for log in logs] == before, "changed log contents")
        run(fs, "check", "files", *members, refusal=b"write log required")
        run(fs, "check", "files", *options, *members)
        run(helper, "verify")

    for member in members:
        run(cli, "native-member-create", member, 1, 16, 16, 4096)
    run(cli, "native-array-create", layout, "logged", 8, "--format", 9, *members)
    run(cli, "native-volume-create", "files", 6, *members)
    run(fs, "mkfs", "files", "--format", 3, "--metadata-pages", 128, *members)
    for log in logs:
        run(cli, "fs", "log-create", log, 131072)
    run(cli, "fs", "log-bind", "files", "--log-block", 512, *logs, *members)
    run(helper, "seed")
    run(helper, "step")
    damage_map(members[0])
    repair()
    run(cli, "fs", "log-detach", "files", *logs, *members, refusal=b"write log needs drain")

    expected = bytearray([19]) * 8192
    expected[4095:4097] = bytes([71, 71])
    if frontend:
        with mount(*options, "--read-only") as compare:
            compare()
            run(cli, "fs", "log-repair", "files", *logs, *members, refusal=b"already in use")
        with mount(*options, "--drain-log"):
            run(cli, "fs", "log-repair", "files", *logs, *members, refusal=b"already in use")
    else:
        run(helper, "drain")
    damage_map(members[1])
    repair()
    run(cli, "fs", "log-detach", "files", *logs, *members)
    run(fs, "check", "files", *members)
    require(json.loads(run(cli, "fs", "fsck", "files", *members))["clean"], "fsck failed")
    require(not json.loads(run(cli, "native-scrub", *members))["errors"], "native damage")
    require(run(cli, "fs", "read", "files", 2, 0, len(expected), *members) == expected, "wrong file")
    if frontend:
        with mount("--read-only") as compare:
            compare()
    print("PASS", layout, "bound repair with carried page and after drain, detach and fsck", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path)
    modes = parser.add_mutually_exclusive_group()
    for mode in ("mounted", "dispatch"):
        modes.add_argument("--" + mode, dest="frontend", action="store_const", const=mode)
    args = parser.parse_args()
    for raid in ("raid10", "raid5", "raid6"):
        with tempfile.TemporaryDirectory(prefix="log-scrub-") as tmp:
            exercise(args.bin.resolve(), Path(tmp), raid, args.frontend)
