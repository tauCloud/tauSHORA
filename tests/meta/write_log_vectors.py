#!/usr/bin/env python3
"""Independent RFC 0047 v5 images for write_log_test.cpp. Print SHA-256 of every byte."""

import hashlib
from struct import pack, unpack_from

from journal_vectors import crc32c

BLOCK = 4096
SEGMENT = 3 * BLOCK
EPOCH = pack("<16s", b"\4")


def sha(data):
    return hashlib.sha256(data).digest()


def checksum(data):
    data += b"\x80" + bytes(15 - len(data) % 16)
    result = b""
    for low in (0x87, 0x425):
        state = 1
        for i in range(0, len(data), 16):
            state = (state << 128) ^ int.from_bytes(data[i:i+16], "little")
            while state.bit_length() > 128:
                state ^= ((1 << 128) | low) << (state.bit_length() - 129)
        result += state.to_bytes(16, "little")
    return result


def seal(data, length=BLOCK):
    assert len(data) <= length - 4
    data = data.ljust(length, b"\0")
    return data[:-4] + pack("<I", crc32c(data))


def frame(before, segment, offset, op, body, count, size, pad=b""):
    lsn = before[0] + 1
    prefix = pad + seal(b"TSWBSEG1" + EPOCH + pack("<QQQ", segment, segment, lsn) + before[2])
    start = segment * SEGMENT + offset
    header = b"TSWBTXN1" + pack("<III", 5, op, 0) + EPOCH + pack("<QQQ", segment, start, lsn)
    header += before[2] + pack("<III", len(body), size, count)
    data = (seal(header, 128) + body).ljust(size - 52, b"\0")
    data += pack("<IQ", size, lsn) + b"TSWBEND1"
    headers = b""
    pos = 0
    for _ in range(count):
        kind, length = unpack_from("<II", body, pos)
        if kind == 1:
            headers += body[pos:pos + 8] + pack("<I", crc32c(body[pos + 8:pos + 8 + length]))
        else:
            headers += body[pos:pos + 44]
        pos += 8 + length
    assert pos == len(body)
    chain = checksum(data[:128] + headers)
    return prefix + data + chain, (lsn, start + size, chain)


def images(legs):
    fixed = b"TSWBLOG1" + pack("<II16s16s16s", 5, BLOCK, b"\1", b"\2", b"\3") + EPOCH
    fixed += pack("<32sQIII", b"\5", 2, SEGMENT, legs, 3) + b"vol"
    zero = (0, 0, checksum(fixed))
    a, one = frame(zero, 0, BLOCK, 3, pack("<II", 1, 3) + b"foo", 1, BLOCK)
    page = b"\x5a" * BLOCK
    body = pack("<II", 1, 3) + b"bar" + pack("<IIQQQQI", 2, 36 + BLOCK, 7, 4096, 2, 19, crc32c(page)) + page
    pad = seal(b"TSWBPAD1" + pack("<I", BLOCK))
    b, two = frame(one, 1, BLOCK, 1, body, 2, 2 * BLOCK, pad)
    previous = bytes(32)
    for gen, last, floor, header, ring in [
        (1, zero, zero, bytes(32), bytes(2 * SEGMENT)),
        (2, two, zero, bytes(32), a + b),
        (3, two, one, checksum(a[:BLOCK]), a + b),
    ]:
        common = fixed + pack("<Q32s", gen, previous) + pack("<QQ32sQQ32s", *last, *floor) + header
        previous = checksum(common)
        common = fixed.ljust(BLOCK - 512, b"\0") + common[len(fixed):]
        common = common.ljust(BLOCK - 28, b"\0")
        for leg in range(legs):
            heads = b"".join(seal(common + pack("<II16s", i, leg, bytes([6 + leg]))) for i in (0, 1))
            print(legs, gen, leg, sha(heads + ring).hex())


if __name__ == "__main__":
    images(1)
    images(2)
