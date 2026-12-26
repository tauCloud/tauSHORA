#!/usr/bin/env python3
"""Check shorafs_verify with independent SHA-256 vectors and optional cold volume."""
import argparse
import hashlib
import os
import struct
from pathlib import Path
import subprocess
import tempfile


def sample_sha256(path):
    """Take the mounted-file sample without scanning the whole payload."""
    with path.open("rb", buffering=0) as stream:
        info = os.fstat(stream.fileno())
        size = info.st_size
        root = hashlib.sha256(b"shoraFS-sample-v1\n" + struct.pack("<Q", size))
        pages = (size + 4095) // 4096
        if pages:
            for i in range(256):
                offset = (i * (pages - 1) // 255) * 4096
                length = min(4096, size - offset)
                data = os.pread(stream.fileno(), length, offset)
                if len(data) != length:
                    raise IOError("short sample read")
                root.update(hashlib.sha256(data).digest())
        after = os.fstat(stream.fileno())
        if info.st_size != after.st_size or info.st_mtime_ns != after.st_mtime_ns:
            raise IOError("input changed during sampling")
    return root.hexdigest()


def reference(path):
    root = hashlib.sha256(b"shoraFS-4K-v1\n")
    root.update(path.stat().st_size.to_bytes(8, "little"))
    with path.open("rb") as stream:
        while block := stream.read(4096):
            root.update(hashlib.sha256(block).digest())
    return root.hexdigest(), sample_sha256(path)


def verify(tool, reference_pair, source, code=0):
    digest, sample = reference_pair
    completed = subprocess.run(
        [tool, "--expect", digest, *source], text=True, capture_output=True, check=False
    )
    fields = dict(field.split("=", 1) for field in completed.stdout.split() if "=" in field)
    valid = fields.get("sha256_tree") == digest and fields.get("sample_sha256") == sample
    if completed.returncode != code or (not code and not valid):
        raise RuntimeError(f"unexpected verification result {completed.returncode} {completed.stdout} {completed.stderr}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    parser.add_argument("--against", type=Path, help="independent expected ordinary file")
    parser.add_argument("--volume", nargs="+", metavar="VALUE", help="volume ID, /path, simulated member paths")
    args = parser.parse_args()
    if bool(args.against) != bool(args.volume) or (args.volume and len(args.volume) < 3):
        parser.error("use --against FILE --volume ID /PATH MEMBER...")
    tool = args.tool.resolve(strict=True)
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory, "sample")
        for n in (0, 1, 4095, 4096, 4097, 65537, 1048576, 1048577, 2097333):
            path.write_bytes(bytes((i * 7 + i // 4096) % 256 for i in range(n)))
            verify(tool, reference(path), ["plain", path])
        expected = reference(path)
        data = path.read_bytes()
        path.write_bytes(data[4096:8192] + data[:4096] + data[8192:])
        verify(tool, expected, ["plain", path], code=1)
        path.write_bytes(data[:-1])
        verify(tool, expected, ["plain", path], code=1)
        verify(tool, expected, ["--index-cache-pages", "16", "plain", path], code=2)
    if args.volume:
        digest = reference(args.against)
        source = ["volume", *args.volume]
        verify(tool, digest, source)
        for value in ("1", "8192", "65536"):
            verify(tool, digest, ["--index-cache-pages", value, *source])
        for value in ("0", "-1", "+5", "8192x", "65537", "18446744073709551616"):
            verify(tool, digest, ["--index-cache-pages", value, *source], code=2)
        verify(tool, digest, ["--index-cache-pages", "8", "--index-cache-pages", "9", *source], code=2)
    print("Independent digest checks passed")


if __name__ == "__main__":
    main()
