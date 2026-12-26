# Mounted shoraFS maintenance regression

Run [shorafs-jobs.py](../tests/integration/shorafs-jobs.py) in a disposable Linux
guest with Python 3, FUSE 3, mount permission and an executable build of both
tools. Keep [shorafs.py](../tests/integration/shorafs.py) alongside the test.

```sh
python3 tests/integration/shorafs-jobs.py build/s3/linux/x86_64/release
```

Use `--layout raid5` to select one layout. The test creates fresh files and
private admin endpoints under a unique mode-0700 directory in `/tmp`.
It removes its own old slot-zero file during each run. No device paths,
pre-existing arrays, external cache or network are required.

## What the test checks

1. Create four v9 members and one blank spare with 40 one-MiB zones each.
   Mount a Format 3 volume with four workers and pipelined writes. On RAID10,
   check that existing files and listening sockets survive attempted startup
   at the occupied path.
2. Sync a 12 MiB patterned file. Pause scrub, reject concurrent scrub and
   growth, send SIGKILL to the daemon, then reopen at a fresh endpoint.
   Verify the saved job position and data, cancel scrub and finish a new scan.
3. Reject a relative spare path and an invalid slot. Start an independent
   foreground writer before replacing slot zero. Count a unique 4 KiB record
   only after its fsync succeeds. Check the temporary enrollment write gate.
   Pause copying, confirm two more records, sync and reject growth and
   cancellation while the rebuild remains paused.
4. Unmount, unlink the retired member and assemble with the replacement.
   Verify the paused checkpoint and all confirmed appends. Resume copying,
   append and sync another record and wait for completion.
5. Preview and apply growth from 24 zones and 512 metadata pages to 28 zones
   and 768 pages. Check the capacity reported by statvfs, retry idempotently,
   reject shrinking, then write and sync a new file.
6. Check the new roster in slot order. Reopen read-only with members in reverse order. Compare all three files
   byte for byte and check capacity. Require restored redundancy, clean
   offline fsck and a complete physical scan with no missing members or
   repairs. The physical report's `verified` flag stays false on a clean
   scan because it describes verification after a repair.

## QEMU result

Linux 7.0.0-44-generic, x86-64 QEMU TCG, four virtual CPUs, 1536 MiB RAM,
Python 3.12, FUSE and tmpfs-backed member files. All three cases passed in
one guest invocation with exit status zero.

| Layout | Saved scrub zone | Saved rebuild zone / bytes | Confirmed appends read back | Stripes audited |
| --- | ---: | ---: | ---: | ---: |
| RAID10 | 2 | 1 / 1048576 | 44 | 97 |
| RAID5 | 1 | 0 / 327680 | 43 | 64 |
| RAID6 | 2 | 0 / 524288 | 38 | 97 |

Checkpoint positions and append counts depend on scheduling. The assertions
check preserved progress and every acknowledged record. This run covers
daemon loss during paused scrub and a clean remount during paused replacement.
It does not exercise host power loss, physical hot removal or drive performance.

The run used the following SHA-256 digests.

```text
f8ce183f7503b54fef86d4703d661a3cabfca736252d5373b07b1fbefbf22e1e  shora
d97456dc89bf20e28f5e240d5148229fb1a6cfff5bd1252f4cd8e63749896fc6  shorafs
47c2a79acff9ceea41333c12a0422bf16347f96d13d59ef4d0f46c6c6d25cfe9  shorafs.py
770e8dab99085c92cdf22bf4e9a28de82ab538bbe113422ec19b8e5c1deeb1e3  shorafs-jobs.py
```
