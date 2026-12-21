"""RFC 0024 capacity and crash-replay prototype. No block device access."""
from collections import OrderedDict
import json
import math
import struct
import time
import zlib

MIB = 1 << 20
PAGE = 4096
ZONES = 51632
ACTIVE = 128
ROWS = 63
CACHE = 32
LOG_BYTES = 64 * MIB
DIRTY = 16384
LAYOUTS = {"raid0": 4, "raid10": 2, "raid5": 3, "raid6": 2}
ROW = struct.Struct("<4I4Q16x")  # placement, generation, durable WP, job cursor, owner
HEADER = struct.Struct("<IQI48x")
assert HEADER.size + ROW.size * ROWS == PAGE


def pages(keys):
    total = 0
    while keys > 1:
        keys = (keys + 63) // 64
        total += keys
    return max(1, total)


class Table:
    """Immutable page images, an atomic root choice and a bounded decoded LRU."""
    def __init__(self, media, root):
        self.media = media
        self.root = root
        self.cache = OrderedDict()
        self.reads = self.peak = 0

    def read(self, zone):
        if not 0 <= zone < ZONES:
            raise ValueError("invalid zone")
        index, slot = divmod(zone, ROWS)
        if index not in self.cache:
            generation, crc = self.root[index]
            data = self.media[index, generation]
            self.reads += 1
            if (len(data) != PAGE or zlib.crc32(data) != crc or
                    HEADER.unpack_from(data) != (index, generation, ROWS)):
                raise ValueError("damaged or stale zone page")
            if len(self.cache) == CACHE:
                self.cache.popitem(last=False)
            self.cache[index] = data
            self.peak = max(self.peak, len(self.cache))
        self.cache.move_to_end(index)
        return ROW.unpack_from(self.cache[index], HEADER.size + ROW.size * slot)

    def stage(self, changes, generation):
        root, dirty = dict(self.root), {}
        for zone, row in changes.items():
            index, slot = divmod(zone, ROWS)
            if not 0 <= zone < ZONES or not 0 <= row[5] <= 65536 or not 0 <= row[6] <= row[5]:
                raise ValueError("invalid write pointer or job")
            if index not in dirty:
                if index in self.root:
                    self.read(zone)
                    if generation <= self.root[index][0]:
                        raise ValueError("generation must advance")
                    dirty[index] = bytearray(self.cache[index])
                else:
                    dirty[index] = bytearray(PAGE)
                HEADER.pack_into(dirty[index], 0, index, generation, ROWS)
            ROW.pack_into(dirty[index], HEADER.size + ROW.size * slot, *row)
        for index, data in dirty.items():
            self.media[index, generation] = bytes(data)
            root[index] = generation, zlib.crc32(data)
        return root


def budget(width):
    # Four physical zones per drive held out for rotation and repair.
    usable = ZONES - 4
    stripes = usable * 4096
    blocks = usable * width * 65536
    zone_bytes = math.ceil(ZONES / ROWS) * PAGE
    checksums = pages(stripes) * PAGE
    translated = pages(blocks) * PAGE
    # COW reserve for two generations of the small tables, shared page
    # overlay, checkpoint and tails, and dual 64 MiB journal segments.
    fixed = 2 * zone_bytes + DIRTY * PAGE + 256 * MIB + 2 * LOG_BYTES
    # Profile for a single array, independent of index count.
    pools = dict(zone_pages=CACHE * PAGE, directory=64*1024, active=ACTIVE*4*65536,
                 overlay=DIRTY*5120, staging=DIRTY*5120, indexes=128*MIB,
                 stripe_cache=1024*MIB, reads=256*MIB, writes=256*MIB, files=64*MIB,
                 replay=LOG_BYTES, scratch=32*MIB)
    return dict(logical_tib=blocks*PAGE/(1 << 40), zone_pages=zone_bytes//PAGE,
                checksum_mib=round(checksums/MIB, 2), block_map_mib=round(translated/MIB, 2),
                native_cmr_mib=math.ceil((fixed+checksums)/MIB),
                translated_cmr_fits=fixed+checksums+translated <= 131*1024*MIB,
                pools=pools, memory_mib=round(sum(pools.values())/MIB, 2))


def exercise():
    disk = {}
    rows = {i: (i, i, i, i, 1, 0, 0, 1) for i in range(ZONES)}
    first = Table(disk, {}).stage(rows, 1)
    active = [(n*397+17) % (ZONES-4) for n in range(ACTIVE)]
    delta = {i: (i, i, i, i, 2, 4096, 3072, 1) for i in active}
    second = Table(disk, first).stage(delta, 2)
    # Last page out, certificate absent. Restart from the first root.
    old = Table(disk, first)
    if any(old.read(i) != rows[i] for i in active):
        raise AssertionError("unpublished changes escaped")
    start = time.perf_counter_ns()
    recovered = Table(disk, second)
    for i in active:
        if recovered.read(i) != delta[i]:
            raise AssertionError("stale progress")
    elapsed = time.perf_counter_ns()-start
    cold = recovered.reads
    for i in range(ZONES):
        if recovered.read(i) != delta.get(i, rows[i]):
            raise AssertionError("wrong map")
    return dict(cold_pages=cold, peak_pages=recovered.peak, model_cpu_ns=elapsed,
                zones=ZONES, verified=ZONES)


def replay_cost(dirty_bytes, pages_read, seek_ms=12, mib_s=150):
    if not (0 <= dirty_bytes <= LOG_BYTES and 0 <= pages_read <= ACTIVE and mib_s > 0 and seek_ms >= 0):
        raise ValueError("outside recovery profile")
    size = 65536 + dirty_bytes + pages_read*PAGE
    return dict(bytes_per_copy=size, estimated_seconds=round((pages_read+2)*seek_ms/1000 + size/(mib_s*MIB), 4))


if __name__ == "__main__":
    probe = exercise()
    print(json.dumps(dict(probe=probe, layouts={k: budget(v) for k,v in LAYOUTS.items()},
                          recovery=replay_cost(LOG_BYTES, ACTIVE)), indent=2))
