# RFC 0038 · Reusing staging pages for hot overwrites and bursts

This changes the in-memory allocator and packed writeback in
[shoraFS staging](../../src/fs/staging.cpp). The scratch file is
still disposable. The file format, default mount options and
requirement for HDD durability at sync remain unchanged.

## Allocation and failure handling

The old FIFO kept fresh pages together until it wrapped. After many
random releases a single 64 KiB write could issue sixteen 4 KiB
scratch writes. The allocator now represents sixteen pages with a
16-bit free mask. It keeps separate stacks of fully free groups and
groups with holes. The last group can be short. Its missing bits
never become free. When a group becomes whole, swap the last partial
group into its stack position and update the moved group's index.
Both stacks reserve space at mount so returning a page cannot allocate.

A 64 KiB overwrite prefers a whole group, then takes its pages in
address order. Smaller writes fill holes first. If no whole group
remains, the request can still use scattered pages. Each contiguous
device write covers at most 64 KiB on staging areas of at least 1 MiB.
An unaligned request may reserve seventeen pages. The allocator
reserves all pages up front and returns them all on failure. The old
mapping stays visible until the replacement is ready. The aligned
direct I/O buffers only expose the checked transfer length.

When one dirty page replaces another at the same file offset, reuse
the existing map and queue nodes. Publish the new address and CRC
only after writing fresh space. Retain the original age so repeated
updates cannot indefinitely postpone writeback. The unmount counter
`fast_replacements` counts these successful updates, while `replaced`
includes all superseded bytes. `slot_writes` counts attempted scratch
device writes before any merging or splitting below shoraFS.

## Publishing a verified prefix

[Packed publication](0035-shorafs-pipeline.md#packing-separate-ranges)
can reach its 256 old-record limit before reaching the byte or range
limit on fragmented files. Stop at the last covered dirty page. Keep
the remaining pages dirty and leave clean gaps mapped to the old
data. If fewer than two ranges remain, use the ordinary drain.

When ordinary space is short, a volume of at least 20 zones can ask
the [existing allocator](0037-shorafs-reserve.md) to place the pack
if live bytes plus one zone and the whole pack fit. A collection turn
can change physical addresses. It preserves logical extent boundaries
under the filesystem lock. The splice uses the current extent map and
requires the new bytes to occupy one zone. The allocator still checks
the safety of every loan. A split plan falls back to ordinary draining.

[Staging tests](../../tests/fs/staging_test.cpp) exercise a short last
group, failures on replacement and on the second part of a split
request, shuffled reuse, fragmented maps, crash cuts and degraded
reopen. [Collection cuts](../../tests/fs/gc_test.cpp) interrupt a
packed drain that first evacuates a partially filled zone. They check
a retained gap, lost scratch and recovery with a missing member.
See the [four-HC620 measurements](../shorafs-concurrent.md).
