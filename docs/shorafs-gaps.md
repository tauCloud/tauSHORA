# Gaps between logged WRITE replies

One C++ sender, depth 32, 32 workers, 4 KiB direct overwrites of
49,152 pages, kernel-cache and no-open. One 2 GiB log with 512-byte
frames and four file members on tmpfs. The installer ran freely.
The shared host had no FUSE device. The classic mount still needs a
read and a writev per request. The pipe fixture reads length and payload
separately and misses kernel submission, wakeups and inode locking.

## One second before the change

Start 100 ms after the first reply, 33,719 replies. The 20 longest
intervals ending in this second follow. Times in ms. Body times are
inside pwrite and include preemption. A preemption is an involuntary
context switch in the indicated phase. Its exact cause is unknown.

| End | Gap | Observation |
| ---: | ---: | --- |
| 24.487 | 19.971 | Guard wait 19.92, installer body 17.52 |
| 641.394 | 19.225 | Foreground 16 MiB body 18.90, two preemptions |
| 488.014 | 14.970 | Foreground 16 MiB body 9.42, two preemptions |
| 880.652 | 13.860 | Foreground 16 MiB body 13.55, preemption |
| 615.935 | 12.837 | Guard wait 9.12, installer held 5.15 with 0.024 CPU |
| 979.036 | 10.166 | Foreground 16 MiB body 9.63, two preemptions |
| 189.379 | 9.535 | Foreground 16 MiB body 9.30, preemption |
| 791.902 | 8.996 | Receive preempted |
| 591.948 | 7.942 | Receive slept and was preempted |
| 759.853 | 7.631 | Foreground 16 MiB body 7.35, three preemptions |
| 311.381 | 7.151 | Foreground 16 MiB body 6.93, preemption |
| 91.943 | 6.733 | Receive preempted, installer overlapped 1.56 |
| 131.927 | 6.706 | Receive preempted |
| 848.004 | 6.647 | Receive preempted |
| 195.986 | 6.607 | Receive preempted |
| 859.968 | 6.497 | Receive preempted |
| 740.005 | 6.477 | Receive preempted |
| 943.913 | 6.461 | Reply preempted |
| 255.951 | 6.401 | Receive preempted |
| 955.959 | 6.144 | Preempted between reply and receive |

Median wall µs including probes were 2.86 receive, 1.11 preparation,
0.45 guard acquisition, 5.69 edit through unlock, 0.76 reply and 0.47
return to receive. Guard acquisition p99 was 2.6 µs. Of 122 installer
holds, median 38 µs, the longest took 19.87 ms including 15.58 ms CPU.
Another 4.55 ms guard wait overlapped 76 holds. A yield can repeatedly
lose the receiver its turn. No deadline advance notified the installer
in this window. The per-request scheduling check remains.

## Changes and limits

Prepared writes can issue one sealed body range before the commit
when no native dependency is outstanding. This spreads the transfer
cost across the burst. No additional flush, change to head order or
change to replay. At every eighth retirement break the installer also
lets a foreground contender acquire the guard before continuing.
Doing this at every break slowed retirement enough to encounter pacing
in one 98,304-write trial.

A second trace had 23,108 replies, 92 installer holds, median 408 µs
and maximum 1.24 ms. At most one hold overlapped a guard acquisition.
The longest gap was 8.15 ms. In 19 of the top 20 gaps the longest phase
included a preemption. The other receive slept. A repeat had 25,158
replies, a 4.46 ms maximum hold and a 10.05 ms maximum gap. Neither
second establishes a bound on a hold or wakeup.

Five alternating pairs without probes, 61,440 writes per run, no
pacing or retry. Medians of the client results include queue time.

| Daemon | Writes/s | Range | p50 µs | p99 µs |
| --- | ---: | --- | ---: | ---: |
| Before | 29,531 | 24,240–34,101 | 402 | 10,869 |
| After | 28,792 | 22,787–40,764 | 514 | 8,220 |

Lower p99 came with higher p50. No throughput gain established.
Three more pairs with two workers gave 40,084 and 40,253 writes/s,
p50 374 and 453 µs, p99 7,508 and 6,894 µs. The two worker counts
ran at different times.

## Installer held

Three alternating pairs with the Python foreground client, 32 workers,
1,024 requests or 96 sync pairs per cell. Median operations/s before
and after. Both log files were prewritten. The shared ext4 disk had
13–29 sync pairs/s at depth 1 across these runs. This is a noisy
regression check, with no Optane measurements.

| Operation | Depth | tmpfs before | tmpfs after | ext4 before | ext4 after |
| --- | ---: | ---: | ---: | ---: | ---: |
| Write | 1 | 19,254 | 23,966 | 29,420 | 29,112 |
| Write | 32 | 37,945 | 34,578 | 35,012 | 35,599 |
| Write and fdatasync | 1 | 9,095 | 22,797 | 29 | 20 |
| Write and fdatasync | 32 | 32,982 | 45,449 | 551 | 565 |
| Resident read | 1 | 46,261 | 47,301 | 36,915 | 43,411 |
| Resident read | 32 | 46,132 | 46,760 | 31,207 | 59,234 |
| Read after reopen | 1 | 26,601 | 18,466 | 30,049 | 31,441 |
| Read after reopen | 32 | 43,749 | 46,782 | 66,096 | 45,428 |

## Reproduce

Check the [mounted sweep](shorafs-workers.md#run) on the target device.
For the pipe probe use the same build and tmpfs setup. Increase the
count if the stream ends before the window. The first trace used
98,304 writes. Discard runs reaching pacing or retry.

```sh
python3 -B tests/integration/shorafs-gaps.py "$bin"
python3 -B tests/integration/shorafs-gaps.py "$bin" --no-trace
python3 -B tests/integration/shorafs-foreground.py "$bin" --before "$old_bin" --disk "$disk_dir" --runs 3 --count 1024 --syncs 96
```
