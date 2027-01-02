# Dirty page retention and write-back selection

[`dirty_set`](../include/tau/shora/fs/dirty_set.hpp) is an in-memory policy
used by [budgeted drain](rfcs/0047-durable-write-back-log.md#budgeted-drain-stage-4-subset)
in `logged_session` and the Format 3 `--write-log` mount. It stores page
identities and version information. It does no I/O. The interval API is
tested in memory. The mount has no durable dirty pins yet.

## Contract

Use one serialized instance per binding. Feed complete committed transactions
in increasing storage LSN order. Pages in one transaction can share an LSN.
Offsets are aligned byte offsets. The caller supplies millisecond timestamps
on a common clock. An overwrite keeps the first dirty time and replaces the
user and storage LSNs. A successful `carry` changes only the storage LSN.
A stale source LSN makes `carry` or `erase` return false. Supply the recorded
first dirty time when the original write predates replay. Use `restore`
for a copy whose source was consumed before replay.

Pin and unpin use half-open byte ranges rounded out to 4 KiB. Length
`UINT64_MAX` includes future growth. The sorted interval table coalesces
adjacent entries per inode. A failed split, quota check or page admission
leaves the old state intact. The default limit is 128 intervals. Set
`pinned_pages` from the copy budget at admission. By default only the
index capacity limits covered pages. Invalidate removed versions on
truncate and delete, and remove the victim's pins on delete.

Call `select` with the last LSN of the oldest segment or another proposed
whole-frame prefix, the occupied pages in the current stripe tail and both
pressure percentages. A zero result in `through` means wait. Otherwise
`write` and `carry` partition all current versions through that LSN. Both
lists can be empty when every version in the prefix is obsolete.
Readiness considers the entire index so a later batch or timeout can
start a carry-only turn.
Set `sweep` to advance even without a trigger. Bound a sweep by a fixed
target and stop there, so copies beyond it cannot circulate within the
same sweep. A prefix exceeding `prefix_pages` live pages fails as a unit.
Size that limit for at least one whole segment or propose a shorter cut.
`max_pages` can lower the ticket for one call. A forced drain with
this limit may end on a partial stripe.

* A close rewrite increments a saturating count. Each decay interval
  from the first dirty time halves the count, even under continuous
  writes. A user write evaluates promotion. A falling count alone
  never ends retention. Idle time or maximum age makes a hot page
  eligible even while it remains in the hot placement group.
* Wait for enough cold pages to finish the tail and reach `batch_pages`
  (capped at the ticket size). Both thresholds count the same backlog.
  A smaller turn budget must still cover the tail. The standalone
  default of one page leaves stripe fill in control. The log session
  [uses 64 pages and a 30 s deadline](shorafs-logged.md).
* A deadline or pressure can start a smaller batch. Use
  the greater of ring and reservation use. Cleaning starts at the high
  watermark and stops at or below the low one. At critical pressure,
  on explicit drain or with an uncertain clock all unpinned pages qualify.
* Fill a tail first, then take whole stripes up to the ticket limit.
  Allow a short pack on timeout, pressure or drain. Admit cold before
  hot and oldest first within each class. Output each class in inode
  and offset order. Copy pins, deferred hot pages and any excess in LSN
  order. A page superseded beyond the cut needs no copy.

For a grouped trial, `wide` allows a partial last stripe. A page with
one rewrite counts toward the batch even when marked hot. Keep active
pages with at least two rewrites until the promotion interval has passed
since their last write. A hot set alone still has its idle and absolute
deadlines. Pins override both wide selection and forced drain.

Selection updates only the pressure latch. The caller must serialize pin
changes with outstanding placements, recheck versions and pins, verify
payloads and commit copies and other dependencies before submitting the
HDD prefix. Retire placed versions only after durable HDD publication.
The returned cut grants no permission to reuse log space. Recovery,
reservation accounting, media ordering and the durable reuse floor belong
to the log and filesystem.

## Cost

The index reserves one array of slots and reuses freed slots. An AVL tree
by inode and offset holds subtree counts and the earliest deadline. A
linked list through the same slots orders current LSNs. No rewrite history
accumulates. For N pages and P intervals, page operations take O(log N +
log(P + 1)). Range edits and readiness take O((P + 1) log N) or less by
combining summaries between pins. Without pins readiness reads the root.
A turn additionally visits S live pages in the prefix and takes
O(S log(P + 1) + S log(S + 1)) time and O(S) temporary space. The default
prefix bound is 2,048 pages.

One x86-64 Linux release run per size on a shared machine gave the
following elapsed nanoseconds per operation, rounded to whole nanoseconds.
The glibc `mallinfo2` heap delta after insertion was 96,002,256 bytes at
one million pages and 1,536,004,304 bytes at 16 million, about 96 bytes per
page in both cases. This excludes payloads and selection scratch space.

| Operation | 1 million pages | 16 million pages |
|---|---:|---:|
| Sequential insert | 293 | 566 |
| Random lookup | 2,314 | 4,583 |
| Select the first 256 pages | 5,155 | 3,305 |
| Pin and unpin the file | 260 | 209 |
| Idle selection with all pages pinned | 119 | 143 |
| Sequential carry | 166 | 179 |
| Random overwrite | 3,231 | 6,419 |
| Sequential lookup and erase | 325 | 469 |

Insertion fills the index. Selection and pin tests repeat the same
operation 10,000 times. Other rows sample one million operations each.
Random timings include key generation. The erase pass starts full and
shrinks the index. Scheduling and cache effects are included.

## Simulation

The [simulator](../benchmarks/shorafs-dirty-set.cpp) generates 65,536
one-page writes at one per millisecond. Each policy sees the same keys
(MT19937-64, seed 47). Uniform selects from 65,536 pages of one file.
Zipf selects from 8,192 pages with weights proportional to 1/rank.
Rewrite cycles through 16 pages. Create uses a fresh inode per write.
Mixed chooses a random page of a 16-page journal with probability 1/2,
a new file with probability 1/4 and a uniform overwrite with probability
1/4. No files are pinned.

Immediate drains after each request. Age and hot service the oldest
segment up to the current head once per 128 writes. They share stripe
batching, deadlines for ordinary pages, pressure and ticket limits.
Only hot enables promotion. All runs charge a final drain. One nonempty
pack counts as one HDD append command. HDD bytes count 4 KiB images.
The model excludes metadata, parity, GC, device splitting and latency.

Charge 8 KiB per single-page frame including alignment on one log leg.
The 32 MiB ring has 16 segments of 256 frames each. One quarter of the
ring is the reference capacity for dirty page reservations. Ring use
counts frames from the start of the oldest unreleased segment through
the head, including obsolete records and carried copies. Sample the
mean after each user append before service. The peak also samples copies
before releasing the source segment. Segment headers, commit blocks and
mirroring are excluded.

Both default runs produced identical counts. Log bytes include the
carry column. Ring columns are in bytes. The last column gives the
maximum number of distinct dirty pages.

| Trace | Policy | HDD bytes | Commands | Log bytes | Carry bytes | Mean ring | Peak ring | Peak pages |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| uniform | immediate | 268,435,456 | 65,536 | 536,870,912 | 0 | 1,052,672 | 2,097,152 | 1 |
| uniform | age | 268,013,568 | 455 | 599,146,496 | 62,275,584 | 1,685,504 | 3,399,680 | 287 |
| uniform | hot | 267,788,288 | 425 | 817,135,616 | 280,264,704 | 1,996,672 | 4,096,000 | 371 |
| zipf | immediate | 268,435,456 | 65,536 | 536,870,912 | 0 | 1,052,672 | 2,097,152 | 1 |
| zipf | age | 173,383,680 | 439 | 604,102,656 | 67,231,744 | 1,658,240 | 3,399,680 | 200 |
| zipf | hot | 89,346,048 | 512 | 1,067,622,400 | 530,751,488 | 7,067,408 | 11,206,656 | 875 |
| rewrite | immediate | 268,435,456 | 65,536 | 536,870,912 | 0 | 1,052,672 | 2,097,152 | 1 |
| rewrite | age | 4,259,840 | 65 | 536,870,912 | 0 | 4,694,016 | 9,437,184 | 16 |
| rewrite | hot | 65,536 | 1 | 536,870,912 | 0 | 19,566,592 | 24,117,248 | 16 |
| create | immediate | 268,435,456 | 65,536 | 536,870,912 | 0 | 1,052,672 | 2,097,152 | 1 |
| create | age | 268,435,456 | 512 | 536,870,912 | 0 | 1,052,672 | 2,097,152 | 128 |
| create | hot | 268,435,456 | 512 | 536,870,912 | 0 | 1,052,672 | 2,097,152 | 128 |
| mixed | immediate | 268,435,456 | 65,536 | 536,870,912 | 0 | 1,052,672 | 2,097,152 | 1 |
| mixed | age | 151,990,272 | 417 | 600,875,008 | 64,004,096 | 1,714,480 | 3,399,680 | 186 |
| mixed | hot | 133,926,912 | 387 | 639,852,544 | 102,981,632 | 1,810,000 | 3,522,560 | 191 |

## Standalone simulation policy

For a rewrite-heavy workload start with promotion on the second write
within 10 s, a 60 s decay interval, 60 s idle and a 30 min first-dirty
limit. The circular trace placed the final 16 pages in one command with
no carried copies. It used a peak of 23 MiB of ring space. The mixed
trace saved 18,063,360 HDD bytes and 30 commands over age alone at the
cost of 38,977,536 extra log bytes.

For independent uniform writes use age batching. Retention saved only
225,280 HDD bytes for 217,989,120 more log bytes. For new files batching
alone gave the entire command reduction. This simulation used a 1 s
cold timeout or a ready stripe, with 32 pages per stripe and a 256-page
ticket. Servicing every 32 writes instead of 128
raised the create count from 512 to 2,048 commands.

On Zipf, hot retention saved 84,037,632 HDD bytes but raised commands
from 439 to 512 and added 463,519,744 log bytes. With limited copy
bandwidth try `--promote-rewrites 2` (third write). Zipf then used 122,736,640 HDD
bytes, 451 commands and 401,031,168 carry bytes. Uniform matched age,
and the circular trace still needed one command. Reducing the idle
limit to 1 s alone gave 127,909,888 HDD bytes and 295,591,936 carry
bytes on Zipf.

The simulated watermarks were 70% start, 50% stop and 85% critical.
These traces omit native checkpoint costs. See the
[logged session measurements](shorafs-logged.md) for its defaults.

## Reproduction

Enable `--benchmarks=y` in the release configuration and build
`xmake build -P . -j 3 shora_fs_dirty_set`. Run `shora_fs_dirty_set --scale 16000000`
for heap and operation timings. Run `shora_fs_dirty_set` for deterministic
CSV and `shora_tests 'shoraFS dirty set'` for boundary tests and the
randomized scan model.

The benchmark accepts integer overrides for `--batch-ms`, `--promote-ms`,
`--promote-rewrites`, `--decay-ms`, `--idle-ms`, `--max-age-ms`, `--low`,
`--high`, `--critical`, `--stripe-pages`, `--ticket-pages` and
`--service-writes`. The library takes geometry, limits and thresholds
in `dirty_set::policy`. The worker supplies the service cadence.
