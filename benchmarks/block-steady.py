#!/usr/bin/env python3
"""Measure verified steady-state translation on fresh regular-file members."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('binary', type=Path)
parser.add_argument('--operations', type=int, default=3000)
parser.add_argument('--warmup', type=int, default=1500)
parser.add_argument('--layout', choices=['mirror', 'raid5', 'raid6'], action='append')
parser.add_argument('--cache-slots', type=int, action='append')
parser.add_argument('--directory', type=Path, default=Path(tempfile.gettempdir()))
args = parser.parse_args()
binary = args.binary.resolve(strict=True)
metadata = {
    'kind': 'environment', 'kernel': platform.release(), 'machine': platform.machine(),
    'binary_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(),
    'cpp_sha256': hashlib.sha256(Path(__file__).with_suffix('.cpp').read_bytes()).hexdigest(),
    'runner_sha256': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
    'pid': os.getpid(), 'cache_policy': 'disposable write-through; member files remain authoritative',
    'cpu_count': os.cpu_count(), 'cpu_affinity': sorted(os.sched_getaffinity(0)),
    'load_average_at_start': os.getloadavg(),
    'scope': 'warm host page cache; regular-file emulation with fsync; includes oracle/payload CPU; not HDD or ublk throughput',
}
print(json.dumps(metadata), flush=True)
for layout in args.layout or ['mirror', 'raid5', 'raid6']:
    for slots in args.cache_slots if args.cache_slots is not None else [0, 64]:
        root = Path(tempfile.mkdtemp(prefix='tau-steady-', dir=args.directory))
        filesystem = subprocess.run(['stat', '-f', '-c', '%T', str(root)], text=True, capture_output=True, check=True).stdout.strip()
        result = subprocess.run([str(binary), str(root), layout, str(slots), str(args.warmup), str(args.operations)], text=True, capture_output=True)
        if result.returncode:
            raise RuntimeError(f'benchmark failed; retained fixture {root}: {result.stderr}')
        row = json.loads(result.stdout)
        row.update(kind='measurement', filesystem=filesystem)
        assert row['warmup_reclaimed'] >= 4 and row['gc_reclaimed'] > 0
        assert row['hdd_only_restart_verified'] and row['logical_occupancy'] == 1.0
        print(json.dumps(row), flush=True)
        shutil.rmtree(root)
