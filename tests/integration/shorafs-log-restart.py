#!/usr/bin/env python3
"""Fill one 4 GiB log without installation, kill the daemon and time writable replay."""
import argparse
import json
import os
from pathlib import Path
from runpy import run_path
import subprocess
import tempfile
import time

from shorafs import bind_log, mounted, require

driver = run_path(str(Path(__file__).with_name("shorafs-log-dispatch.py")))


def peak(pid):
    for line in Path(f"/proc/{pid}/status").read_text().splitlines():
        if line.startswith("VmHWM:"):
            return int(line.split()[1]) / 1024
    raise RuntimeError("missing VmHWM")


def restart(binary, root, logs, samples, kernel):
    disks = [root / name for name in "abcd"]
    point = root / "mnt"
    point.mkdir(exist_ok=True)
    options = [*logs, "--workers", "4"]
    for attempt in range(2):
        start = time.monotonic()

        def verify(pid, dirty, read):
            elapsed = time.monotonic() - start
            require(dirty > 3 << 30, ("missing dirty backlog", dirty))
            # Leave half the sampled pages untouched until after SIGKILL.
            selected = list(samples.items())
            for at, byte in (selected if attempt else selected[::2]):
                require(read(at) == bytes([byte]) * 4096, ("lost logged image", at))
            rss = peak(pid)
            print(f"open {attempt + 1} {elapsed:.3f} s, peak {rss:.1f} MiB, dirty {dirty}", flush=True)
            require(rss < 1.2 * 1024, "unbounded image residency")

        if kernel:
            fs = binary / "shorafs"
            with mounted(fs, disks, point, *options) as daemon:
                path = point / "file"
                dirty = json.loads(subprocess.check_output([fs, "cache", "stats", path]))["log_dirty_bytes"]
                with path.open("rb", buffering=0) as data:
                    verify(daemon.pid, dirty, lambda at: os.pread(data.fileno(), 4096, at))
                if not attempt:
                    daemon.kill()
                    require(daemon.wait(timeout=30) == -9, "daemon survived SIGKILL")
        else:
            with driver["dispatch"](binary / "shorafs_dispatch", disks, *options, crash=not attempt) as send:
                driver["initialize"](send)
                handle = driver["opened"](send)
                dirty = driver["log_stats"](send, handle)[0]
                verify(send.pid, dirty, lambda at: driver["read"](send, handle, at, 4096))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bindir", type=Path)
    parser.add_argument("--dense", action="store_true", help="install all 32 GiB before overwriting")
    parser.add_argument("--mounted", action="store_true", help="use a kernel mount instead of libfuse packets")
    args = parser.parse_args()
    binary = args.bindir.resolve()
    cli = binary / "shora"
    helper = binary / "shora_test_logged_session"
    with tempfile.TemporaryDirectory(prefix="log-restart-") as tmp:
        root = Path(tmp)
        disks = [root / name for name in "abcd"]

        def run(*cmd):
            subprocess.run(list(map(str, cmd)), cwd=root, check=True, stdout=subprocess.DEVNULL)

        for disk in disks:
            run(cli, "native-member-create", disk, 256, 134, 16384, 4096)
        run(cli, "native-array-create", "raid10", "test", 130, "--format", 9, "--stripe-unit-kib", 64, *disks)
        run(cli, "native-volume-create", "files", 128, *disks)
        run(binary / "shorafs", "mkfs", "files", "--format", 3, "--metadata-pages", 1048576, *disks)
        logs = bind_log(cli, disks, 3, True, size=4 << 30, legs=1)
        run(helper, "dense" if args.dense else "sparse")
        result = subprocess.check_output([helper, "fill"], cwd=root, text=True)
        print(result.splitlines()[-1], flush=True)
        samples = {}
        for row in result.splitlines():
            if row.startswith("sample "):
                _, at, byte = row.split()
                samples[int(at)] = int(byte)
        require(len(samples) >= 14, "too few replay samples")
        restart(binary, root, logs, samples, args.mounted)
        print("PASS full log SIGKILL and writable replay")


if __name__ == "__main__":
    main()
