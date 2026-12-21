#!/usr/bin/env python3
"""CMR characterization harness for host-managed SMR disks (experiments C1-C6).

    cmr-bench.py run --hdd /dev/disk/by-id/A --hdd /dev/disk/by-id/B [--optane ...]   # dry run
    cmr-bench.py run ... --execute --i-understand-this-destroys-data                   # destructive
    cmr-bench.py report /var/tmp/taushora-cmr-...                                       # decision rules
    cmr-bench.py fake-fixture --hdd ... > fake.json   # fake devices for --fake-sysfs dry runs

The default mode is a dry run: it performs read-only inspection (sysfs, lsblk, wipefs,
blkzone report, sdparm --get), prints the guard verdict and every command it would run,
and writes nothing. See benchmarks/cmr/README.md for the safety model and the experiments.
Standard library only; the external tools are fio, sdparm and util-linux. Log commits
(C2, the C4 log, C5 and the C6 log) use the built-in `commit-driver` subcommand because
fio cannot time a write and its fsync as one commit.
"""

from __future__ import annotations

import argparse
from array import array
import bisect
import concurrent.futures
import contextlib
import dataclasses
from dataclasses import dataclass, field
import datetime
import fcntl
import json
import math
import mmap
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import stat
import struct
import subprocess
import sys
import time

KiB = 1024
MiB = 1024 * KiB
GiB = 1024 * MiB
TiB = 1024 * GiB
SECTOR = 512
BY_ID = "/dev/disk/by-id"
EXPERIMENTS = ("C1", "C2", "C3", "C4", "C5", "C6")
ZONE_CONVENTIONAL = 1
ZONE_SEQ_REQUIRED = 2
ZONE_COND_EMPTY = 1
ZONE_COND_BAD = {0xD: "read-only", 0xF: "offline"}
PERCENTILES = (50.0, 90.0, 99.0, 99.9, 99.99)
DEFAULT_LOCK = "/run/lock/taushora-cmr-bench.lock"
TOOLS = ("fio", "sdparm", "blkzone", "wipefs", "lsblk")
BLKRESETZONE = 0x40101283  # _IOW(0x12, 131, struct blk_zone_range)
SCRIPT = os.path.abspath(__file__)


class HarnessError(Exception):
    """A refusal or failure that ends the run with a non-zero exit status."""


# ---------------------------------------------------------------------------
# Sizes


def parse_size(text):
    m = re.fullmatch(r"\s*(\d+)\s*([kmgt]?)(?:i?b)?\s*", str(text), re.I)
    if not m:
        raise ValueError(f"invalid size {text!r} (use e.g. 4k, 1M, 16G)")
    return int(m.group(1)) * {"": 1, "k": KiB, "m": MiB, "g": GiB, "t": TiB}[m.group(2).lower()]


def size_label(n):
    for unit, suffix in ((TiB, "t"), (GiB, "g"), (MiB, "m"), (KiB, "k")):
        if n >= unit and n % unit == 0:
            return f"{n // unit}{suffix}"
    return str(n)


def human(n):
    for unit, suffix in ((TiB, "TiB"), (GiB, "GiB"), (MiB, "MiB"), (KiB, "KiB")):
        if n >= unit:
            value = n / unit
            return f"{value:.0f} {suffix}" if n % unit == 0 else f"{value:.2f} {suffix}"
    return f"{n} B"


def csv_list(text, convert=str):
    items = [s.strip() for s in str(text).split(",") if s.strip()]
    if not items:
        raise ValueError("empty list")
    return [convert(s) for s in items]


def parse_span(text):
    return "all" if text.strip().lower() == "all" else parse_size(text)


def parse_mix(text):
    m = re.fullmatch(r"\s*(\d+)\s*/\s*(\d+)\s*", text)
    if not m or int(m.group(1)) <= 0 or int(m.group(2)) <= 0 or int(m.group(1)) + int(m.group(2)) != 100:
        raise ValueError(f"invalid mix {text!r} (use SMR/LOG percentages such as 70/30)")
    return int(m.group(1)), int(m.group(2))


def parse_wce(text):
    value = {"on": 1, "off": 0, "1": 1, "0": 0}.get(text.strip().lower())
    if value is None:
        raise ValueError(f"invalid write-cache state {text!r} (use on, off)")
    return value


def kernel_cache_name(wce):
    return "write back" if wce else "write through"


# ---------------------------------------------------------------------------
# Zone reports


@dataclass(frozen=True)
class Zone:
    start: int  # bytes from LBA 0
    length: int
    capacity: int
    wptr: int  # bytes relative to the zone start, as blkzone prints it
    cond: int
    type: int


ZONE_LINE = re.compile(
    r"start:\s*0x([0-9a-fA-F]+),\s*len\s*0x([0-9a-fA-F]+),"
    r"(?:\s*cap\s*0x([0-9a-fA-F]+),)?\s*wptr\s*0x([0-9a-fA-F]+)"
    r".*?zcond:\s*(\d+)\([^)]*\)\s*\[type:\s*(\d+)\([^)]*\)\]"
)


def parse_blkzone_report(text):
    """Parse `blkzone report` output (512-byte sector units) into byte-based zones."""
    zones = []
    for line in text.splitlines():
        if not line.strip():
            continue
        m = ZONE_LINE.search(line)
        if not m:
            raise HarnessError(f"unparseable blkzone report line: {line.strip()!r}")
        start, length = int(m.group(1), 16), int(m.group(2), 16)
        cap = int(m.group(3), 16) if m.group(3) else length
        zones.append(Zone(start * SECTOR, length * SECTOR, cap * SECTOR,
                          int(m.group(4), 16) * SECTOR, int(m.group(5)), int(m.group(6))))
    zones.sort(key=lambda z: z.start)
    return zones


def conventional_prefix(zones):
    """Bytes of contiguous conventional zones starting at LBA 0."""
    end = 0
    for z in zones:
        if z.start != end or z.type != ZONE_CONVENTIONAL:
            break
        end = z.start + z.length
    return end


def check_zone_range(zones, start, end, kind):
    """Return problems if [start, end) is not entirely covered by zones of `kind`."""
    if start >= end:
        return [f"empty range {start}..{end}"]
    starts = [z.start for z in zones]
    i = bisect.bisect_right(starts, start) - 1
    if i < 0:
        return [f"range {human(start)}+ precedes the zone report"]
    problems, pos = [], start
    want = ZONE_CONVENTIONAL if kind == "conventional" else ZONE_SEQ_REQUIRED
    if kind == "sequential" and zones[i].start != start:
        problems.append(f"sequential range start {start} is not zone aligned")
    while pos < end:
        if i >= len(zones) or zones[i].start > pos:
            problems.append(f"zone report has a gap at byte {pos}")
            break
        z = zones[i]
        if z.type != want:
            name = "conventional" if want == ZONE_CONVENTIONAL else "sequential-write-required"
            problems.append(f"zone at byte {z.start} has type {z.type}, not {name}")
            break
        if z.cond in ZONE_COND_BAD:
            problems.append(f"zone at byte {z.start} is {ZONE_COND_BAD[z.cond]}")
            break
        if kind == "sequential" and z.capacity != z.length:
            problems.append(f"zone at byte {z.start} has capacity {z.capacity} != length {z.length}")
            break
        pos = z.start + z.length
        i += 1
    if not problems and kind == "sequential" and pos != end:
        problems.append(f"sequential range end {end} is not zone aligned")
    return problems


# ---------------------------------------------------------------------------
# System access (real and fake)


class _Proc:
    """A child process whose output goes to a log file."""

    def __init__(self, argv, log_path):
        self.log = open(log_path, "ab")
        self.log.write(f"$ {shlex.join(argv)}\n".encode())
        self.log.flush()
        try:
            self.proc = subprocess.Popen(argv, stdout=self.log, stderr=subprocess.STDOUT)
        except OSError:
            self.log.close()
            raise

    def wait(self):
        try:
            return self.proc.wait()
        finally:
            self.log.close()

    def kill(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        self.log.close()


class System:
    """All interaction with the host. Read-only queries and destructive actions are separate."""

    fake = False

    def realpath(self, path):
        return os.path.realpath(path)

    def is_symlink(self, path):
        return os.path.islink(path)

    def is_block_device(self, path):
        try:
            return stat.S_ISBLK(os.stat(path).st_mode)
        except OSError:
            return False

    def exists(self, path):
        return os.path.exists(path)

    def read_text(self, path):
        try:
            return Path(path).read_text()
        except OSError:
            return None

    def listdir(self, path):
        try:
            return sorted(os.listdir(path))
        except OSError:
            return None

    def query(self, argv, timeout=300):
        """Run a read-only command and capture its output."""
        try:
            return subprocess.run(argv, capture_output=True, text=True, timeout=timeout, check=False)
        except (OSError, subprocess.TimeoutExpired) as e:
            return subprocess.CompletedProcess(argv, 127, "", str(e))

    def probe_exclusive(self, path):
        """Open the device O_EXCL to see whether the kernel has claimed it (mount, md, dm)."""
        try:
            fd = os.open(path, os.O_RDONLY | os.O_EXCL | os.O_CLOEXEC)
        except OSError as e:
            return e.strerror
        os.close(fd)
        return None

    def write_sysfs(self, path, text):
        with open(path, "w") as f:
            f.write(text)

    def lock_device(self, node):
        """Hold the disk O_EXCL (no mount or md/dm claim can start) plus a BSD lock (udev
        skips probing). The descriptor is writable so zone resets can use it directly."""
        try:
            fd = os.open(node, os.O_WRONLY | os.O_EXCL | os.O_CLOEXEC)
        except OSError as e:
            raise HarnessError(f"cannot hold {node} exclusively: {e.strerror}") from None
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            os.close(fd)
            raise HarnessError(f"{node} is locked by another process") from None
        return fd

    def unlock_device(self, fd):
        if fd is not None:
            os.close(fd)

    def reset_zones(self, fd, sector, nr_sectors):
        fcntl.ioctl(fd, BLKRESETZONE, struct.pack("=QQ", sector, nr_sectors))

    def spawn(self, argv, log_path):
        return _Proc(argv, log_path)

    def execute(self, argv, log_path):
        """Run a destructive command; stdout and stderr are appended to log_path."""
        return self.spawn(argv, log_path).wait()


def hc620_fixture(hdd_paths, optane_path=None):
    """Fake HC620 geometry: 4Kn, 256 MiB zones, zones 0-523 conventional, 52,156 zones."""
    devices = {}
    for i, path in enumerate(hdd_paths):
        devices[path] = {
            "kind": "hdd", "name": "sd" + chr(ord("b") + i), "dev": f"8:{16 * (i + 1)}",
            "model": "FAKE-HC620", "serial": f"FAKE{i:04d}", "wwn": f"0x5000fa4e0000{i:04x}",
            "zoned": "host-managed", "rotational": 1, "logical_block_size": 4096,
            "zone_bytes": 256 * MiB, "nr_zones": 52156, "conventional_zones": 524,
            "max_open_zones": 128, "fua": 1, "scheduler": "[mq-deadline] none",
            "wce": 1, "wce_changeable": True,
            "partitions": [], "holders": [], "mounts": [], "swap": False, "signatures": [],
        }
    if optane_path:
        devices[optane_path] = {
            "kind": "ssd", "name": "nvme0n1", "dev": "259:0", "model": "FAKE-P4801X",
            "serial": "FAKEOPTANE", "wwn": "eui.fa4e000000000000", "zoned": "none",
            "rotational": 0, "logical_block_size": 4096, "size_bytes": 375083606016,
            "fua": 0, "scheduler": "[none]", "wce": None,
            "partitions": [], "holders": [], "mounts": [], "swap": False, "signatures": [],
        }
    return {"fake": True, "devices": devices}


class _FakeProc:
    def __init__(self, rc):
        self.rc = rc

    def wait(self):
        return self.rc

    def kill(self):
        pass


class FakeSystem(System):
    """Fake host built from a fixture (see hc620_fixture). Never touches a real device.

    Fixture knobs beyond the geometry: partitions, holders, mounts, swap, signatures,
    conventional_gaps, wce (None = unreadable), wce_changeable, wce_sticky (sdparm --set
    has no effect), kernel_wce (kernel's queue/write_cache), stale_write_cache (rescan
    does not update it), locked (lock_device fails), links (extra by-id symlinks)."""

    fake = True

    def __init__(self, fixture):
        self.fixture = fixture
        self.devices = fixture["devices"]
        self.by_name = {d["name"]: (p, d) for p, d in self.devices.items()}
        self.parts = {}
        for path, d in self.devices.items():
            for n, part in enumerate(d.get("partitions", []), 1):
                self.parts[part] = (d, n)
        for d in self.devices.values():
            d.setdefault("kernel_wce", d.get("wce"))
        self.links = dict(fixture.get("links", {}))
        self.executed = []
        self.queried = []
        self.fio_hook = None
        self.driver_hook = None
        self.fail_on = None

    def _size(self, d):
        return d.get("size_bytes") or d["nr_zones"] * d["zone_bytes"]

    def _dev(self, path):
        return self.by_name.get(os.path.basename(self.realpath(path)), (None, None))[1]

    def realpath(self, path):
        if path in self.links:
            return self.links[path]
        if path in self.devices:
            return "/dev/" + self.devices[path]["name"]
        return path

    def is_symlink(self, path):
        return path in self.devices or path in self.links

    def is_block_device(self, path):
        name = os.path.basename(path)
        return path.startswith("/dev/") and (name in self.by_name or name in self.parts)

    def exists(self, path):
        m = re.fullmatch(r"/sys/class/block/([^/]+)", path)
        return bool(m and (m.group(1) in self.by_name or m.group(1) in self.parts))

    def _mounts(self):
        for d in self.devices.values():
            for m in d.get("mounts", []):
                yield d, m

    def read_text(self, path):
        if path == "/proc/self/mountinfo":
            lines = [f"{30 + i} 1 {m.get('dev', d['dev'])} / {m['target']} rw - {m.get('fstype', 'ext4')} "
                     f"{m.get('source', '/dev/' + d['name'])} rw" for i, (d, m) in enumerate(self._mounts())]
            return "".join(line + "\n" for line in lines)
        if path == "/proc/swaps":
            text = "Filename\tType\tSize\tUsed\tPriority\n"
            for d in self.devices.values():
                if d.get("swap"):
                    text += f"/dev/{d['name']}\tpartition\t1024\t0\t-2\n"
            return text
        m = re.fullmatch(r"/sys/(?:class/)?block/([^/]+)/(.+)", path)
        if not m:
            return None
        name, attr = m.groups()
        if name in self.parts:
            d, n = self.parts[name]
            major, minor = d["dev"].split(":")
            return {"partition": f"{n}\n", "dev": f"{major}:{int(minor) + n}\n"}.get(attr)
        if name not in self.by_name:
            return None
        d = self.by_name[name][1]
        values = {
            "dev": d["dev"], "size": str(self._size(d) // SECTOR),
            "queue/zoned": d["zoned"], "queue/rotational": str(d["rotational"]),
            "queue/logical_block_size": str(d["logical_block_size"]),
            "queue/fua": str(d.get("fua", 0)), "queue/scheduler": d.get("scheduler", "none"),
            "queue/write_cache": kernel_cache_name(d.get("kernel_wce", d.get("wce"))),
        }
        if d["zoned"] != "none":
            values.update({"queue/chunk_sectors": str(d["zone_bytes"] // SECTOR),
                           "queue/nr_zones": str(d["nr_zones"]),
                           "queue/max_open_zones": str(d.get("max_open_zones", 0))})
        value = values.get(attr)
        return None if value is None else value + "\n"

    def listdir(self, path):
        m = re.fullmatch(r"/sys/class/block/([^/]+)(/holders)?", path)
        if not m or m.group(1) not in self.by_name:
            return [] if m and m.group(1) in self.parts else None
        d = self.by_name[m.group(1)][1]
        if m.group(2):
            return list(d.get("holders", []))
        return sorted(["dev", "holders", "queue", "size", *d.get("partitions", [])])

    def _lsblk(self, node):
        d = self.by_name[os.path.basename(node)][1]
        mount = next((m["target"] for dd, m in self._mounts()
                      if dd is d and m.get("source", "/dev/" + d["name"]) == node), None)
        entry = {"name": node, "type": "disk", "size": self._size(d), "model": d["model"],
                 "serial": d["serial"], "wwn": d["wwn"], "mountpoint": mount,
                 "fstype": d.get("fstype"), "pttype": "gpt" if d.get("partitions") else None}
        children = [{"name": "/dev/" + p, "type": "part"} for p in d.get("partitions", [])]
        children += [{"name": "/dev/" + h, "type": "lvm"} for h in d.get("holders", [])]
        if children:
            entry["children"] = children
        return json.dumps({"blockdevices": [entry]})

    def _zone_report(self, d, offset=0, length=None):
        zb = d["zone_bytes"]
        gaps = set(d.get("conventional_gaps", []))
        state = d.setdefault("_zone_state", {})
        first = offset // zb
        last = d["nr_zones"] if length is None else min(d["nr_zones"], (offset + length + zb - 1) // zb)
        lines = []
        for i in range(first, last):
            conv = i < d["conventional_zones"] and i not in gaps
            start, size = i * zb // SECTOR, zb // SECTOR
            cond = "0(nw)" if conv else state.get(i, "1(em)")
            wptr = 0 if cond == "1(em)" else size
            kind = "1(CONVENTIONAL)" if conv else "2(SEQ_WRITE_REQUIRED)"
            lines.append(f"  start: 0x{start:09x}, len 0x{size:06x}, cap 0x{size:06x}, wptr 0x{wptr:06x}"
                         f" reset:0 non-seq:0, zcond:{cond:>6} [type: {kind}]")
        return "\n".join(lines) + "\n"

    def query(self, argv, timeout=300):
        self.queried.append(list(argv))
        tool = os.path.basename(argv[0])
        ok = lambda out: subprocess.CompletedProcess(argv, 0, out, "")
        if tool == "uname":
            return ok("Linux fakehost 6.8.0-fake #1 SMP x86_64 GNU/Linux\n")
        if "--version" in argv:
            return ok({"fio": "fio-3.36\n", "sdparm": "version: 1.12 20210421 [svn: r348]\n"}.get(
                tool, f"{tool} from util-linux 2.39.3\n"))
        d = self._dev(argv[-1])
        if d is None:
            return subprocess.CompletedProcess(argv, 1, "", f"{argv[-1]}: No such device")
        if tool == "lsblk":
            return ok(self._lsblk(self.realpath(argv[-1])))
        if tool == "wipefs":
            sigs = [{"device": d["name"], "offset": "0x438", "type": t, "uuid": None, "label": None}
                    for t in d.get("signatures", [])]
            return ok(json.dumps({"signatures": sigs}) if sigs else "")
        if tool == "blkzone" and argv[1] == "report":
            if d["zoned"] == "none":
                return subprocess.CompletedProcess(argv, 1, "", "not a zoned block device")
            opts = dict(zip(argv[2:-1:2], argv[3:-1:2]))
            offset = int(opts.get("--offset", 0)) * SECTOR
            length = int(opts["--length"]) * SECTOR if "--length" in opts else None
            return ok(self._zone_report(d, offset, length))
        if tool == "sdparm" and argv[1] == "--get=WCE":
            if d.get("wce") is None:
                return subprocess.CompletedProcess(argv, 1, "", "unable to access mode page")
            cha = "y" if d.get("wce_changeable") else "n"
            return ok(f"    {self.realpath(argv[-1])}: FAKE      HC620   0000\nWCE           {d['wce']}  "
                      f"[cha: {cha}, def:  1, sav:  1]\n")
        return subprocess.CompletedProcess(argv, 1, "", f"fake: unsupported query {argv}")

    def probe_exclusive(self, path):
        d = self._dev(path) or {}
        return "Device or resource busy" if d.get("mounts") or d.get("holders") else None

    def write_sysfs(self, path, text):
        self.executed.append(["write", path, text])
        m = re.fullmatch(r"/sys/block/([^/]+)/device/rescan", path)
        d = self.by_name.get(m.group(1), (None, None))[1] if m else None
        if d is None:
            raise OSError(2, "No such file or directory", path)
        if not d.get("stale_write_cache"):
            d["kernel_wce"] = d.get("wce")

    def lock_device(self, node):
        d = self._dev(node) or {}
        if d.get("locked"):
            raise HarnessError(f"{node} is locked by another process")
        return node

    def unlock_device(self, fd):
        pass

    def reset_zones(self, fd, sector, nr_sectors):
        self.executed.append(["ioctl", "BLKRESETZONE", fd, sector, nr_sectors])
        d = self._dev(fd)
        first = sector * SECTOR // d["zone_bytes"]
        for i in range(first, first + nr_sectors * SECTOR // d["zone_bytes"]):
            d.setdefault("_zone_state", {}).pop(i, None)

    def _run(self, argv, log_path):
        self.executed.append(list(argv))
        with open(log_path, "a") as log:
            log.write(f"$ {shlex.join(argv)}\n")
        if self.fail_on and self.fail_on in shlex.join(argv):
            return 1
        if os.path.basename(argv[0]) == "fio":
            return self.fio_hook(argv) if self.fio_hook else 0
        if "commit-driver" in argv:
            return self.driver_hook(argv) if self.driver_hook else 0
        d = self._dev(argv[-1])
        if d is None:
            return 1
        m = re.fullmatch(r"--set=WCE=(\d)", argv[1]) if os.path.basename(argv[0]) == "sdparm" else None
        if m:
            if not d.get("wce_sticky"):
                d["wce"] = int(m.group(1))
            return 0
        return 1

    def spawn(self, argv, log_path):
        return _FakeProc(self._run(argv, log_path))


# ---------------------------------------------------------------------------
# Device inspection (the guard)


@dataclass
class Device:
    role: str
    kind: str  # "hdd" or "ssd"
    path: str
    node: str = ""
    name: str = ""
    dev_t: str = ""
    size: int = 0
    logical_block: int = 0
    zoned: str = ""
    zone_bytes: int = 0
    zones: list = field(default_factory=list, repr=False)
    conventional_bytes: int = 0
    identity: dict = field(default_factory=dict)
    wce: int | None = None
    wce_changeable: bool | None = None
    queue: dict = field(default_factory=dict)
    partitions: list = field(default_factory=list)


def unescape_mount(text):
    return re.sub(r"\\([0-7]{3})", lambda m: chr(int(m.group(1), 8)), text)


def mount_users(system, nodes, dev_ts):
    """Mountinfo and swap entries that refer to any of the given nodes or dev_t numbers."""
    hits = []
    for line in (system.read_text("/proc/self/mountinfo") or "").splitlines():
        fields = line.split()
        if " - " not in line or len(fields) < 5:
            continue
        sep = fields.index("-")
        source = unescape_mount(fields[sep + 2]) if len(fields) > sep + 2 else ""
        real = system.realpath(source) if source.startswith("/dev/") else source
        if fields[2] in dev_ts or real in nodes:
            hits.append(f"mounted at {unescape_mount(fields[4])}")
    for line in (system.read_text("/proc/swaps") or "").splitlines()[1:]:
        fields = line.split()
        if fields and system.realpath(unescape_mount(fields[0])) in nodes:
            hits.append(f"swap on {unescape_mount(fields[0])}")
    return hits


def parse_sdparm_wce(text):
    m = re.search(r"^\s*WCE\s+(\d+)(?:\s+\[cha:\s*([yn]))?", text, re.M)
    if not m:
        return None, None
    return int(m.group(1)), None if m.group(2) is None else m.group(2) == "y"


def inspect_device(system, role, kind, path, wce_states):
    """Inspect one device read-only. Returns (Device, problems)."""
    dev = Device(role=role, kind=kind, path=path)
    problems = []
    fail = lambda msg: problems.append(f"{role} ({path}): {msg}")
    if os.path.dirname(path) != BY_ID or "/.." in path or path.endswith("/"):
        fail(f"not an explicit {BY_ID}/NAME path")
        return dev, problems
    if re.search(r"-part\d+$", path):
        fail("by-id name refers to a partition")
        return dev, problems
    if not system.is_symlink(path):
        fail("does not exist as a by-id symlink")
        return dev, problems
    dev.node = system.realpath(path)
    dev.name = os.path.basename(dev.node)
    if not re.fullmatch(r"/dev/[A-Za-z0-9_.-]+", dev.node) or not system.is_block_device(dev.node):
        fail(f"resolves to {dev.node}, which is not a block device")
        return dev, problems
    sysdir = f"/sys/class/block/{dev.name}"
    if not system.exists(sysdir):
        fail(f"{sysdir} is missing")
        return dev, problems
    if system.read_text(f"{sysdir}/partition") is not None:
        fail(f"{dev.node} is a partition, not a whole disk")
        return dev, problems
    dev.dev_t = (system.read_text(f"{sysdir}/dev") or "").strip()
    dev.size = int((system.read_text(f"{sysdir}/size") or "0").strip() or 0) * SECTOR
    if dev.size <= 0:
        fail("cannot read the device size")
    q = lambda attr: (system.read_text(f"{sysdir}/queue/{attr}") or "").strip()
    dev.zoned = q("zoned")
    dev.logical_block = int(q("logical_block_size") or 0)
    dev.queue = {k: q(k) for k in ("zoned", "rotational", "logical_block_size", "fua",
                                    "scheduler", "write_cache", "chunk_sectors", "nr_zones",
                                    "max_open_zones")}
    if dev.logical_block <= 0 or 4096 % dev.logical_block:
        fail(f"logical block size {dev.logical_block} does not divide 4096")

    # Partitions, holders, mounts and swap.
    entries = system.listdir(sysdir) or []
    dev.partitions = [e for e in entries if e.startswith(dev.name)
                      and system.read_text(f"/sys/class/block/{e}/partition") is not None]
    if dev.partitions:
        fail(f"has partitions: {', '.join(dev.partitions)}")
    holders = system.listdir(f"{sysdir}/holders")
    if holders is None:
        fail("cannot list holders")
    elif holders:
        fail(f"has holders: {', '.join(holders)}")
    nodes = {dev.node} | {f"/dev/{p}" for p in dev.partitions}
    dev_ts = {dev.dev_t} | {(system.read_text(f"/sys/class/block/{p}/dev") or "").strip()
                            for p in dev.partitions}
    for hit in mount_users(system, nodes, dev_ts - {""}):
        fail(hit)

    # lsblk view: type, identity, children, filesystem and partition-table signatures.
    r = system.query(["lsblk", "--json", "--bytes", "--paths", "--output",
                      "NAME,TYPE,SIZE,MODEL,SERIAL,WWN,MOUNTPOINT,FSTYPE,PTTYPE", dev.node])
    try:
        entry = json.loads(r.stdout)["blockdevices"][0] if r.returncode == 0 else None
    except (ValueError, KeyError, IndexError):
        entry = None
    if entry is None:
        fail(f"lsblk failed: {r.stderr.strip()}")
    else:
        dev.identity = {k: entry.get(k) for k in ("model", "serial", "wwn")}
        if entry.get("type") != "disk":
            fail(f"lsblk type is {entry.get('type')!r}, not 'disk'")
        if entry.get("children"):
            fail("lsblk shows children: " + ", ".join(c.get("name", "?") for c in entry["children"]))
        if entry.get("mountpoint") or entry.get("mountpoints") and any(entry["mountpoints"]):
            fail("lsblk shows a mountpoint")
        for key in ("fstype", "pttype"):
            if entry.get(key):
                fail(f"lsblk reports {key} {entry[key]}")

    r = system.query(["wipefs", "--json", dev.node])
    if r.returncode != 0:
        fail(f"wipefs failed: {r.stderr.strip()}")
    elif r.stdout.strip():
        try:
            sigs = json.loads(r.stdout).get("signatures", [])
        except ValueError:
            sigs = ["unparseable wipefs output"]
        if sigs:
            fail("wipefs finds signatures: " + ", ".join(
                s.get("type", "?") if isinstance(s, dict) else str(s) for s in sigs))

    busy = system.probe_exclusive(dev.node)
    if busy:
        fail(f"exclusive open failed: {busy}")

    if kind == "hdd":
        if dev.zoned != "host-managed":
            fail(f"queue/zoned is {dev.zoned!r}, not 'host-managed'")
        else:
            r = system.query(["blkzone", "report", dev.node])
            if r.returncode != 0:
                fail(f"blkzone report failed: {r.stderr.strip()}")
            else:
                try:
                    dev.zones = parse_blkzone_report(r.stdout)
                except HarnessError as e:
                    fail(str(e))
                if dev.zones:
                    lengths = {z.length for z in dev.zones}
                    dev.zone_bytes = dev.zones[0].length
                    if len(lengths) != 1:
                        fail(f"zone sizes are not uniform: {sorted(lengths)}")
                    if int(dev.queue.get("chunk_sectors") or 0) * SECTOR != dev.zone_bytes:
                        fail("zone report size does not match queue/chunk_sectors")
                    last = dev.zones[-1]
                    if dev.zones[0].start != 0 or last.start + last.length != dev.size:
                        fail("zone report does not cover the whole device")
                    dev.conventional_bytes = conventional_prefix(dev.zones)
                    if dev.conventional_bytes == 0:
                        fail("no conventional zones at LBA 0")
                elif not problems:
                    fail("blkzone report returned no zones")
        r = system.query(["sdparm", "--get=WCE", dev.node])
        dev.wce, dev.wce_changeable = parse_sdparm_wce(r.stdout) if r.returncode == 0 else (None, None)
        if dev.wce not in (0, 1):
            fail("cannot read the WCE mode bit with sdparm")
        else:
            if any(s != dev.wce for s in wce_states) and dev.wce_changeable is False:
                fail("WCE is not changeable but the plan toggles it")
            if dev.queue["write_cache"] != kernel_cache_name(dev.wce):
                fail(f"kernel queue/write_cache is {dev.queue['write_cache']!r} but WCE={dev.wce}; "
                     f"rescan the disk (echo 1 > /sys/block/{dev.name}/device/rescan) first")
    else:
        if dev.zoned != "none":
            fail(f"queue/zoned is {dev.zoned!r}, expected 'none' for the comparison SSD")
        dev.wce = None
    return dev, problems


def inspect_all(system, args):
    roles = [(f"hdd{i}", "hdd", p) for i, p in enumerate(args.hdd)]
    if args.optane:
        roles.append(("optane", "ssd", args.optane))
    devices, problems = {}, []
    for role, kind, path in roles:
        dev, errs = inspect_device(system, role, kind, path, args.wce)
        devices[role] = dev
        problems += errs
    seen = {}
    for dev in devices.values():
        keys = [dev.node, dev.dev_t]
        keys += [f"{k} {dev.identity[k]}" for k in ("serial", "wwn") if dev.identity.get(k)]
        for key in filter(None, keys):
            if key in seen and seen[key] != dev.role:
                problems.append(f"{dev.role} and {seen[key]} are the same device ({key.split()[0]} "
                                "matches; dual-ported disk or two paths)")
            seen.setdefault(key, dev.role)
    return devices, problems


# ---------------------------------------------------------------------------
# Plan


@dataclass
class FioJob:
    name: str
    role: str
    rw: str
    bs: int
    iodepth: int
    offset: int
    size: int
    zone: str  # "conventional", "sequential" or "any" (SSD)
    extra: tuple = ()


@dataclass
class LogSpec:
    """A commit-driver run: sequential commits of bs bytes, lockstep across roles."""

    roles: list
    bs: int
    mode: str  # "fsync" or "fua"
    offset: int
    size: int
    zone: str
    rate_ref: str = ""  # run id whose standalone commit rate sets the target
    rate_pct: int = 0


@dataclass
class Step:
    kind: str  # "wce", "zone-reset" or "run"
    role: str = ""
    value: int | None = None
    start: int = 0
    end: int = 0
    run_id: str = ""
    experiment: str = ""
    params: dict = field(default_factory=dict)
    jobs: list = field(default_factory=list)  # one fio process
    log: LogSpec | None = None  # one commit-driver process, concurrent with fio

    def regions(self):
        """(role, start, end, zone) for every byte range this step touches."""
        out = [(j.role, j.offset, j.offset + j.size, j.zone) for j in self.jobs]
        if self.log:
            out += [(r, self.log.offset, self.log.offset + self.log.size, self.log.zone)
                    for r in self.log.roles]
        return out


@dataclass
class Range:
    role: str
    start: int
    end: int
    kind: str  # "conventional", "sequential" or "any"
    purpose: str


@dataclass
class Plan:
    steps: list
    ranges: list
    wce_roles: list
    notes: list


class PlanError(Exception):
    pass


def resolve_spans(spans, limit, align, what):
    out = []
    for s in spans:
        n = limit if s == "all" else s
        if n <= 0 or n > limit:
            raise PlanError(f"{what} span {human(n)} exceeds the available {human(limit)}")
        if n % align:
            raise PlanError(f"{what} span {human(n)} is not a multiple of {human(align)}")
        if n not in out:
            out.append(n)
    return out


def selected_experiments(args, n_hdd, have_optane):
    if args.experiments:
        chosen = list(args.experiments)
        if "C5" in chosen and n_hdd < 2:
            raise PlanError("C5 needs at least two --hdd devices")
        if "C6" in chosen and not have_optane:
            raise PlanError("C6 needs --optane")
        return chosen
    return [e for e in EXPERIMENTS
            if (e != "C5" or n_hdd >= 2) and (e != "C6" or have_optane)]


def build_plan(args, devices):
    hdd0 = devices["hdd0"]
    zb = hdd0.zone_bytes
    n_hdd = len(args.hdd)
    experiments = selected_experiments(args, n_hdd, "optane" in devices)
    if args.protected_mix and not {"C4", "C5"}.issubset(experiments):
        raise PlanError("--protected-mix requires both C4 and C5")
    steps, ranges, notes = [], [], []
    spans = resolve_spans(args.spans, hdd0.conventional_bytes, zb, "HDD")
    log_size = args.log_size
    if log_size > hdd0.conventional_bytes or log_size % zb:
        raise PlanError(f"--log-size {human(log_size)} must be a zone multiple within the "
                        f"{human(hdd0.conventional_bytes)} conventional prefix")
    commit = args.commit_kib * KiB
    mode = args.commit_mode
    ways = [w for w in args.c5_ways if w <= n_hdd]
    if "C5" in experiments:
        if not ways:
            raise PlanError("no --c5-ways value fits the number of --hdd devices")
        if len(ways) < len(args.c5_ways):
            notes.append(f"C5: skipped {sorted(set(args.c5_ways) - set(ways))}-way mirrors "
                         f"(only {n_hdd} HDDs)")
        for i in range(1, max(ways)):
            if devices[f"hdd{i}"].conventional_bytes < log_size:
                raise PlanError(f"hdd{i} conventional prefix is smaller than --log-size")
    conv_zones = sum(z.length for z in hdd0.zones if z.type == ZONE_CONVENTIONAL)
    if conv_zones != hdd0.conventional_bytes:
        notes.append(f"hdd0 has {human(conv_zones)} of conventional zones but only the first "
                     f"{human(hdd0.conventional_bytes)} are contiguous from LBA 0; span 'all' "
                     "uses the contiguous prefix")
    wce_roles = ["hdd0"] + ([f"hdd{i}" for i in range(1, max(ways))] if "C5" in experiments else [])
    if n_hdd > len(wce_roles):
        notes.append(f"unused HDDs (inspected but never written): "
                     f"{', '.join(f'hdd{i}' for i in range(len(wce_roles), n_hdd))}")

    smr_start = smr_end = 0
    if "C4" in experiments:
        n = args.c4_smr_zones
        if n <= 0 or n > len(hdd0.zones):
            raise PlanError("--c4-smr-zones is out of range")
        smr_start = hdd0.zones[-n].start
        smr_end = hdd0.zones[-1].start + hdd0.zones[-1].length
        if smr_start < hdd0.conventional_bytes:
            raise PlanError("C4 sequential zones overlap the conventional prefix")

    def conv(role, start, end, purpose):
        ranges.append(Range(role, start, end, "conventional", purpose))

    for s in spans if {"C1", "C3"} & set(experiments) else []:
        conv("hdd0", 0, s, f"C1/C3 span {human(s)}")
    if {"C2", "C4"} & set(experiments):
        conv("hdd0", 0, log_size, "C2/C4 log region")
    if "C4" in experiments:
        ranges.append(Range("hdd0", smr_start, smr_end, "sequential",
                            f"C4 SMR stream, last {args.c4_smr_zones} zones"))
    if "C5" in experiments:
        for i in range(max(ways)):
            conv(f"hdd{i}", 0, log_size, "C5 mirrored log region")

    def run(experiment, run_id, params, jobs=(), log=None):
        steps.append(Step("run", run_id=run_id, experiment=experiment, params=params,
                          jobs=list(jobs), log=log))

    def random_runs(prefix, role, zone, wce, span_list, rw, label, extra=None):
        offset = args.optane_offset if role == "optane" else 0
        for bs in args.c1_bs if rw == "randwrite" else [4 * KiB]:
            for qd in args.qd:
                for fua in (args.fua if rw == "randwrite" else [0]):
                    for span in span_list:
                        rid = (f"{prefix}-bs{size_label(bs)}-qd{qd}-"
                               + (f"fua{fua}-" if rw == "randwrite" else "")
                               + f"span{size_label(span)}")
                        params = {"wce": wce, "role": role, "bs": bs, "qd": qd, "span": span,
                                  "fua": fua, **(extra or {})}
                        opts = (("sync", "dsync"),) if fua else ()
                        run(label, rid, params, [FioJob(label.lower(), role, rw, bs, qd, offset, span,
                                                        zone, opts)])

    def log_runs(prefix, role, zone, wce, label, extra=None):
        offset = args.optane_offset if role == "optane" else 0
        for m in args.log_modes:
            for kib in args.log_kib:
                rid = f"{prefix}-{m}-n{size_label(kib * KiB)}"
                params = {"wce": wce, "role": role, "mode": m, "commit": kib * KiB, **(extra or {})}
                run(label, rid, params, log=LogSpec([role], kib * KiB, m, offset, log_size, zone))

    for wce in args.wce:
        w = f"wce{wce}"
        for role in wce_roles:
            steps.append(Step("wce", role=role, value=wce))
        if "C1" in experiments:
            random_runs(f"c1-{w}", "hdd0", "conventional", wce, spans, "randwrite", "C1")
        if "C2" in experiments:
            log_runs(f"c2-{w}", "hdd0", "conventional", wce, "C2")
        if "C3" in experiments:
            random_runs(f"c3-{w}", "hdd0", "conventional", wce, spans, "randread", "C3")
        if "C4" in experiments:
            smr = lambda: FioJob("smr", "hdd0", "write", args.smr_bs, args.smr_qd, smr_start,
                                 smr_end - smr_start, "sequential", (("max_open_zones", "2"),))
            base = {"wce": wce, "role": "hdd0", "mode": mode, "commit": commit}
            ref = f"c2-{w}-{mode}-n{size_label(commit)}"
            if not ("C2" in experiments and mode in args.log_modes and args.commit_kib in args.log_kib):
                ref = f"c4-{w}-logonly-{mode}-n{size_label(commit)}"
                run("C4", ref, base | {"kind": "log-only", "mix": None},
                    log=LogSpec(["hdd0"], commit, mode, 0, log_size, "conventional"))
            steps.append(Step("zone-reset", role="hdd0", start=smr_start, end=smr_end))
            run("C4", f"c4-{w}-baseline", base | {"kind": "smr-only", "mix": None}, [smr()])
            for s, c in args.c4_mixes:
                steps.append(Step("zone-reset", role="hdd0", start=smr_start, end=smr_end))
                run("C4", f"c4-{w}-mix{s}-{c}", base | {"kind": "mix", "mix": [s, c], "rate_ref": ref},
                    [smr()], LogSpec(["hdd0"], commit, mode, 0, log_size, "conventional", ref, c))
        if "C5" in experiments:
            for k in ways:
                roles = [f"hdd{i}" for i in range(k)]
                run("C5", f"c5-{w}-ways{k}-{mode}-n{size_label(commit)}",
                    {"wce": wce, "ways": k, "commit": commit, "mode": mode, "roles": roles},
                    log=LogSpec(roles, commit, mode, 0, log_size, "conventional"))

                if args.protected_mix:
                    ref = steps[-1].run_id
                    for s, c in args.c4_mixes:
                        steps.append(Step("zone-reset", role="hdd0", start=smr_start, end=smr_end))
                        run("C4", f"c4-{w}-ways{k}-mix{s}-{c}",
                            base | {"kind": "mix", "ways": k, "roles": roles,
                                    "mix": [s, c], "rate_ref": ref},
                            [smr()], LogSpec(roles, commit, mode, 0, log_size, "conventional", ref, c))

    if "C6" in experiments:
        opt = devices["optane"]
        origin = args.optane_offset
        limit = args.optane_length if args.optane_length is not None else opt.size - origin
        if origin % max(opt.logical_block, 4096) or limit <= 0 or origin + limit > opt.size:
            raise PlanError("invalid Optane extent")
        ospans = resolve_spans(args.optane_spans, limit, MiB, "Optane")
        if log_size > limit:
            raise PlanError("--log-size exceeds the Optane capacity")
        if any(s % max(opt.logical_block, 4096) for s in ospans):
            raise PlanError("Optane spans must be aligned to the logical block size")
        ranges.append(Range("optane", origin, origin + max(ospans + [log_size]), "any", "C6 Optane region"))
        random_runs("c6-c1", "optane", "any", None, ospans, "randwrite", "C6", {"test": "C1"})
        log_runs("c6-c2", "optane", "any", None, "C6", {"test": "C2"})
    return Plan(steps, ranges, wce_roles, notes)


def verify_ranges(devices, plan):
    problems = []
    for r in plan.ranges:
        dev = devices[r.role]
        if r.end > dev.size:
            problems.append(f"{r.role}: {r.purpose} ends beyond the device")
            continue
        if r.kind == "any":
            continue
        for p in check_zone_range(dev.zones, r.start, r.end, r.kind):
            problems.append(f"{r.role}: {r.purpose} [{human(r.start)}, {human(r.end)}): {p}")
    return problems


def check_step_ranges(step, plan):
    """Defense in depth: every write or reset lies inside a verified range of the right kind."""
    def inside(role, start, end, kind):
        return any(r.role == role and r.kind == kind and r.start <= start and end <= r.end
                   for r in plan.ranges)
    if step.kind == "zone-reset" and not inside(step.role, step.start, step.end, "sequential"):
        raise HarnessError(f"zone reset {step.start}..{step.end} on {step.role} is outside "
                           "the verified sequential ranges")
    for role, start, end, zone in step.regions():
        if not inside(role, start, end, zone):
            raise HarnessError(f"{step.run_id} [{start}, {end}) is outside the verified {zone} "
                               f"ranges of {role}")


# ---------------------------------------------------------------------------
# Command rendering


def fio_argv(args, step, devices, runs_dir):
    argv = [args.fio, "--output-format=json", f"--output={runs_dir}/{step.run_id}.json",
            "--eta=never", "--allow_mounted_write=0", "--direct=1", f"--ioengine={args.ioengine}",
            "--time_based=1", f"--runtime={args.runtime}", f"--ramp_time={args.ramp}",
            "--lat_percentiles=1", "--percentile_list=" + ":".join(f"{p:g}" for p in PERCENTILES),
            "--randrepeat=0", "--norandommap=1", "--group_reporting=0"]
    for job in step.jobs:
        dev = devices[job.role]
        # The verified kernel node, never the by-id name: fio splits filenames at ':'.
        argv += [f"--name={job.name}", f"--filename={dev.node}"]
        if dev.kind == "hdd":
            argv.append("--zonemode=zbd")
        argv += [f"--rw={job.rw}", f"--bs={job.bs}", f"--iodepth={job.iodepth}",
                 f"--offset={job.offset}", f"--size={job.size}"]
        argv += [f"--{k}={v}" for k, v in job.extra]
    return argv


def driver_argv(args, step, devices, runs_dir, rate=None):
    log = step.log
    argv = [sys.executable, SCRIPT, "commit-driver", "--i-understand-this-destroys-data",
            "--output", f"{runs_dir}/{step.run_id}.commit.json", "--mode", log.mode,
            "--bs", str(log.bs), "--offset", str(log.offset), "--size", str(log.size),
            "--runtime", str(args.runtime), "--ramp", str(args.ramp)]
    if log.rate_ref:
        argv += ["--rate", f"{rate:.3f}" if rate is not None else
                 f"<{log.rate_pct}% of the commit rate of {log.rate_ref}>"]
    for role in log.roles:
        argv += ["--device", devices[role].node]
    return argv


def report_range_argv(step, devices):
    return ["blkzone", "report", "--offset", str(step.start // SECTOR),
            "--length", str((step.end - step.start) // SECTOR), devices[step.role].node]


def wce_set_argv(path, value):
    return ["sdparm", f"--set=WCE={value}", path]


def rescan_path(dev):
    return f"/sys/block/{dev.name}/device/rescan"


def step_commands(args, step, devices, runs_dir):
    """Human-readable commands for the dry run, in execution order."""
    if step.kind == "wce":
        d = devices[step.role]
        return [shlex.join(wce_set_argv(d.path, step.value)),
                shlex.join(["sdparm", "--get=WCE", d.path]),
                f"echo 1 > {rescan_path(d)}",
                f"cat /sys/block/{d.name}/queue/write_cache   # must be "
                f"'{kernel_cache_name(step.value)}'"]
    if step.kind == "zone-reset":
        d = devices[step.role]
        return [f"ioctl(BLKRESETZONE, sector={step.start // SECTOR}, "
                f"nr_sectors={(step.end - step.start) // SECTOR}) on the held O_EXCL fd of {d.node}",
                shlex.join(report_range_argv(step, devices)) + "   # all zones must be empty"]
    out = []
    if step.jobs:
        out.append(shlex.join(fio_argv(args, step, devices, runs_dir)) + (" &" if step.log else ""))
    if step.log:
        out.append(shlex.join(driver_argv(args, step, devices, runs_dir)))
    return out


def version_commands(args):
    return [["uname", "-a"], [args.fio, "--version"], ["sdparm", "--version"],
            ["blkzone", "--version"], ["lsblk", "--version"]]


# ---------------------------------------------------------------------------
# Commit driver (runs as a child process on verified device nodes)


def latency_stats(values):
    """fio-style latency object from a list or array of nanoseconds."""
    if not values:
        return {"N": 0}
    ordered = sorted(values)
    return {"N": len(ordered), "min": ordered[0], "max": ordered[-1],
            "mean": sum(ordered) / len(ordered),
            "percentile": {f"{q:f}": quantile(ordered, q) for q in PERCENTILES}}


def commit_driver(args, out=sys.stdout, allow_regular=False):
    """Sequential log commits: one write of bs bytes, then fsync (fsync mode) or a single
    O_DSYNC (FUA) write. With several devices every commit is written to all of them in
    lockstep and completes when the slowest member does. With --rate, commits start on an
    absolute schedule (catch-up pacing); latency never includes the pacing sleep.
    allow_regular is for unit tests only (regular files, no O_DIRECT); the CLI never sets it."""
    bs, offset, size = args.bs, args.offset, args.size
    if bs <= 0 or bs % 4096 or offset % 4096 or size < bs or size % 4096:
        raise HarnessError("commit-driver: bs, offset and size must be 4 KiB aligned and size >= bs")
    for dev in args.device:
        mode = os.stat(dev).st_mode
        if not (stat.S_ISBLK(mode) or allow_regular and stat.S_ISREG(mode)):
            raise HarnessError(f"commit-driver: {dev} is not a block device")
    flags = os.O_WRONLY | os.O_CLOEXEC | (0 if allow_regular else os.O_DIRECT)
    flags |= os.O_DSYNC if args.mode == "fua" else 0
    fds = []
    buf = mmap.mmap(-1, bs)  # page aligned, as O_DIRECT requires
    buf.write(os.urandom(bs))
    k = len(args.device)
    commit_ns, member = array("q"), [(array("q"), array("q")) for _ in range(k)]
    result = {"tool": "cmr-commit-driver", "mode": args.mode, "bs": bs, "devices": k,
              "rate_target": args.rate, "runtime": args.runtime, "ramp": args.ramp}

    def one(i, pos):
        t0 = time.monotonic_ns()
        if os.pwrite(fds[i], buf, pos) != bs:
            raise OSError(f"short write on {args.device[i]}")
        t1 = time.monotonic_ns()
        if args.mode == "fsync":
            os.fsync(fds[i])
        return t1 - t0, time.monotonic_ns() - t1

    pool = concurrent.futures.ThreadPoolExecutor(k) if k > 1 else None
    try:
        for dev in args.device:
            fds.append(os.open(dev, flags))
        start = time.monotonic_ns()
        measure_from = start + args.ramp * 1_000_000_000
        stop = measure_from + args.runtime * 1_000_000_000
        interval = 1e9 / args.rate if args.rate else 0
        pos, issued, truncated = offset, 0, False
        while True:
            now = time.monotonic_ns()
            if interval:
                due = start + int(issued * interval)
                if due > now:
                    time.sleep((due - now) / 1e9)
                    now = time.monotonic_ns()
            if now >= stop:
                break
            if pos + bs > offset + size:
                pos = offset
            if pool:
                parts = list(pool.map(one, range(k), [pos] * k))
            else:
                parts = [one(0, pos)]
            done = time.monotonic_ns()
            issued += 1
            pos += bs
            if now >= measure_from:
                commit_ns.append(done - now)
                for (w, s), (wl, sl) in zip(parts, member):
                    wl.append(w)
                    sl.append(s)
                if len(commit_ns) >= args.max_samples:
                    truncated = True
                    break
        measured_s = max(1e-9, (min(time.monotonic_ns(), stop) - measure_from) / 1e9)
        n = len(commit_ns)
        result.update({"commits": n, "measured_s": measured_s, "commit_rate": n / measured_s,
                       "bw_bytes": n * bs / measured_s, "truncated": truncated,
                       "commit_lat_ns": latency_stats(commit_ns)})
        if k == 1:
            result["write_lat_ns"] = latency_stats(member[0][0])
            result["sync_lat_ns"] = latency_stats(member[0][1])
        else:
            result["members"] = [{"commit_lat_ns": latency_stats([a + b for a, b in zip(w, s)]),
                                  "write_lat_ns": latency_stats(w), "sync_lat_ns": latency_stats(s)}
                                 for w, s in member]
        status = 0
    except OSError as e:
        result["error"] = str(e)
        status = 1
    finally:
        if pool:
            pool.shutdown()
        for fd in fds:
            os.close(fd)
    write_json(args.output, result)
    return status


# ---------------------------------------------------------------------------
# Execution


@contextlib.contextmanager
def exclusive_lock(path):
    try:
        fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644)
    except OSError as e:
        raise HarnessError(f"cannot open lock file {path}: {e.strerror}") from None
    try:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            raise HarnessError(f"lock file {path} is not a regular file")
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise HarnessError(f"another cmr-bench run holds {path}") from None
        os.ftruncate(fd, 0)
        os.write(fd, f"{os.getpid()}\n".encode())
        yield
    finally:
        os.close(fd)


def write_json(path, value):
    tmp = f"{path}.tmp"
    with open(tmp, "w") as f:
        json.dump(value, f, indent=2, sort_keys=True)
        f.write("\n")
    os.replace(tmp, path)


def load_json(path):
    text = Path(path).read_text()
    start = text.find("{")
    if start < 0:
        raise ValueError(f"{path}: no JSON object")
    return json.loads(text[start:])


def now():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds")


class Executor:
    def __init__(self, system, args, devices, plan, out=sys.stdout):
        self.system, self.args, self.devices, self.plan, self.out = system, args, devices, plan, out
        self.results = Path(args.results)
        self.runs = self.results / "runs"
        self.log = self.results / "commands.log"
        self.wce = {"original": {}, "transitions": [], "restored": {}}
        self.held = {}
        self.children = []
        self.roles = sorted({r for s in plan.steps for r, *_ in s.regions()} | set(plan.wce_roles))

    def say(self, text):
        print(text, file=self.out, flush=True)

    def note(self, text):
        with open(self.log, "a") as log:
            log.write(f"# {now()} {text}\n")

    def revalidate(self):
        for role in self.roles:
            dev = self.devices[role]
            node = self.system.realpath(dev.path)
            dev_t = (self.system.read_text(f"/sys/class/block/{dev.name}/dev") or "").strip()
            if node != dev.node or dev_t != dev.dev_t:
                raise HarnessError(f"{role}: {dev.path} now resolves to {node} ({dev_t}); "
                                   f"expected {dev.node} ({dev.dev_t})")
            if self.system.listdir(f"/sys/class/block/{dev.name}/holders"):
                raise HarnessError(f"{role}: device acquired holders during the run")
            hits = mount_users(self.system, {dev.node}, {dev.dev_t})
            if hits:
                raise HarnessError(f"{role}: {hits[0]} during the run")

    def run_command(self, argv):
        self.note("")
        rc = self.system.execute(argv, str(self.log))
        if rc != 0:
            raise HarnessError(f"command failed with status {rc}: {shlex.join(argv)}")

    def query_wce(self, role):
        r = self.system.query(["sdparm", "--get=WCE", self.devices[role].path])
        return parse_sdparm_wce(r.stdout)[0] if r.returncode == 0 else None

    def scsi(self):
        """Optional Linux SCSI counters, separated by operation and device."""
        result = {}
        for role, dev in self.devices.items():
            if dev.kind != "hdd":
                continue
            values = [self.system.read_text(f"/sys/block/{dev.name}/device/{key}")
                      for key in ("ioerr_cnt", "iotmo_cnt")]
            if all(v is not None for v in values):
                result[role] = [int(v, 0) for v in values]
        return result

    def kernel_cache(self, role):
        """Make the kernel re-read the caching mode page, then return queue/write_cache."""
        dev = self.devices[role]
        self.note(f"echo 1 > {rescan_path(dev)}")
        before = self.scsi()
        self.system.write_sysfs(rescan_path(dev), "1")
        self.wce.setdefault("rescans", []).append(dict(role=role, before=before, after=self.scsi()))
        return (self.system.read_text(f"/sys/block/{dev.name}/queue/write_cache") or "").strip()

    def set_wce(self, role, value):
        self.run_command(wce_set_argv(self.devices[role].path, value))
        got = self.query_wce(role)
        kernel = self.kernel_cache(role) if got == value else None
        self.wce["transitions"].append({"role": role, "value": value, "read_back": got,
                                        "kernel": kernel, "time": now()})
        write_json(self.results / "wce.json", self.wce)
        if got != value:
            raise HarnessError(f"{role}: WCE reads back {got} after setting {value}")
        if kernel != kernel_cache_name(value):
            raise HarnessError(f"{role}: kernel queue/write_cache is {kernel!r} after setting "
                               f"WCE={value}; flushes and FUA would not match the drive")

    def restore_wce(self):
        failed = []
        for role, value in self.wce["original"].items():
            try:
                rc = self.system.execute(wce_set_argv(self.devices[role].path, value), str(self.log))
                got = self.query_wce(role)
                kernel = self.kernel_cache(role)
            except Exception as e:  # noqa: BLE001 - restore must try every device
                rc, got, kernel = str(e), None, None
            self.wce["restored"][role] = {"value": value, "status": rc, "read_back": got,
                                          "kernel": kernel}
            if rc != 0 or got != value or kernel != kernel_cache_name(value):
                failed.append(role)
        with contextlib.suppress(OSError):
            write_json(self.results / "wce.json", self.wce)
        for role in failed:
            dev = self.devices[role]
            self.say(f"ERROR: could not restore WCE on {role}; run manually: "
                     f"{shlex.join(wce_set_argv(dev.path, self.wce['original'][role]))} && "
                     f"echo 1 > {rescan_path(dev)}")
        if not failed and self.wce["original"]:
            self.say("WCE restored: " + ", ".join(f"{r}={v}" for r, v in self.wce["original"].items()))
        return not failed

    def reset_zones(self, step):
        dev = self.devices[step.role]
        sector, count = step.start // SECTOR, (step.end - step.start) // SECTOR
        self.note(f"ioctl BLKRESETZONE {dev.node} sector={sector} nr_sectors={count}")
        try:
            self.system.reset_zones(self.held[step.role], sector, count)
        except OSError as e:
            raise HarnessError(f"{step.role}: zone reset failed: {e}") from None
        r = self.system.query(report_range_argv(step, self.devices))
        zones = parse_blkzone_report(r.stdout) if r.returncode == 0 else []
        expected = (step.end - step.start) // dev.zone_bytes
        if len(zones) != expected or any(z.cond != ZONE_COND_EMPTY or z.wptr != 0
                                         or z.type != ZONE_SEQ_REQUIRED for z in zones):
            raise HarnessError(f"{step.role}: zones in [{step.start}, {step.end}) are not empty "
                               "after reset")

    def run_step(self, step):
        before_scsi = self.scsi()
        rate = ref_rate = None
        if step.log and step.log.rate_ref:
            ref = load_json(self.runs / f"{step.log.rate_ref}.commit.json")
            ref_rate = ref.get("commit_rate") or 0
            rate = ref_rate * step.log.rate_pct / 100
            if rate <= 0:
                raise HarnessError(f"{step.log.rate_ref} reports no commit rate")
        queue = {role: {k: (self.system.read_text(
                    f"/sys/class/block/{self.devices[role].name}/queue/{k}") or "").strip()
                        for k in ("fua", "write_cache")}
                 for role in sorted({r for r, *_ in step.regions()})}
        programs = []
        if step.jobs:
            programs.append(("fio", fio_argv(self.args, step, self.devices, str(self.runs)),
                             self.runs / f"{step.run_id}.log"))
        if step.log:
            programs.append(("driver", driver_argv(self.args, step, self.devices, str(self.runs), rate),
                             self.runs / f"{step.run_id}.commit.log"))
        meta = {"run_id": step.run_id, "seq": self.plan.steps.index(step),
                "experiment": step.experiment, "params": step.params,
                "argv": {name: argv for name, argv, _ in programs}, "queue": queue,
                "runtime": self.args.runtime, "ramp": self.args.ramp,
                "rate": rate, "ref_rate": ref_rate, "start": now()}
        write_json(self.runs / f"{step.run_id}.meta.json", meta)
        for name, argv, _ in programs:
            self.note(f"{step.run_id} {name}: {shlex.join(argv)}")
        self.children = [self.system.spawn(argv, str(log)) for _, argv, log in programs]
        rcs = [p.wait() for p in self.children]
        self.children = []
        meta.update({"status": 0 if not any(rcs) else f"exit status {rcs}", "end": now()})
        meta["scsi_before"] = before_scsi
        meta["scsi_after"] = self.scsi()
        if before_scsi != meta["scsi_after"]:
            meta["status"] = "SCSI counters changed during measured I/O"
        if not any(rcs):
            try:
                if step.jobs:
                    errors = [j.get("error", 0)
                              for j in load_json(self.runs / f"{step.run_id}.json").get("jobs", [])]
                    if not errors or any(errors):
                        meta["status"] = f"fio job errors {errors}"
                if step.log:
                    c = load_json(self.runs / f"{step.run_id}.commit.json")
                    if c.get("error") or not c.get("commits"):
                        meta["status"] = f"commit driver: {c.get('error', 'no commits')}"
            except (OSError, ValueError) as e:
                meta["status"] = f"unreadable output: {e}"
        write_json(self.runs / f"{step.run_id}.meta.json", meta)
        if meta["status"] != 0:
            raise HarnessError(f"{step.run_id}: {meta['status']}")

    def run(self):
        args = self.args
        with exclusive_lock(args.lock_file):
            self.results.parent.mkdir(parents=True, exist_ok=True)
            try:
                self.results.mkdir(mode=0o700)
            except FileExistsError:
                raise HarnessError(f"results directory {self.results} exists; use a fresh one") from None
            self.runs.mkdir()
            self.log.touch()
            versions = {shlex.join(c): self.system.query(c).stdout.strip() for c in version_commands(args)}
            write_json(self.results / "run.json", {
                "tool": "cmr-bench", "fake": self.system.fake, "start": now(),
                "argv": sys.argv, "args": {k: v for k, v in vars(args).items() if k != "func"},
                "versions": versions, "notes": self.plan.notes,
                "ranges": [dataclasses.asdict(r) for r in self.plan.ranges]})
            write_json(self.results / "devices.json", {
                role: {"path": d.path, "node": d.node, "dev": d.dev_t, "size": d.size,
                       "identity": d.identity, "queue": d.queue, "zone_bytes": d.zone_bytes,
                       "conventional_bytes": d.conventional_bytes, "wce": d.wce}
                for role, d in self.devices.items()})
            old = {s: signal.getsignal(s) for s in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)}

            def stop(signum, _frame):
                raise SystemExit(128 + signum)
            ok = restored = False
            try:
                for s in (signal.SIGTERM, signal.SIGHUP):
                    signal.signal(s, stop)
                for role in self.plan.wce_roles:
                    self.wce["original"][role] = self.devices[role].wce
                write_json(self.results / "wce.json", self.wce)
                self.say("original WCE: " + ", ".join(f"{r}={v}" for r, v in self.wce["original"].items())
                         + f" (recorded in {self.results}/wce.json)")
                for role in self.roles:
                    self.held[role] = self.system.lock_device(self.devices[role].node)
                for i, step in enumerate(self.plan.steps, 1):
                    self.revalidate()
                    check_step_ranges(step, self.plan)
                    label = step.run_id or f"{step.kind} {step.role}"
                    self.say(f"[{i}/{len(self.plan.steps)}] {label}")
                    if step.kind == "wce":
                        self.set_wce(step.role, step.value)
                    elif step.kind == "zone-reset":
                        self.reset_zones(step)
                    else:
                        self.run_step(step)
                ok = True
            finally:
                for s in old:
                    signal.signal(s, signal.SIG_IGN)
                try:
                    for child in self.children:
                        child.kill()
                    restored = self.restore_wce()
                    for fd in self.held.values():
                        self.system.unlock_device(fd)
                finally:
                    for s, h in old.items():
                        signal.signal(s, h)
            self.say(f"results: {self.results}")
            return 0 if ok and restored else 1


# ---------------------------------------------------------------------------
# Dry-run output


def estimate_seconds(args, plan):
    runs = sum(1 for s in plan.steps if s.kind == "run")
    return runs * (args.runtime + args.ramp + 2) + sum(10 for s in plan.steps if s.kind != "run")


def print_plan(args, system, devices, plan, problems, out):
    p = lambda text="": print(text, file=out)
    p("cmr-bench " + ("EXECUTE" if args.execute else "DRY RUN (nothing will be written)")
      + ("  [FAKE DEVICES]" if system.fake else ""))
    p()
    p("Devices (read-only inspection):")
    for role, d in devices.items():
        geo = (f"conventional prefix {human(d.conventional_bytes)} in "
               f"{d.conventional_bytes // d.zone_bytes} zones of {human(d.zone_bytes)}"
               if d.zone_bytes else "")
        wce = "" if d.wce is None else f", WCE={d.wce}, fua={d.queue.get('fua', '?')}"
        p(f"  {role:7} {d.path} -> {d.node or '?'}  zoned={d.zoned or '?'}  "
          f"size={human(d.size)}  lbs={d.logical_block}{wce}  {geo}".rstrip())
    if plan is not None:
        p()
        p("Verified write/read ranges:")
        for r in plan.ranges:
            p(f"  {r.role:7} [{human(r.start)}, {human(r.end)})  {r.kind:12}  {r.purpose}")
        for note in plan.notes:
            p(f"  note: {note}")
        p()
        runs_dir = f"{args.results}/runs"
        p(f"Results directory (created fresh on --execute): {args.results}")
        p(f"Exclusive lock: {args.lock_file}; every used disk is held O_EXCL with a BSD lock")
        p("Recorded first: " + "; ".join(shlex.join(c) for c in version_commands(args)))
        p()
        p("Steps:")
        for i, step in enumerate(plan.steps, 1):
            if step.kind == "wce":
                title = f"set WCE={step.value} on {step.role}"
            elif step.kind == "zone-reset":
                title = f"reset C4 sequential zones on {step.role}"
            else:
                title = step.run_id
            p(f"  [{i}] {step.experiment + ' ' if step.experiment else ''}{title}")
            for cmd in step_commands(args, step, devices, runs_dir):
                p(f"      {cmd}")
        p("  [finally] restore original WCE, verified by sdparm read-back and queue/write_cache:")
        for role in plan.wce_roles:
            d = devices[role]
            p(f"      {shlex.join(wce_set_argv(d.path, d.wce))}; echo 1 > {rescan_path(d)}")
        runs = sum(1 for s in plan.steps if s.kind == "run")
        secs = estimate_seconds(args, plan)
        by_exp = {}
        for s in plan.steps:
            if s.kind == "run":
                by_exp[s.experiment] = by_exp.get(s.experiment, 0) + 1
        p()
        p(f"Summary: {runs} runs ({', '.join(f'{k}: {v}' for k, v in sorted(by_exp.items()))}), "
          f"{sum(1 for s in plan.steps if s.kind == 'zone-reset')} zone resets, "
          f"{sum(1 for s in plan.steps if s.kind == 'wce')} WCE changes, "
          f"estimated {secs // 3600} h {secs % 3600 // 60} min")
    p()
    if problems:
        p("Guard: REFUSED")
        for prob in problems:
            p(f"  - {prob}")
    else:
        p("Guard: all checks passed")


# ---------------------------------------------------------------------------
# Report


def percentile(lat, q):
    for k, v in (lat.get("percentile") or {}).items():
        if abs(float(k) - q) < 1e-6:
            return v
    return None


def dir_stats(job, ddir):
    d = (job or {}).get(ddir) or {}
    lat = d.get("lat_ns") or d.get("clat_ns") or {}
    out = {"bw": d.get("bw_bytes", 0), "iops": d.get("iops", 0.0), "n": lat.get("N", d.get("total_ios", 0)),
           "max": lat.get("max")}
    for q in PERCENTILES:
        out[q] = percentile(lat, q)
    return out


def ms(ns):
    return None if ns is None else ns / 1e6


@dataclass
class Run:
    run_id: str
    experiment: str
    params: dict
    meta: dict
    data: dict | None  # fio JSON
    commit: dict | None  # commit-driver JSON
    status: object

    def job(self, name):
        if not self.data:
            return None
        return next((j for j in self.data.get("jobs", []) if j.get("jobname") == name), None)

    @property
    def ok(self):
        return self.status == 0 and (self.data is not None or self.commit is not None)

    def fua_emulated(self):
        """True if this run issues FUA writes and some device reports queue/fua == 0."""
        uses_fua = self.params.get("fua") == 1 or self.params.get("mode") == "fua"
        return uses_fua and any(q.get("fua") == "0" for q in self.meta.get("queue", {}).values())


def load_runs(results):
    runs = []
    metas = [json.loads(m.read_text()) | {"_path": m}
             for m in Path(results, "runs").glob("*.meta.json")]
    for meta in sorted(metas, key=lambda m: (m.get("seq", 1 << 30), m["run_id"])):
        base = meta["_path"].parent / meta["run_id"]
        data = commit = None
        if meta.get("status") == 0:
            with contextlib.suppress(ValueError, OSError):
                data = load_json(f"{base}.json")
            with contextlib.suppress(ValueError, OSError):
                commit = load_json(f"{base}.commit.json")
        runs.append(Run(meta["run_id"], meta["experiment"], meta["params"], meta, data, commit,
                        meta.get("status")))
    return runs


def commit_stats(run):
    """Exact per-commit latency percentiles (ns) and the measured commit rate."""
    c = run.commit if run else None
    if not c:
        return None
    lat = c.get("commit_lat_ns") or {}
    out = {"rate": c.get("commit_rate", 0.0), "bw": c.get("bw_bytes", 0), "n": lat.get("N", 0)}
    for q in PERCENTILES:
        out[q] = percentile(lat, q)
    members = [m.get("commit_lat_ns") or {} for m in c.get("members", [])]
    out["member_p99"] = max((percentile(m, 99.0) or 0 for m in members), default=None)
    return out


def quantile(sorted_values, q):
    if not sorted_values:
        return None
    rank = math.ceil(q * len(sorted_values) / 100 - 1e-9)
    return sorted_values[min(len(sorted_values), max(1, rank)) - 1]


def fmt(value, digits=2):
    if value is None:
        return "-"
    if isinstance(value, float):
        return f"{value:.0f}" if abs(value) >= 1000 else f"{value:.{digits}f}"
    return str(value)


def table(headers, rows):
    rows = [[fmt(c) for c in r] for r in rows]
    widths = [max(len(str(h)), *(len(r[i]) for r in rows)) if rows else len(str(h))
              for i, h in enumerate(headers)]
    line = lambda cells: "  ".join(str(c).ljust(w) if i == 0 else str(c).rjust(w)
                                   for i, (c, w) in enumerate(zip(cells, widths))).rstrip()
    return "\n".join(["  " + line(headers)] + ["  " + line(r) for r in rows])


def wce_label(v):
    return "-" if v is None else ("on" if v else "off")


def mode_label(run, mode):
    return mode + (" (emul)" if run.fua_emulated() else "")


def c4_mixes(runs, max_share_error):
    """SMR-only baselines per WCE state and one record per C4 mix run."""
    base = {}
    for r in runs:
        if r.experiment == "C4" and r.params.get("kind") == "smr-only" and r.ok and r.job("smr"):
            base[r.params["wce"]] = dir_stats(r.job("smr"), "write")["bw"]
    mixes = []
    for r in runs:
        if r.experiment != "C4" or r.params.get("kind") != "mix":
            continue
        smr = dir_stats(r.job("smr"), "write")["bw"] if r.job("smr") else None
        b = base.get(r.params["wce"])
        log = commit_stats(r)
        ref = r.meta.get("ref_rate")
        share = 100 * log["rate"] / ref if log and ref else None
        target = r.params["mix"][1]
        mixes.append({"run": r, "wce": r.params["wce"], "mix": tuple(r.params["mix"]),
                      "mode": r.params.get("mode"), "smr_bw": smr, "log": log, "ref": ref,
                      "target_rate": r.meta.get("rate"), "share": share, "target": target,
                      "loss": None if smr is None or not b else max(0.0, (1 - smr / b) * 100),
                      "valid": r.ok and share is not None and abs(share - target) <= max_share_error})
    return base, mixes


def tri(values):
    """Combine pass/fail/unknown: any False fails, else any None is unknown."""
    return False if any(v is False for v in values) else (None if any(v is None for v in values) else True)


def evaluate(runs, commit, mode, max_p99_ms, max_loss_pct, max_share_error):
    """Apply the decision rule per WCE state. Returns (verdict, rows)."""
    _, mixes = c4_mixes(runs, max_share_error)
    states = sorted({r.params.get("wce") for r in runs if r.experiment in ("C2", "C4")} - {None},
                    reverse=True)
    rows = []
    for wce in states:
        c2 = next((r for r in runs if r.experiment == "C2" and r.params.get("wce") == wce
                   and r.params.get("mode") == mode and r.params.get("commit") == commit), None)
        lat = commit_stats(c2) if c2 and c2.ok else None
        p99 = ms(lat[99.0]) if lat else None
        lat_ok = None if p99 is None else p99 <= max_p99_ms
        mine = [m for m in mixes if m["wce"] == wce]
        valid = [m for m in mine if m["valid"] and m["loss"] is not None]
        invalid = [m for m in mine if m not in valid]
        loss = max((m["loss"] for m in valid), default=None)
        if any(m["loss"] > max_loss_pct for m in valid):
            loss_ok = False
        else:
            loss_ok = True if valid and not invalid else None
        timed = [m for m in valid if m["mode"] == mode and m["run"].params.get("commit") == commit and m["log"] and m["log"][99.0] is not None]
        log_p99 = max((ms(m["log"][99.0]) for m in timed), default=None)
        if any(ms(m["log"][99.0]) > max_p99_ms for m in timed):
            log_ok = False
        else:
            log_ok = True if mine and len(timed) == len(mine) else None
        rows.append({"wce": wce, "p99_ms": p99, "lat_ok": lat_ok, "loss_pct": loss,
                     "loss_ok": loss_ok, "log_p99_ms": log_p99, "log_ok": log_ok,
                     "invalid": [f"{m['mix'][0]}/{m['mix'][1]}" for m in invalid],
                     "holds": tri([lat_ok, loss_ok, log_ok])})
    if any(r["holds"] for r in rows):
        verdict = "ENABLE"
    elif rows and all(r["holds"] is False for r in rows):
        verdict = "RESTRICT"
    else:
        verdict = "INCONCLUSIVE"
    return verdict, rows


def protected_complete(runs, wce, commit, mode, widths, mixes, threshold):
    """Require every planned reference and mix, including the single-head control."""
    matching = [r for r in runs if r.ok and r.params.get("wce") == wce
                and r.params.get("commit") == commit and r.params.get("mode") == mode]
    if not widths or not mixes:
        return False
    for width in [1, *widths]:
        refs = [r for r in matching if r.experiment == ("C2" if width == 1 else "C5")
                and r.params.get("ways", 1) == width]
        if len(refs) != 1:
            return False
        ref, = refs
        stats = commit_stats(ref)
        if not stats or not stats["n"] or stats[99.0] is None or ms(stats[99.0]) > threshold:
            return False
        if width > 1 and len(ref.commit.get("members", [])) != width:
            return False
        for mix in mixes:
            cases = [r for r in matching if r.experiment == "C4" and r.params.get("kind") == "mix"
                     and r.params.get("ways", 1) == width and list(r.params["mix"]) == list(mix)]
            if len(cases) != 1:
                return False
            r, = cases
            if (not r.job("smr") or not r.commit or r.params.get("rate_ref") != ref.run_id
                    or r.meta.get("ref_rate") != stats["rate"]
                    or (width > 1 and len(r.commit.get("members", [])) != width)):
                return False
    return True


def report(args, out=sys.stdout):
    results = Path(args.results)
    if not (results / "runs").is_dir():
        raise HarnessError(f"{results} is not a cmr-bench results directory")
    p = lambda text="": print(text, file=out)
    info = {}
    with contextlib.suppress(OSError, ValueError):
        info = json.loads((results / "run.json").read_text())
    runs = load_runs(results)
    p(f"CMR characterization report ({len(runs)} runs)")
    versions = info.get("versions", {})
    uname = next((v for k, v in versions.items() if k.startswith("uname")), "")
    fio_v = next((v for k, v in versions.items() if k.endswith("--version") and "fio" in v), "")
    if uname or fio_v:
        p(f"  kernel {uname.split()[2] if len(uname.split()) > 2 else '?'}, {fio_v or 'fio ?'}")
    if info.get("fake"):
        p("  WARNING: FAKE DATA from a test fixture; not a measurement")
    failed = [r.run_id for r in runs if not r.ok]
    if failed:
        p(f"  incomplete or failed runs: {', '.join(failed)}")
    by = lambda e: [r for r in runs if r.experiment == e and r.ok]
    lat3 = lambda s: [ms(s[50.0]), ms(s[99.0]), ms(s[99.9])] if s else [None] * 3
    thr = args.max_commit_p99_ms

    rows = []
    for r in by("C1"):
        s = dir_stats(r.job("c1"), "write")
        pr = r.params
        rows.append([wce_label(pr["wce"]), size_label(pr["bs"]), pr["qd"],
                     f"{pr['fua']}{' (emul)' if r.fua_emulated() else ''}",
                     size_label(pr["span"]), s["iops"], s["bw"] / 1e6, *lat3(s)])
    if rows:
        p()
        p("C1 random write, hdd0 conventional prefix (latency in ms)")
        p(table(["wce", "bs", "qd", "fua", "span", "IOPS", "MB/s", "p50", "p99", "p99.9"], rows))

    rows = []
    for r in by("C2"):
        c = commit_stats(r)
        pr = r.params
        p99 = ms(c[99.0]) if c else None
        rows.append([wce_label(pr["wce"]), mode_label(r, pr["mode"]), size_label(pr["commit"]),
                     c and c["rate"], c and c["bw"] / 1e6, *lat3(c), ms(c[99.99]) if c else None,
                     "-" if p99 is None else ("yes" if p99 <= thr else "no")])
    if rows:
        p()
        p("C2 log append, one commit of N bytes each, hdd0 (exact per-commit latency in ms)")
        p(table(["wce", "mode", "N", "commits/s", "MB/s", "p50", "p99", "p99.9", "p99.99",
                 f"p99<={thr:g}"], rows))

    rows = []
    for r in by("C3"):
        s = dir_stats(r.job("c3"), "read")
        pr = r.params
        rows.append([wce_label(pr["wce"]), pr["qd"], size_label(pr["span"]), s["iops"],
                     s["bw"] / 1e6, *lat3(s)])
    if rows:
        p()
        p("C3 4 KiB random read, hdd0 (latency in ms)")
        p(table(["wce", "qd", "span", "IOPS", "MB/s", "p50", "p99", "p99.9"], rows))

    base, mixes = c4_mixes(runs, args.max_share_error)
    rows = []
    for wce, b in sorted(base.items(), reverse=True):
        rows.append([wce_label(wce), "SMR only", b / 1e6, 0.0] + ["-"] * 7)
        for m in sorted((m for m in mixes if m["wce"] == wce), key=lambda m: m["mix"], reverse=True):
            log = m["log"]
            rows.append([wce_label(wce), f"{m['mix'][0]}/{m['mix'][1]} x{m['run'].params.get('ways', 1)}",
                         None if m["smr_bw"] is None else m["smr_bw"] / 1e6, m["loss"],
                         m["ref"], m["target_rate"], log and log["rate"],
                         None if m["share"] is None else f"{m['share']:.1f}/{m['target']}",
                         "yes" if m["valid"] else "NO", *(lat3(log)[1:])])
    if rows:
        p()
        p("C4 far SMR stream + CMR log commits at LOG% of the standalone commit rate, hdd0")
        p(table(["wce", "mix", "SMR MB/s", "loss %", "ref/s", "target/s", "got/s", "share %",
                 "valid", "log p99", "log p99.9"], rows))
        p(f"  A mix is valid when the achieved share is within {args.max_share_error:g} points "
          "of LOG%; latency in ms.")

    rows = []
    for r in by("C5"):
        pr = r.params
        c = commit_stats(r)
        single = next((commit_stats(x) for x in by("C2") if x.params["wce"] == pr["wce"]
                       and x.params["mode"] == pr["mode"] and x.params["commit"] == pr["commit"]), None)
        m99 = c[99.0] if c else None
        rows.append([wce_label(pr["wce"]), pr["ways"], mode_label(r, pr["mode"]),
                     size_label(pr["commit"]), c and c["rate"], *lat3(c),
                     ms(c["member_p99"]) if c else None, ms(single[99.0]) if single else None,
                     None if not (m99 and single and single[99.0]) else m99 / single[99.0]])
    if rows:
        p()
        p("C5 mirrored log commits, lockstep (ms; a commit completes on the slowest member)")
        p(table(["wce", "ways", "mode", "N", "commits/s", "p50", "p99", "p99.9", "worst member p99",
                 "single p99 (C2)", "p99 ratio"], rows))

    rows = []
    hdd_c1 = {(r.params["bs"], r.params["qd"], r.params["fua"], r.params["span"], r.params["wce"]): r
              for r in by("C1")}
    hdd_c2 = {(r.params["mode"], r.params["commit"], r.params["wce"]): r for r in by("C2")}
    for r in by("C6"):
        pr = r.params
        if pr.get("test") == "C1":
            s = dir_stats(r.job("c6"), "write")
            ref = [hdd_c1.get((pr["bs"], pr["qd"], pr["fua"], pr["span"], w)) for w in (1, 0)]
            rows.append([f"C1 bs={size_label(pr['bs'])} qd={pr['qd']} fua={pr['fua']}"
                         f"{' (emul)' if r.fua_emulated() else ''} span={size_label(pr['span'])}",
                         s["iops"], ms(s[99.0]),
                         *[ms(dir_stats(x.job("c1"), "write")[99.0]) if x else None for x in ref]])
        else:
            c = commit_stats(r)
            ref = [commit_stats(hdd_c2.get((pr["mode"], pr["commit"], w))) for w in (1, 0)]
            rows.append([f"C2 {mode_label(r, pr['mode'])} N={size_label(pr['commit'])}",
                         c and c["rate"], ms(c[99.0]) if c else None,
                         *[ms(x[99.0]) if x else None for x in ref]])
    if rows:
        p()
        p("C6 Optane comparison (p99 in ms; IOPS or commits/s on the Optane)")
        p(table(["test", "Optane rate", "Optane p99", "hdd0 p99 wce=on", "hdd0 p99 wce=off"], rows))
    if any(r.ok and r.fua_emulated() for r in runs):
        p()
        p("  (emul): queue/fua was 0, so the block layer emulated FUA with a post-flush.")

    commit = args.commit_kib * KiB
    verdict, rows = evaluate(runs, commit, args.decision_mode, thr, args.max_smr_loss_pct,
                             args.max_share_error)
    p()
    p(f"Decision rule ({args.decision_mode} commits of {size_label(commit)}): C2 commit p99 <= {thr:g} ms, "
      f"C4 log commit p99 under interference <= {thr:g} ms, and worst C4 SMR throughput "
      f"loss <= {args.max_smr_loss_pct:g}%")
    yn = lambda v: "n/a" if v is None else ("pass" if v else "FAIL")
    for row in rows:
        invalid = f"  invalid mixes: {', '.join(row['invalid'])}" if row["invalid"] else ""
        p(f"  wce={wce_label(row['wce']):3}  C2 p99 {fmt(row['p99_ms'])} ms [{yn(row['lat_ok'])}]  "
          f"C4 log p99 {fmt(row['log_p99_ms'])} ms [{yn(row['log_ok'])}]  "
          f"SMR loss {fmt(row['loss_pct'], 1)}% [{yn(row['loss_ok'])}]{invalid}  -> "
          + {True: "rule holds", False: "rule fails", None: "inconclusive"}[row["holds"]])
    if verdict == "ENABLE":
        states = ", ".join(f"wce={wce_label(r['wce'])}" for r in rows if r["holds"])
        config = info.get("args", {})
        qualified = [row["wce"] for row in rows if row["holds"] and config.get("protected_mix")
                     and protected_complete(runs, row["wce"], commit, args.decision_mode,
                                            config.get("c5_ways"), config.get("c4_mixes"), thr)]
        if qualified:
            p(f"VERDICT: staging candidate after protected commits with WCE {qualified}.")
        else:
            p(f"VERDICT: retain minimal WAL pending protected commits (rule holds with {states}).")
    elif verdict == "RESTRICT":
        p("VERDICT: without T1, CMR holds only metadata and a minimal WAL; durable small writes "
          "go directly to open SMR zones and are repacked by GC.")
    else:
        p("VERDICT: inconclusive (missing or invalid C2/C4 data for the rule).")
    if by("C3"):
        p("C3: no automatic rule. CMR is not a data read cache unless the C3 table above "
          "contradicts that expectation.")
    return 0 if verdict != "INCONCLUSIVE" else 2


# ---------------------------------------------------------------------------
# Command line


class HelpFormatter(argparse.ArgumentDefaultsHelpFormatter):
    def _get_help_string(self, action):
        if action.default in (None, False, [], argparse.SUPPRESS) or "default" in (action.help or ""):
            return action.help
        return super()._get_help_string(action)


def build_parser():
    parser = argparse.ArgumentParser(
        prog="cmr-bench.py",
        description="CMR characterization harness for HM-SMR disks (experiments C1-C6). "
                    "Dry run by default; see benchmarks/cmr/README.md.")
    sub = parser.add_subparsers(dest="command", required=True)

    run = sub.add_parser("run", help="plan (default: dry run) or execute the experiments",
                         formatter_class=HelpFormatter)
    mode = run.add_mutually_exclusive_group()
    mode.add_argument("--dry-run", dest="execute", action="store_false", default=False,
                      help="inspect read-only and print every command (default)")
    mode.add_argument("--execute", dest="execute", action="store_true", default=False,
                      help="run the plan; DESTROYS DATA in the verified ranges")
    run.add_argument("--i-understand-this-destroys-data", dest="confirmed", action="store_true",
                     help="required together with --execute")
    run.add_argument("--hdd", action="append", default=[], metavar="BY_ID",
                     help="HM-SMR disk as /dev/disk/by-id/NAME; repeat for C5 (first is hdd0)")
    run.add_argument("--optane", metavar="BY_ID", help="comparison SSD for C6 (/dev/disk/by-id/NAME)")
    run.add_argument("--experiments", type=lambda s: csv_list(s, str.upper),
                     help="subset of C1..C6 (default: all that the devices allow)")
    run.add_argument("--wce", type=lambda s: csv_list(s, parse_wce), default="on,off",
                     help="HDD volatile write-cache states to test, in order")
    run.add_argument("--runtime", type=int, default=60, help="measured seconds per run")
    run.add_argument("--ramp", type=int, default=10, help="warm-up seconds per run, not measured")
    run.add_argument("--spans", type=lambda s: csv_list(s, parse_span), default="1G,16G,all",
                     help="C1/C3 spans from LBA 0; 'all' is the whole conventional prefix")
    run.add_argument("--c1-bs", type=lambda s: csv_list(s, parse_size), default="4k,16k,64k",
                     help="C1 block sizes")
    run.add_argument("--qd", type=lambda s: csv_list(s, int), default="1,32", help="C1/C3 queue depths")
    run.add_argument("--fua", type=lambda s: csv_list(s, int), default="0,1",
                     help="C1 FUA variants (1 = O_DSYNC direct writes, i.e. REQ_FUA)")
    run.add_argument("--log-kib", type=lambda s: csv_list(s, int), default="4,16,64,256,1024",
                     help="C2 commit sizes N in KiB (one write of N KiB per commit)")
    run.add_argument("--log-modes", type=lambda s: csv_list(s, str.lower), default="fsync,fua",
                     help="C2 commit modes: fsync (write, then fsync) and fua (one O_DSYNC write)")
    run.add_argument("--log-size", type=parse_size, default="1G", help="log region at LBA 0")
    run.add_argument("--commit-kib", type=int, default=64, help="commit size for C4 and C5")
    run.add_argument("--commit-mode", choices=("fsync", "fua"), default="fsync",
                     help="commit mode for the C4 log and C5")
    run.add_argument("--c4-mixes", type=lambda s: csv_list(s, parse_mix), default="70/30,50/50",
                     help="SMR/LOG pairs: the log runs at LOG%% of its standalone commit rate "
                          "(from C2) while the SMR stream is unthrottled")
    run.add_argument("--c4-smr-zones", type=int, default=128,
                     help="C4 stream uses this many sequential zones at the end of the disk")
    run.add_argument("--smr-bs", type=parse_size, default="1M", help="C4 SMR stream block size")
    run.add_argument("--smr-qd", type=int, default=1, help="C4 SMR stream queue depth")
    run.add_argument("--c5-ways", type=lambda s: csv_list(s, int), default="2,3",
                     help="C5 mirror widths")
    run.add_argument("--protected-mix", action="store_true",
                     help="repeat C4 with each C5 mirror at the matching standalone rate")
    run.add_argument("--optane-offset", type=parse_size, default=0, help="start of the C6 byte range")
    run.add_argument("--optane-length", type=parse_size, help="maximum permitted C6 length")
    run.add_argument("--optane-spans", type=lambda s: csv_list(s, parse_span), default="1G,16G",
                     help="C6 random-write spans on the Optane")
    run.add_argument("--ioengine", default="libaio", help="fio ioengine")
    run.add_argument("--fio", default="fio", help="fio binary")
    run.add_argument("--results", default=None,
                     help="fresh results directory (default /var/tmp/taushora-cmr-<UTC time>)")
    run.add_argument("--lock-file", default=DEFAULT_LOCK, help="exclusive run lock")
    run.add_argument("--fake-sysfs", metavar="FIXTURE",
                     help="testing only: inspect fake devices from a JSON fixture (dry run only)")
    run.set_defaults(func=main_run)

    rep = sub.add_parser("report", help="tables and the decision rule for a results directory",
                         formatter_class=HelpFormatter)
    rep.add_argument("results")
    rep.add_argument("--max-commit-p99-ms", type=float, default=20.0,
                     help="group-commit p99 threshold (C2 and the C4 log)")
    rep.add_argument("--max-smr-loss-pct", type=float, default=15.0,
                     help="worst C4 SMR throughput loss threshold")
    rep.add_argument("--max-share-error", type=float, default=5.0,
                     help="C4 mixes whose achieved log share misses LOG%% by more points are invalid")
    rep.add_argument("--commit-kib", type=int, default=64, help="C2 commit size N used by the rule")
    rep.add_argument("--decision-mode", choices=("fsync", "fua"), default="fsync",
                     help="commit mode used by the rule")
    rep.set_defaults(func=main_report)

    fx = sub.add_parser("fake-fixture", help="print a fake HC620/P4801X fixture for --fake-sysfs")
    fx.add_argument("--hdd", action="append", default=[], required=True)
    fx.add_argument("--optane")
    fx.set_defaults(func=main_fixture)

    drv = sub.add_parser("commit-driver",
                         help="internal: timed log commits on device nodes (started by run --execute)")
    drv.add_argument("--i-understand-this-destroys-data", dest="confirmed", action="store_true")
    drv.add_argument("--device", action="append", required=True, help="device node; repeat to mirror")
    drv.add_argument("--mode", choices=("fsync", "fua"), required=True)
    drv.add_argument("--bs", type=int, required=True)
    drv.add_argument("--offset", type=int, required=True)
    drv.add_argument("--size", type=int, required=True)
    drv.add_argument("--runtime", type=int, required=True)
    drv.add_argument("--ramp", type=int, default=0)
    drv.add_argument("--rate", type=float, default=0.0, help="target commits per second (0 = unpaced)")
    drv.add_argument("--max-samples", type=int, default=4_000_000)
    drv.add_argument("--output", required=True)
    drv.set_defaults(func=main_driver)
    return parser


def validate_run_args(args):
    """Return a usage error message, or None."""
    if not args.hdd:
        return "at least one --hdd /dev/disk/by-id/NAME is required"
    if len(args.hdd) > 4:
        return "at most four --hdd devices"
    paths = args.hdd + ([args.optane] if args.optane else [])
    for path in paths:
        if os.path.dirname(path) != BY_ID or not os.path.basename(path):
            return f"{path}: devices must be given as {BY_ID}/NAME"
    if len(set(paths)) != len(paths):
        return "a device path is given more than once"
    if args.execute and not args.confirmed:
        return "--execute also requires --i-understand-this-destroys-data"
    if args.execute and args.fake_sysfs:
        return "--fake-sysfs is for dry runs only"
    if args.experiments and any(e not in EXPERIMENTS for e in args.experiments):
        return f"--experiments must be a subset of {','.join(EXPERIMENTS)}"
    if args.runtime <= 0 or args.ramp < 0:
        return "--runtime must be positive and --ramp non-negative"
    if any(m not in ("fsync", "fua") for m in args.log_modes):
        return "--log-modes accepts fsync and fua"
    if any(f not in (0, 1) for f in args.fua):
        return "--fua accepts 0 and 1"
    if any(q <= 0 for q in args.qd) or args.smr_qd <= 0 or args.c4_smr_zones <= 0:
        return "queue depths and --c4-smr-zones must be positive"
    if any(k <= 0 for k in args.log_kib) or args.commit_kib <= 0:
        return "commit sizes must be positive"
    if any(w < 2 or w > 4 for w in args.c5_ways):
        return "--c5-ways values must be between 2 and 4"
    if any(bs % 4096 or bs <= 0 for bs in args.c1_bs) or args.smr_bs % 4096 or args.log_size <= 0:
        return "block sizes must be positive multiples of 4 KiB"
    if any(k % 4 for k in args.log_kib) or args.commit_kib % 4:
        return "commit sizes must be multiples of 4 KiB"
    if len(set(args.wce)) != len(args.wce):
        return "--wce lists a state twice"
    if args.results is None:
        stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
        args.results = f"/var/tmp/taushora-cmr-{stamp}"
    return None


def main_run(args, out=sys.stdout, system=None):
    if system is None:
        if args.fake_sysfs:
            system = FakeSystem(json.loads(Path(args.fake_sysfs).read_text()))
        else:
            system = System()
    if args.execute and not system.fake and os.geteuid() != 0:
        raise HarnessError("--execute must run as root")
    if not args.execute and os.path.exists(args.results):
        print(f"warning: {args.results} exists; --execute would refuse it", file=out)
    devices, problems = inspect_all(system, args)
    if not system.fake:
        for tool in (args.fio, *TOOLS[1:]):
            if shutil.which(tool) is None:
                problems.append(f"required tool {tool!r} is not installed")
    plan = None
    geometry = all(d.size and (d.kind != "hdd" or d.zones) for d in devices.values())
    if geometry:
        try:
            plan = build_plan(args, devices)
            problems += verify_ranges(devices, plan)
        except PlanError as e:
            problems.append(f"plan: {e}")
            plan = None
    elif not problems:
        problems.append("device geometry unavailable")
    print_plan(args, system, devices, plan, problems, out)
    if problems or plan is None:
        return 1
    if not args.execute:
        print("DRY RUN complete: no device, file or lock was touched.", file=out)
        return 0
    return Executor(system, args, devices, plan, out).run()


def main_report(args, out=sys.stdout):
    return report(args, out)


def main_fixture(args, out=sys.stdout):
    json.dump(hc620_fixture(args.hdd, args.optane), out, indent=2)
    out.write("\n")
    return 0


def main_driver(args, out=sys.stdout):
    if not args.confirmed:
        raise HarnessError("commit-driver writes to raw devices; it is started by run --execute")
    return commit_driver(args, out)


def main(argv=None, out=sys.stdout):
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.command == "run":
        error = validate_run_args(args)
        if error:
            parser.error(error)
    try:
        return args.func(args, out)
    except HarnessError as e:
        print(f"cmr-bench: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
