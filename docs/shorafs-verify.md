# Cold Format 3 file verification

Enable the optional `shorafs_verify` target with `xmake f --shorafs_verify=y` and build with `xmake -b shorafs_verify`. Only this tool links system OpenSSL libcrypto. The library, normal read-only mount and ordinary fsck keep their existing dependencies and entry points.

Prepare an independent ordinary file that reflects the intended contents after all acknowledged overwrites. Compute the expected value from that file, then run the volume check after shutting down all writers and closing the old array. Supply every member, with `--linux` only for previously authorized host-managed block devices. All members are opened read-only.

```sh
shorafs_verify plain expected.bin
shorafs_verify --expect "$EXPECTED" volume vol /dir/data member0 member1 member2 member3
python3 scripts/check_shorafs_verify.py /path/to/shorafs_verify --against expected.bin --volume vol /dir/data member0 member1 member2 member3
```

Use the 64 lowercase hexadecimal characters from the first command's `sha256_tree` field as `EXPECTED`. The exit status is 0 for a matching digest or a completed computation without an expected value, 1 for a mismatch and 2 for an error. A computation without an independent reference gives a fingerprint only.

## Digest definition

`shoraFS-4K-v1` uses a two-level SHA-256 tree. Divide the logical file into 4096-byte pages starting at offset zero. Hash each page once with SHA-256. Holes are zeros. The final page ends exactly at EOF. An empty file has zero leaves. The root is SHA-256 of the following concatenation in order.

1. The ASCII bytes `shoraFS-4K-v1` and one LF byte.
2. The unsigned 64-bit little-endian file size in bytes.
3. All 32-byte binary leaf digests in increasing logical page order.

Length and sequence bind the page positions. Inode number, names, physical allocation, metadata and timing are excluded. A conventional whole-file sha256sum uses a different encoding. The Python checker independently implements this definition using hashlib and tests swapped blocks and truncation.

## Mounted sample

Every successful computation also prints `sample_sha256`. After the workload has stopped, sync the file and keep writers stopped. Take the mounted-file sample with `sample_sha256(path)` from the Python checker before shutting down the mount. The sampler requests at most 256 pages, totalling at most 1 MiB of logical reads. Filesystem read-ahead and checksum verification can increase physical traffic.

For a file of `size` bytes let `pages = (size + 4095) // 4096`. Start SHA-256 with ASCII `shoraFS-sample-v1`, a single LF and the unsigned 64-bit little-endian file size. For a nonempty file append the 32-byte leaf hashes for page indices `i * (pages - 1) // 255` in order for `i` from 0 through 255, preserving duplicates. Empty files append no leaves. The cold tool uses hashes already computed during its full read. Compare this value directly with the mounted sample. The `--expect` option continues to accept only the full tree digest.

A sample comparison checks the selected pages and the length. It cannot prove that unsampled pages match an earlier state. The cold check still verifies all live extents against their recorded checksums and reports the full digest.

## Read order and boundaries

The static `shora_fs::verify_file` acquires the volume lease on a complete, healthy read-only array without active maintenance or acknowledged journal loss. It reuses the Format 3 structural scan and rejects any planned correction. Every live extent on the volume participates, even those in other files. The scan retains CRC32C intervals delimited by the stored 64 KiB cumulative checkpoints and the final extent CRC. A migrated run without intermediate checkpoints is checked as a whole. Each interval is tied to its inode, logical offset and validated volume LBA. Zone generation, physical bounds and overlapping claims are checked before reading.

The plan orders intervals by physical band and LBA. Reads never leave their volume zone. They coalesce into windows of at most 8 MiB, with gaps of at most 64 KiB and extra volume bytes capped at 25% of the live bytes in each window. Every interval continues its predecessor's CRC. The first starts at zero and the final one must reach the stored whole-extent CRC. Only selected-file bytes are passed to the sink, which must discard intermediate output on any failure. Reconstructed shards observed by the read path cause failure. Unselected RAID replicas, obsolete media and every journal copy require a separate physical audit.

The default and maximum read-plan budget is 384 MiB, including the volume band list. The target file is limited to 32 GiB, requiring at most 256 MiB of leaf digests and a 1 MiB presence bitmap. Ordinary filesystem metadata, RAID caches, I/O buffers and the OpenSSL implementation use additional memory. Exceeding the plan budget stops the operation. No partial digest is returned.

`logical_jumps` and `ordered_jumps` count band changes, backwards steps and forward gaps over 64 KiB before and after sorting. They estimate locality of the data plan. Actual seek counts and elapsed times also depend on metadata traversal, parity, mirror selection and I/O scheduling. A cold process reopen does not evict host page cache.

## One cold verification

The volume command opens each member once, assembles once, holds one volume lease and checks every live extent during the same read-only session. It does not mount FUSE or open the Optane tier. A separate physical scrub adds its own pass. If an acceptance test requires a successful FUSE mount, perform and report that check separately.

An independent expected file avoids a second logical read from the HDD array. Running `plain` on the original mounted payload before shutdown can also supply a pre-shutdown reference, but reads all logical bytes through that mount. Such a comparison checks consistency across shutdown only. A second digest of the same recovered state cannot establish pre-shutdown correctness.

`assembly_ms` includes member open, native recovery and journal replay. `metadata_ms` includes the filesystem scan, path lookup and sorting. `payload_ms` includes digest buffer allocation, ordered reads and leaf hashes. `elapsed_ms` also includes closing the array and finalizing the digest. Times are wall-clock milliseconds rounded down. `index_used_pages` is the selected filesystem index's allocated page count. `index_recovery_reads` and `index_check_reads` are page read counters during assembly and the subsequent filesystem scan. Page counters do not measure physical disk I/O requests.

For a 32 GiB file, prepare enough metadata for the intended fragmentation. The verification plan covers every live file on the volume, and other files can exhaust the budget even when the selected file fits. The worst-case 8,388,608 single-page intervals in the selected file use 320 MiB on a 64-bit build with 40-byte descriptors. Memory for the decoded metadata trees and the journal is separate.

## Index cache at assembly

Pass `--index-cache-pages N` before `volume`. Values range from 1 to 65536, with a default of 64 per tree. The option sets the ceiling for the selected `fs/<volume>` index and the native checksum index before either recovery walk. The initial reachable-page scan still runs. Retaining verified pages can eliminate repeated metadata reads when traversing the filesystem tree.

For a 32 GiB workload, start with 8192 pages. Try 16384 for more fragmented data when the host has room. Compare `index_used_pages` and `index_check_reads` to the ceiling. A larger limit can retain more decoded nodes in both trees. Their heap footprint exceeds their on-disk size. This setting does not change arena capacity, read-plan capacity or the digest.

```sh
shorafs_verify --index-cache-pages 8192 --expect "$EXPECTED" volume vol /dir/data member0 member1 member2 member3
```

The optional Python regression with `--volume` intentionally runs several independent process launches to test cache limits on simulated members. Each volume command performs a single assembly.
