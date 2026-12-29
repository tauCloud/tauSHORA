"""S6 file jobs and member timing on disposable QEMU null_blk devices."""

from contextlib import ExitStack
import json
import os
from pathlib import Path
import shutil

import s6archive as archive
import s6candidate as candidate
import s6dispatch as dispatch
import s6guest as guest
from s6guest import require, run
import s6matrix as matrix
from s6member import MemberWindows
import s6sequence as sequence

MODES = ("base", "defer", "group")
PROFILE = "explicit-close"
ZONES = 24
BLOCK = 4096


def volume(layout):
    width = matrix.LAYOUTS[layout]
    # The Linux scratch fixture has 8 MiB zones with 6 MiB usable.
    # RAID5 rounds its logical zone length up to a power of two.
    return dict(id="files", zones=ZONES, capacity_blocks=width * 6 * guest.MIB // BLOCK,
                zone_blocks=(1 << (width - 1).bit_length()) * 8 * guest.MIB // BLOCK)


def options(layout, stack, mode):
    require(layout in matrix.LAYOUTS and stack in guest.STACKS and mode in MODES, "bad Linux fixture")
    profile = ("window6" if layout == "raid5" else "window8") if mode == "group" else "base"
    result = ["--linux", "--member-stats", *sequence.options(stack, profile)]
    if layout != "raid10" and "--nearby-mirror-reads" in result:
        result.remove("--nearby-mirror-reads")
    if mode == "base":
        result.append("--no-defer-band-close")
    elif mode == "defer":
        result.append("--defer-band-close")
    if mode == "group" and stack == candidate.T1:
        result.append("--stage-tree-cache")
    return result


def order(rep):
    """Rotate modes and layout order. Alternate the stack within each adjacent pair."""
    require(type(rep) is int and rep in matrix.ROUNDS, "invalid round")
    layouts = tuple(matrix.LAYOUTS)
    for i, layout in enumerate(layouts[rep - 1:] + layouts[:rep - 1]):
        for j, mode in enumerate(MODES[rep - 1:] + MODES[:rep - 1]):
            for stack in guest.STACKS[::1 if (i + j + rep) % 2 else -1]:
                yield layout, stack, mode, rep


def _scratch(config, device):
    # Only the fresh, memory-backed null_blk node created for this
    # process by tests/integration/linux-zoned.py is eligible.
    require(config.parent == Path("/sys/kernel/config/nullb") and config.resolve() == config
            and config.name.startswith(f"taushora-linux-{os.getpid()}-"), "unexpected null_blk fixture")
    require(all(int((config / k).read_text()) == v for k, v in
                dict(memory_backed=1, zoned=1, blocksize=BLOCK, zone_size=8, zone_capacity=6,
                     zone_nr_conv=4, size=8 * (ZONES + 8), power=1).items()), "wrong null_blk geometry")
    name = "nullb" + (config / "index").read_text().strip()
    require(device.parent == Path("/dev") and device.name in (config.name, name)
            and not device.is_symlink() and device.is_block_device(), "unexpected scratch node")
    number = device.stat().st_rdev
    sysfs = Path("/sys/dev/block") / f"{os.major(number)}:{os.minor(number)}"
    require(sysfs.resolve(strict=True) in (Path("/sys/devices/virtual/block") / name,
                                          Path("/sys/devices/virtual/block") / config.name),
            "unexpected null_blk device identity")
    return device


def capture(cli, fs, scratch, layout, stack, mode, round_text, *, stripe_reads=False):
    """Entry from the guarded Linux integration runner. No member paths accepted."""
    candidate.guard()
    binary = cli.parent
    require(cli == binary / "shora" and fs == binary / "shorafs" and round_text in ("1", "2", "3"),
            "unexpected binaries or round")
    flags = options(layout, stack, mode)
    rep = int(round_text)
    builds = {p.name: candidate.digest(p) for p in (cli, fs, Path(shutil.which("fio")))}
    with ExitStack() as owned, dispatch.workspace() as root:
        paths = [_scratch(*owned.enter_context(scratch(BLOCK, ZONES + 4, max_open=16,
                                                      max_active=16, conventional=4))) for _ in range(4)]
        require(len({path.stat().st_rdev for path in paths}) == 4, "duplicate null_blk device")
        for path in paths:
            run(cli, "linux-member-create", "--confirm-empty", path)
        run(cli, "native-array-create", layout, "linux-sequence", str(ZONES), "--format", "9",
            "--stripe-unit-kib", "64", *paths)
        run(cli, "native-volume-create", "files", str(ZONES), *paths)
        run(fs, "mkfs", "files", "--linux", "--format", "3", *paths)
        if stripe_reads:
            from stripe_windows import StripeWindows
            windows = StripeWindows(cli, root / sequence.SOCKET, sequence.NAMES)
        else:
            windows = MemberWindows(cli, root / sequence.SOCKET)
        data = sequence.measure(binary, root, layout, stack, rep, paths, flags, windows)
        if stripe_reads:
            counters = windows.record(data.pop("stats"))
            samples = dict(counters["evidence"], reads=counters["reads"])
        else:
            samples = windows.record(data.pop("stats"), sequence.NAMES)
        require(not any(os.path.lexists(root / k) for k in dispatch.CACHE), "scratch survived cleanup")
        cold_order = list(reversed(range(len(paths))))
        cold = [paths[i] for i in cold_order]
        require("format=3" in run(fs, "check", "files", "--linux", *cold), "cold format check failed")
        info = json.loads(run(cli, "native-inspect", *cold), object_pairs_hook=archive.unique)
        require(info["layout"].lower() == layout and info["format_version"] == 9
                and info["volumes"] == [volume(layout)] and info["redundancy_restored"]
                and not info["metadata_pending"], "unhealthy Linux array")
        with guest.mounted(fs, cold, root / "mnt", ["--linux", "--read-only"], None) as path:
            after = guest.digest(path)
        require(data["before"] == after, "Linux remount mismatch")
        record = dict(layout=layout, stack=stack, mode=mode, rep=rep, profile=PROFILE,
                      options=flags, volume=volume(layout),
                      builds=builds, kernel=os.uname().release, fio_version=run("fio", "--version").strip(),
                      cold_order=cold_order, after=after, **data, **samples)
    print("S6R" if stripe_reads else "S6L", json.dumps(record, separators=(",", ":"), allow_nan=False), flush=True)
