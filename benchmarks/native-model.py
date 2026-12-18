#!/usr/bin/env python3
"""Run the native timing-model benchmark (RFC 0023 10.4) and check that it is deterministic.

Every time in the output is virtual: it comes from the disk model in timed_device,
not from a clock. Command counts under "exact" are exact counts of the engine's
member commands. Only host_wall_seconds is measured, and it measures the in-memory
simulation, not storage performance.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess
import time

# (workload, requests, flush every N requests; 0 flushes once at the end)
PROFILES = [
    ('sequential', 64, 0),
    # S1-12b acceptance: 896 MiB, the largest run four 256 MiB simulated members hold with RAID0 zones.
    ('sequential', 896, 0, {'raid0'}),
    # S1-15 acceptance: the same 896 MiB read back in order, 1 MiB at a time, at least 900 virtual MiB/s.
    ('sequential-read', 896, 0, {'raid0'}),
    ('append', 1024, 1),
    ('append-fua', 1024, 0),
    ('append', 1024, 32),
    ('streams', 256, 0),
    ('translated', 2048, 0),
]
SMOKE_PROFILES = [
    ('sequential', 4, 0),
    ('sequential-read', 8, 0),
    ('append', 8, 4),
    ('append-fua', 8, 0),
    ('streams', 8, 0),
    ('translated', 8, 0),
]
LAYOUTS = ['raid0', 'raid10', 'raid5', 'raid6']

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('binary', type=Path)
parser.add_argument('--layout', choices=['raid0', 'mirror', 'raid5', 'raid6', 'raid10'], action='append')
parser.add_argument('--members', type=int, default=4)
parser.add_argument('--workload', choices=sorted({p[0] for p in PROFILES}), action='append')
parser.add_argument('--repeat', type=int, default=2, help='runs per profile; outputs must be identical')
parser.add_argument('--smoke', action='store_true', help='tiny request counts, for a quick check')
args = parser.parse_args()
if args.repeat < 1:
    parser.error('--repeat must be at least 1')
binary = args.binary.resolve(strict=True)
root = Path(__file__).resolve().parent.parent


def git(*command):
    result = subprocess.run(['git', '-C', str(root), *command], text=True, capture_output=True)
    return result.stdout.strip() if result.returncode == 0 else None


def cpu_model():
    try:
        for line in Path('/proc/cpuinfo').read_text().splitlines():
            if line.startswith('model name'):
                return line.split(':', 1)[1].strip()
    except OSError:
        pass
    return platform.processor()


print(json.dumps({
    'kind': 'environment', 'kernel': platform.release(), 'machine': platform.machine(), 'cpu': cpu_model(),
    'binary_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(),
    'cpp_sha256': hashlib.sha256(Path(__file__).with_suffix('.cpp').read_bytes()).hexdigest(),
    'runner_sha256': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
    'cpu_count': os.cpu_count(), 'repeat': args.repeat,
    'source_commit': git('rev-parse', '--short', 'HEAD'),
    'source_dirty': bool(git('status', '--porcelain', '--untracked-files=no')),
    'scope': 'in-memory simulated members; "model" fields are virtual timing-model output, '
             '"exact" fields are exact command counts; neither is a hardware measurement',
}), flush=True)

for layout in args.layout or LAYOUTS:
    for workload, count, flush_every, *only in SMOKE_PROFILES if args.smoke else PROFILES:
        if (args.workload and workload not in args.workload) or (only and layout not in only[0]):
            continue
        command = [str(binary), layout, str(args.members), workload, str(count), str(flush_every)]
        outputs = []
        started = time.monotonic()
        for _ in range(args.repeat):
            result = subprocess.run(command, text=True, capture_output=True)
            if result.returncode:
                raise RuntimeError(f'{" ".join(command)} failed: {result.stderr}')
            outputs.append(result.stdout)
        wall = (time.monotonic() - started) / args.repeat
        if any(output != outputs[0] for output in outputs):
            raise RuntimeError(f'{" ".join(command)} is not deterministic')
        row = json.loads(outputs[0])
        if row['requests'] != count:
            raise RuntimeError(f'{" ".join(command)} ran {row["requests"]} requests, expected {count}')
        exact = row['exact']
        if (exact['journal_groups'] < exact['journal_transactions']
                or (exact['groups_per_flush'] is None) != (exact['flush_requests'] == 0)
                or exact['inline_queues'] == 0
                or any(exact[key] for key in ('thread_queues', 'uring_queues', 'simulated_queues'))):
            raise RuntimeError(f'inconsistent simulated member accounting: {exact}')
        if workload == 'append-fua' and (exact['fua_requests'] != count or exact['flush_requests']):
            raise RuntimeError(f'inconsistent FUA accounting: {exact}')
        row['deterministic_runs'] = args.repeat
        row['host_wall_seconds'] = round(wall, 3)
        print(json.dumps(row), flush=True)
