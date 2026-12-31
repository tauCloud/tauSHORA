#!/usr/bin/env python3
"""Cross-process, offline filesystem operations with no FUSE or external cache."""
import argparse
import fcntl
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


def exercise(bindir, array_format, version, logged):
    with tempfile.TemporaryDirectory(prefix="shorafs-ops-") as root:
        def run(*args, ok=True, program="shora", fenced=False):
            result = subprocess.run([bindir / program, *map(str, args)], cwd=root, capture_output=True, timeout=60)
            if fenced:
                assert result.returncode == 1 and b"write log required" in result.stderr, (args, result)
                assert not result.stdout
                return
            if result.returncode != (0 if ok else 1):
                raise AssertionError((args, result.returncode, result.stdout, result.stderr))
            return result.stdout

        def fs(*args, **kwargs):
            return json.loads(run("fs", *args, **kwargs))

        def snapshot(extra=()):
            contents = []
            for name in (*files, *extra):
                with (Path(root) / name).open("rb") as f:
                    contents.append(hashlib.file_digest(f, "sha256").digest())
            return contents

        files = ["a", "b", "c", "d"]
        roster = [json.loads(run("native-member-create", name, 1, 16, 32, 4096))["member"] for name in files]
        run("native-array-create", "raid10", "offline", 8, "--format", array_format, *files)
        run("native-volume-create", "data", 6, *files)
        run("native-volume-create", "blank", 1, *files)
        run("mkfs", "data", "--format", version, "--metadata-pages", 96, *files, program="shorafs")
        before = snapshot()
        checked = run("check", "data", "--bounded", *reversed(files), ok=version == 3, program="shorafs")
        if version == 3:
            assert b"entries=0, format=3" in checked
            root_info = fs("list", "data", *reversed(files))
            assert root_info["ino"] == 1 and root_info["directory"]
            assert root_info == fs("list", "data", *files[1:])
        else:
            run("fs", "list", "data", *files, ok=False)
        for args in (("read", "data", 1, 0, 0, *files), ("read", "data", 1, 0, 0),
                     ("read", "data", -2, 0, 1, *files), ("list", "data", "--repair", *files),
                     ("read", "data", 5, 0, 1, "--repair", *files), ("list", "blank", *files)):
            assert not run("fs", *args, ok=False)
        state = fs("status", "data", *reversed(files))
        assert state["roster"] == roster
        assert state["array_format"] == array_format and state["fs_format"] == version
        assert state["layout"] == "raid10" and state["members"] == state["supplied"] == 4
        assert state["redundancy_restored"] and not state["rebuilding"] and not state["maintenance"]
        assert state["zones"] == 6 and state["capacity_bytes"] == 12 << 20
        assert state["metadata_pages"] == 96 and not state["live_bytes"] and not state["inodes"]
        clean = fs("fsck", "data", *files)
        assert clean["clean"] and clean["complete"] and clean["transaction"]
        assert clean["fs_format"] == version and not clean["findings"] and not clean["repaired"]
        assert clean == fs("fsck", "data", "--repair", *files)
        assert clean == fs("fsck", "data", *files[1:])
        missing = fs("fsck", "blank", "--repair", *files, ok=False)
        assert not missing["complete"] and not missing["clean"] and missing["findings"] and not missing["repaired"]
        for args in ((), ("fsck",), ("status", "blank", *files), ("bogus", "data", *files),
                     ("fsck", "data", "--repair"), ("status", "data", "--repair", *files),
                     ("fsck", "data", "--fix", *files), ("fsck", "data", *files, "--repair")):
            run("fs", *args, ok=False)
        with (Path(root) / "b").open("rb+") as owner:
            fcntl.flock(owner, fcntl.LOCK_EX)
            run("fs", "fsck", "data", "--repair", *files, ok=False)
            run("fs", "list", "data", *files, ok=False)
        assert snapshot() == before, "offline probes or no-op repair altered a member"
        target = ["grow", "data", "--metadata-pages", 128, "--zones", 9]
        if array_format == 9 and version == 3:
            logs = ["log-a", "log-b"]
            for log in logs:
                fs("log-create", log, 1 << 20)
            run("fs", "log-bind", "data", *logs, *files[1:], ok=False)
            assert snapshot() == before
            run("fs", "log-bind", "data", "--log-block", 1024, *logs, *files, ok=False)
            bound = fs("log-bind", "data", "--log-block", 512, *logs, *files)
            assert bound["bound"] and bound["log_block"] == 512
            run("fs", "log-bind", "data", "--log-block", 4096, *logs, *files, ok=False)
            assert fs("log-bind", "data", *logs, *files)["log_block"] == 512
            (Path(root) / "block").write_bytes(bytes(4096))
            run("native-member-create", "spare", 1, 16, 32, 4096)
            bound = snapshot([*logs, "spare"])
            if logged:
                flags = ["--write-log", logs[0], "--write-log", logs[1]]
                assert b"format=3, log_block=512" in run("check", "data", *flags, *files, program="shorafs")
                for invalid in (flags[:2], flags[2:] + flags[:2], flags + flags[:2], [*flags, "--bounded"]):
                    run("check", "data", *invalid, *files, program="shorafs", ok=False)
                for invalid in (["--stage", "scratch", 65536], ["--pipeline-writes"], ["--tier", "tier"],
                                ["--admin", "/absent"], ["--read-only", "--drain-log"]):
                    run("mount", "data", "absent", *flags, *invalid, *files, program="shorafs", ok=False)
                assert not (Path(root) / "scratch").exists()
                assert snapshot([*logs, "spare"]) == bound
            for args in (("fs", "fsck", "data"), ("fs", "fsck", "data", "--repair"),
                         ("fs", "list", "data"), ("fs", *target, "--apply"), ("fs", "media", "--repair"),
                         ("native-read", "data", 0, 1), ("native-write", "data", 0, "block"),
                         ("native-reset", "data", 0),
                         ("native-replace", 0, "spare"), ("native-resume",),
                         ("native-grow-volume", "data", 1), ("native-grow-pool", 1)):
                run(*args, *files, fenced=True)
            for flags in ([], ["--read-only"]):
                # The assembly must refuse before trying to open /dev/fuse.
                run("mount", "data", "absent", *flags, *files, program="shorafs", fenced=True)
            run("check", "data", *files[1:], program="shorafs", fenced=True)
            run("grow", "data", "--metadata-pages", 128, *files, program="shorafs", fenced=True)
            run("fs", "log-detach", "data", *reversed(logs), *files, ok=False)
            assert snapshot([*logs, "spare"]) == bound
            assert not fs("log-detach", "data", *logs, *reversed(files))["bound"]
            assert fs("fsck", "data", *files) == clean
            fs("log-create", "single", 1 << 20)
            bound = fs("log-bind", "data", "--log-block", 4096, "--single", "single", *files)
            assert bound["bound"] and bound["log_block"] == 4096
            assert not fs("log-detach", "data", "--single", "single", *files)["bound"]
            before = snapshot()
        if version == 4:
            fs("log-create", "refused", 1 << 20)
            clean_log = snapshot(["refused"])
            run("fs", "log-bind", "data", "--single", "refused", *files, ok=False)
            run("mount", "data", "absent", "--write-log", "refused", *files, program="shorafs", ok=False)
            assert snapshot(["refused"]) == clean_log
            run("fs", *target, *files, ok=False)
            run("fs", *target, "--apply", *files, ok=False)
            assert snapshot() == before and not state["kept_history_bytes"] and not state["used_bytes"]
        else:
            plan = fs(*target, *files)
            assert plan["changed"] and not plan["applied"]
            assert (plan["pool_zones"], plan["volume_zones"], plan["metadata_pages"]) == (8, 6, 96)
            assert (plan["target_pool_zones"], plan["target_volume_zones"], plan["target_metadata_pages"]) == (10, 9, 128)
            assert plan["target_capacity_bytes"] == 18 << 20 and plan["capacity_bytes"] == 12 << 20
            for options in ((), ("--apply",), ("--zones", 5), ("--zones", 99), ("--zones", -1),
                            ("--zones", 2**32), ("--zones", 8, "--zones", 9), ("--metadata-pages", 95),
                            ("--metadata-pages", 2**32), ("--pages", 97), ("--zones", 10, "--apply", "--apply")):
                run("fs", "grow", "data", *options, "--apply", *files, ok=False)
            run("fs", *target, "--apply", *files[1:], ok=False)
            assert snapshot() == before, "plan or refusal altered a member"
            assert fs(*target, "--apply", *files) == dict(plan, applied=True)
            expanded = fs("status", "data", *files)
            assert expanded["zones"] == 9 and expanded["metadata_pages"] == 128
            assert expanded["capacity_bytes"] == plan["target_capacity_bytes"]
            assert fs("fsck", "data", *files) == clean
            before = snapshot()
            again = fs(*target, "--apply", *reversed(files))
            assert not again["changed"] and not again["applied"] and snapshot() == before
            assert fs("grow", "data", "--zones", 0, "--metadata-pages", 128, *files) == again
        # Seal full native stripes on the neighbouring volume, then damage
        # one physical copy. The filesystem itself must remain unchanged.
        payload = bytes(range(256)) * 4096
        (Path(root) / "input").write_bytes(payload)
        run("native-write", "blank", 0, "input", *files)
        before = snapshot()
        report = fs("media", *reversed(files))
        assert report["clean"] and report["complete"] and report["stripes"]
        assert fs("media", "--repair", *files) == report
        assert not fs("media", *files[1:], ok=False)["clean"]
        run("fs", "media", "--repair", *files[1:], ok=False)
        assert snapshot() == before
        with (Path(root) / files[0]).open("rb+") as member:
            # Locate the repeated payload inside the emulator's 16 data
            # zones without depending on the initial choice of band.
            pos = member.seek(-(16 << 20), 2)
            offset = member.read().index(payload[:4096])
            member.seek(pos + offset)
            member.write(b"X")
        damaged = snapshot()
        report = fs("media", *files, ok=False)
        assert not report["clean"] and report["shard_errors"] == 1 and not report["uncorrectable"]
        assert snapshot() == damaged
        repaired = fs("media", "--repair", *reversed(files))
        assert repaired["verified"] and repaired["clean"] and repaired["repaired_zones"] == 1
        assert fs("media", *files)["clean"]
        assert run("native-read", "blank", 0, 256, *files) == payload
        assert fs("fsck", "data", *files) == clean
        print(f"PASS RAID10 v{array_format} offline media audit, single-shard repair and second cold check")
        if version != 4:
            print(f"PASS RAID10 v{array_format} Format {version} atomic growth, invalid targets and idempotent retry")
        print(f"PASS RAID10 v{array_format} Format {version} offline status, fsck, busy owner and no-op repair")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--format", type=int, choices=(3, 4))
    parser.add_argument("--logged", action="store_true", help="exercise bound read-only check and mount refusals")
    args = parser.parse_args()
    if args.logged:
        if args.format == 4:
            parser.error("--logged requires --format 3")
        args.format = 3
    for version in ([args.format] if args.format else [2, 3, 4]):
        exercise(args.bindir.resolve(), min(version + 6, 9), version, args.logged)


if __name__ == "__main__":
    main()
