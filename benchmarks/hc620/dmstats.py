"""Read-only validation of the four-HC620 dm-zoned baseline telemetry."""
import re

from media import require


def zoned(line, *, fresh=False):
    match = re.fullmatch(r"0 (\d+) zoned 52156 zones 0/0 cache (\d+)/520 random (\d+)/51616 sequential",
                         line.strip())
    require(match, "unexpected dm-zoned status")
    length, conventional, sequential = map(int, match.groups())
    require(length >= 40 * 2097152 and conventional <= 520 and sequential <= 51616,
            "invalid dm-zoned capacity")
    if fresh:
        require((conventional, sequential) == (520, 51616), "dm-zoned buffer generation is not fresh")
    return dict(sectors=length, free_random=conventional, free_sequential=sequential)


def cache(line, *, fresh=False):
    fields = line.split()
    require(len(fields) >= 23 and fields[:4] == ["0", "125829120", "cache", "8"]
            and fields[5] == "128" and fields[14:] == ["1", "writethrough", "2", "migration_threshold",
                                                     "2048", "smq", "0", "rw", "-"],
            "unexpected cache mode, size or health")
    used_meta, total_meta = map(int, fields[4].split("/"))
    used, total = map(int, fields[6].split("/"))
    require(0 <= used_meta <= total_meta == 16384 and 0 <= used <= total == 131072,
            "unexpected cache geometry")
    keys = ("read_hits", "read_misses", "write_hits", "write_misses", "demotions", "promotions", "dirty")
    result = dict(zip(keys, map(int, fields[7:14]), strict=True))
    require(min(result.values()) >= 0 and result["dirty"] == 0, "invalid writethrough cache counters")
    result.update(used=used, metadata_used=used_meta)
    if fresh:
        check_new_cache(result)
    return result


def check_new_cache(state):
    """After clearing metadata, udev may have probed the new device before mkfs."""
    require(state["write_hits"] == state["write_misses"] == state["demotions"] == state["dirty"] == 0
            and 0 <= state["used"] == state["promotions"] <= state["read_misses"]
            and state["read_hits"] + state["read_misses"] <= 128,
            "unexpected activity on new cache")
