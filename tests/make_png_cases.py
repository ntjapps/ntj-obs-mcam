#!/usr/bin/env python3
"""Writes PNG pictures, packed by zlib in every way it has, for tests/net_picture_test.cpp.

usage: make_png_cases.py <file>

The file: for each case, little endian, u32 kind (1 must be read, 0 must be refused, 2 either), width, height, size of
the PNG, the PNG, and for kind 1 the pixels it holds: red, green, blue, alpha, not multiplied.
"""
import random
import struct
import sys
import zlib

rnd = random.Random(7)


def chunk(kind, body):
    return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    return a if pa <= pb and pa <= pc else b if pb <= pc else c


def filtered(rows, bpp, choose):
    out = bytearray()
    above = bytes(len(rows[0]))
    for y, row in enumerate(rows):
        f = choose(y)
        out.append(f)
        for i, v in enumerate(row):
            a = row[i - bpp] if i >= bpp else 0
            b = above[i]
            c = above[i - bpp] if i >= bpp else 0
            out.append((v - (0, a, b, (a + b) // 2, paeth(a, b, c))[f]) & 255)
        above = row
    return bytes(out)


def pack(raw, level=6, strategy=zlib.Z_DEFAULT_STRATEGY, flush_every=0):
    z = zlib.compressobj(level, zlib.DEFLATED, 15, 9, strategy)
    if not flush_every:
        return z.compress(raw) + z.flush()
    out = b""
    for i in range(0, len(raw), flush_every):
        out += z.compress(raw[i:i + flush_every]) + z.flush(zlib.Z_FULL_FLUSH)
    return out + z.flush()


def words(w, h):
    """Like letters with a soft shadow on an empty ground."""
    rows = []
    for y in range(h):
        row = bytearray()
        for x in range(w):
            d = (x * 7 + y * 3) % 61
            if y % 24 < 4 or d > 40:
                row += b"\0\0\0\0"
            elif d > 30:
                row += bytes((0, 0, 0, (40 - d) * 20))
            else:
                row += bytes((255, 250, 240, 255 if d < 26 else 120))
        rows.append(bytes(row))
    return rows


def noise(w, h, bpp):
    return [bytes(rnd.randrange(256) for _ in range(w * bpp)) for _ in range(h)]


def png(w, h, packed, color=6, parts=1, extra=b"", tail=b""):
    step = max(1, -(-len(packed) // parts))
    idat = b"".join(chunk(b"IDAT", packed[i:i + step]) for i in range(0, len(packed), step))
    head = chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, color, 0, 0, 0))
    return b"\x89PNG\r\n\x1a\n" + head + extra + idat + tail + chunk(b"IEND", b"")


cases = []


def good(w, h, rows, bpp, data):
    pixels = b"".join(rows)
    if bpp == 3:
        pixels = b"".join(pixels[i:i + 3] + b"\xff" for i in range(0, len(pixels), 3))
    cases.append((1, w, h, data, pixels))


for strategy in (zlib.Z_DEFAULT_STRATEGY, zlib.Z_FILTERED, zlib.Z_HUFFMAN_ONLY, zlib.Z_RLE, zlib.Z_FIXED):
    for level in (0, 1, 6, 9):
        for w, h in ((1, 1), (3, 5), (200, 90)):
            rows = words(w, h)
            good(w, h, rows, 4, png(w, h, pack(filtered(rows, 4, lambda y: y % 5), level, strategy)))
for f in range(5):
    rows = noise(61, 40, 4)
    good(61, 40, rows, 4, png(61, 40, pack(filtered(rows, 4, lambda y: f)), parts=7))
    rows = noise(61, 40, 3)
    good(61, 40, rows, 3, png(61, 40, pack(filtered(rows, 3, lambda y: f)), color=2, parts=3))
rows = words(700, 400)
raw = filtered(rows, 4, lambda y: rnd.randrange(5))
good(700, 400, rows, 4, png(700, 400, pack(raw, 9), extra=chunk(b"tEXt", b"a\0b"), tail=chunk(b"tIME", bytes(7))))
good(700, 400, rows, 4, png(700, 400, pack(raw, 6, flush_every=5000), parts=40))
rows = [b"\0" * 4 * 1920] * 1080
good(1920, 1080, rows, 4, png(1920, 1080, pack(b"\0" * (1920 * 4 + 1) * 1080)))

# Damaged ones, with the check sums of the chunks made right again so that the damage reaches the unpacker.
rows = words(64, 48)
raw = filtered(rows, 4, lambda y: y % 5)
packed = pack(raw)
cases.append((0, 64, 48, png(64, 48, packed)[:-20], b""))
cases.append((0, 64, 47, png(64, 48, packed), b""))
cases.append((0, 64, 48, png(64, 48, pack(raw + b"\0")), b""))
cases.append((0, 64, 48, png(64, 48, pack(raw[:-1])), b""))
cases.append((0, 64, 48, png(64, 48, pack(b"\5" + raw[1:])), b""))
cases.append((0, 64, 48, png(64, 48, pack(b"\0" * 50_000_000)), b""))  # a bomb
for cut in range(0, len(packed), 7):
    cases.append((0 if cut < len(packed) - 6 else 2, 64, 48, png(64, 48, packed[:cut]), b""))
for source in (packed, pack(raw, 6, zlib.Z_FIXED), pack(raw, 0)):
    for _ in range(700):
        bad = bytearray(source)
        for _ in range(rnd.randrange(1, 4)):
            bad[rnd.randrange(2, len(bad))] ^= 1 << rnd.randrange(8)
        cases.append((2, 64, 48, png(64, 48, bytes(bad)), b""))

with open(sys.argv[1], "wb") as f:
    for kind, w, h, data, pixels in cases:
        f.write(struct.pack("<IIII", kind, w, h, len(data)) + data + pixels)
