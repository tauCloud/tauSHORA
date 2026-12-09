#!/usr/bin/env python3
"""Independent encoder for the RFC 0023 journal golden vectors (tests/meta/journal_format_test.cpp).

    python3 tests/meta/journal_vectors.py

Written from the tables of RFC 0023 sections 4.2, 4.2.1 and 4.3, without the C++ codec, so that the
golden vectors check the C++ layout instead of echoing it. Prints the header hex, the payload hex and
the CRC32C of the padded 4 KiB group; the test embeds those three values.
"""

import struct

CASTAGNOLI = 0x82F63B78
TABLE = []
for i in range(256):
    v = i
    for _ in range(8):
        v = (v >> 1) ^ (CASTAGNOLI if v & 1 else 0)
    TABLE.append(v)


def crc32c(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc = (crc >> 8) ^ TABLE[(crc ^ byte) & 0xFF]
    return crc ^ 0xFFFFFFFF


def entry(kind, body):
    """u8 type, u8 flags, u16 reserved, u32 body_bytes, then the body."""
    return struct.pack("<BBHI", kind, 0, 0, len(body)) + body


def zone_delta():
    tail = b"abcd"
    sums = (0x11111111, 0x22222222, 0x33333333)  # (sealed_after - sealed_before) * width = 1 * 3
    body = struct.pack("<IQQBIIII", 5, 2, 2, 4, 9, 10, 11, 3)  # zone, generations, state, band, sealed, width
    body += struct.pack("<3I", *sums)
    body += struct.pack("<IIII", 0, len(tail), len(tail), crc32c(tail))  # offset, patch, length, CRC
    return entry(1, body + tail)


def index_delta():
    present = struct.pack("<QB", 7, 1) + bytes(0xA0 + i for i in range(32))
    absent = struct.pack("<QB", 9, 0) + bytes(32)
    body = struct.pack("<HI", 1, 2) + present + absent  # index_slot, change_count, changes
    body += struct.pack("<IIH", 16, 0x01020304, 1)  # context length and CRC, patch_count
    body += struct.pack("<II", 4, 2) + b"\xee\xff"  # patch {offset, length, bytes}
    return entry(2, body)


def main():
    assert crc32c(b"123456789") == 0xE3069283  # the CRC32C check value
    payload = zone_delta() + index_delta()
    incarnation = bytes(range(16))
    header = struct.pack("<QHHI", 0x31304C4E524A5354, 1, 1, 0)  # magic, format, flags txn_end, CRC slot
    header += incarnation
    header += struct.pack("<QQQQQ", 7, 42, 39, 40, 3)  # epoch, lsn, prev_on_member, durable_through, membership
    header += struct.pack("<III", len(payload), crc32c(payload), 2)  # payload bytes and CRC, entry_count
    header += struct.pack("<BBBBQ", 1, 0, 2, 0, 0)  # slot, replica, replica count, reserved
    assert len(header) == 96
    header = header[:12] + struct.pack("<I", crc32c(header)) + header[16:]
    group = header + payload
    group += bytes(-len(group) % 4096)
    print("header ", header.hex())
    print("payload", payload.hex())
    print(f"group_crc 0x{crc32c(group):08x}")


if __name__ == "__main__":
    main()
