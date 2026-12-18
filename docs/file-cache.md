# Caching hot files and selected ranges

[`tau::shora::file_cache`](../include/tau/shora/cache/file_cache.hpp) is a thread-safe,
process-local RAM read cache. Applications opt in by routing reads through `read()`.
One cache serves one namespace of file IDs. Use one instance per filesystem or assign IDs
that are unique across sources.

## Example

This example reads a stable file of at least 8 KiB. The caller has obtained read access,
owns the mapping from file IDs to snapshots and prevents changes to the file during the example.
It can supply the same callback from a verified extent reader.

```cpp
#include <tau/shora/cache/file_cache.hpp>
#include <fstream>

using namespace tau::shora;

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        return 1;
    }
    std::ifstream input(argv[1], std::ios::binary | std::ios::ate);
    if (!input || input.tellg() < 8192)
    {
        return 1;
    }
    file_cache cache(64_MiB);
    file_cache::file selected{
        .id = 42,
        .version = 1,
        .size = static_cast<std::uint64_t>(input.tellg()),
        .read_at = [&](std::uint64_t at, std::size_t length)
        {
            byte_buffer bytes(length);
            input.seekg(static_cast<std::streamoff>(at));
            input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(length));
            bytes.resize(static_cast<std::size_t>(input.gcount()));
            return bytes;
        }
    };

    cache.pin(selected, 0, 4_KiB);       // retain the header
    cache.prefetch(selected, 4_KiB, 4096); // warm a second, evictable page
    auto data = cache.read(selected, 32, 128);
    cache.unpin(selected);               // allow eviction
    if (selected.size <= cache.stats().capacity_bytes)
    {
        cache.pin(selected);             // select the whole file
    }
    cache.invalidate(selected.id);       // release this file, including all pins
    return data.size() == 128 ? 0 : 1;
}
```

Link this C++20 program with `tau_shora` and pthread. A library built with `--uring=y`
also links liburing. The example uses a single stream on one thread. With concurrent
callers, use a thread-safe reader such as positional reads against a stable open file.

## Admission and limits

| Operation | Behaviour |
|---|---|
| `file_cache(bytes)` | Budgets whole 4 KiB slots, rounding down. Zero slots disables storage. Pass `false` as the second argument for manual selection only. |
| `read(file, offset, length)` | Returns exactly the requested bytes. A cold page leaves a history key. A second touch while that key remains admits the page. Later hits use RAM. A single scan leaves the resident set intact. |
| `prefetch(file)` | Loads the whole selection synchronously into the evictable LRU. Existing pins stay pinned. |
| `pin(file)` | Loads and retains the selection. Repeating an overlapping pin has no extra charge. Pins share the same capacity with automatic admissions. |
| `unpin(file)` | Makes matching pages evictable. One call releases overlapping pins. A delayed unpin of an older version cannot release newer pins. |
| `invalidate(id)` and `clear()` | Discard one file or all files, including history and pins. Counters remain cumulative. |
| `stats()` | Reports capacity, resident and pinned bytes in full slots, history keys and demand page hits, misses, automatic promotions and LRU evictions. |

Prefetch, pin and unpin accept an optional offset and byte length. Omit the length to select
through EOF. A range covers every page it touches. Empty ranges are valid, including at EOF.
Out-of-bounds requests fail with `errc::bounds`. A selection that cannot coexist with existing
pins fails with `errc::no_space`. Demand reads still reach the source when all slots are pinned.
The history holds at most one key per capacity slot. Account separately for metadata, returned
buffers, outstanding reads and temporary data during a manual fill, which can reach one cache
capacity per concurrent selection.

### Example read trace

Use a 1 MiB budget and read a hot 1 MiB range eight times, one 4 KiB page per request
in the same shuffled order. After pass four, read a disjoint 8 MiB range once. All
three modes return the same 16 MiB. Counting bytes returned by `read_at`, including
any warm-up, gives these results on a regular file.

| Mode | Bytes from the reader | Demand page hits | Evictions |
|---|---:|---:|---:|
| Zero capacity | 16 MiB | 0 | 0 |
| Automatic | 10 MiB | 1,536 | 0 |
| Pin the hot range before pass one | 9 MiB | 2,048 | 0 |

Automatic admission loads the hot set twice. Pinning loads it once. The single scan
leaves the hot pages resident in both cases. These counts measure callback traffic.
The operating system and storage layers may cache or combine reads independently.

## Consistency and failure

- Authorise each request before lookup. Identify immutable bytes by `(id, version)`. Increase
  the version on overwrite, append, truncate or ID reuse. A rename preserving content and
  identity can keep its version. Invalidate on deletion and clear the cache before reusing a
  namespace after reassembly. A path or a coarse timestamp alone cannot identify the snapshot.
- Bind `read_at` to the specified version for the full request. It runs outside the cache
  mutex, reads complete pages clipped at EOF, and may combine contiguous misses up to 1 MiB.
  Return exactly the requested verified bytes or throw. A length mismatch raises `errc::io`.
  A failed backing read cannot partially pin a selection.
- A newer version retires old pages and pins. An in-flight read can finish on its original
  snapshot. A retired fill cannot repopulate the cache. A manual fill invalidated during I/O
  reports `errc::unavailable`. Pinning affects eviction only. It never substitutes for FLUSH,
  FUA or a future filesystem fsync.

The native stripe cache and the [translated-record cache](rfcs/0014-disposable-block-record-cache.md)
operate below file identity. A ublk export does not see the paths of XFS or Btrfs files. Mounted
shoraFS integration and a possible SSD tier are tracked in the [roadmap](roadmap.md).
[Tests](../tests/cache/file_cache_test.cpp) cover regular files, native reads, pressure and invalidation.
