#!/usr/bin/env python3
"""Generate ICO samples and the B,G,R,A bytes each decodes to (<name>.bgra).

  ico_png_multi    16, 32 and 48 pixel PNG compressed entries (what current
                   tools write); the 48 pixel one is decoded
  ico_bmp4_mask    a 4 bit palette entry, 13 pixels wide (row padding), with
                   an AND mask
  ico_bmp24_mask   a 24 bit entry, 7 pixels wide, with an AND mask

Regenerate with

    python3 tests/gen_ico_samples.py

Requires Pillow for the PNG entries.
"""

import io
import os
import random
import struct

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
random.seed(11)


def save(name, data, bgra):
    with open(os.path.join(DATA, name + ".ico"), "wb") as f:
        f.write(data)
    with open(os.path.join(DATA, name + ".bgra"), "wb") as f:
        f.write(bytes(bgra))
    print(f"{name}: {len(data)} bytes")


def png_multi():
    src = Image.new("RGBA", (48, 48))
    px = src.load()
    for y in range(48):
        for x in range(48):
            px[x, y] = (x * 5, y * 5, (x * y) % 256, 255 if (x + y) % 7 else x * 5)
    buf = io.BytesIO()
    src.save(buf, "ICO", sizes=[(16, 16), (32, 32), (48, 48)])
    ref = Image.open(io.BytesIO(buf.getvalue()))
    ref.size = (48, 48)
    bgra = bytearray()
    for r, g, b, a in ref.convert("RGBA").getdata():
        bgra += bytes((b, g, r, a))
    save("ico_png_multi", buf.getvalue(), bgra)


def bmp_entry(name, bits, w, h):
    ncol = 1 << bits if bits <= 8 else 0
    pal = [tuple(random.randrange(256) for _ in range(3)) for _ in range(ncol)]
    pix = [[random.randrange(ncol) if bits <= 8 else
            tuple(random.randrange(256) for _ in range(3)) for x in range(w)]
           for y in range(h)]
    mask = [[random.random() < 0.3 for x in range(w)] for y in range(h)]
    stride = ((w * bits + 31) // 32) * 4
    mstride = ((w + 31) // 32) * 4
    xor = andm = b""
    for y in reversed(range(h)):                   # bottom up
        r, m = bytearray(stride), bytearray(mstride)
        for x in range(w):
            if bits <= 8:
                bit = x * bits
                r[bit >> 3] |= pix[y][x] << (8 - bits - (bit & 7))
            else:
                r[x * 3:x * 3 + 3] = bytes(reversed(pix[y][x]))
            if mask[y][x]:
                m[x >> 3] |= 1 << (7 - (x & 7))
        xor += bytes(r)
        andm += bytes(m)
    bi = struct.pack("<IiiHHIIiiII", 40, w, h * 2, 1, bits, 0, 0, 0, 0, 0, 0)
    body = bi + b"".join(bytes((b, g, r, 0)) for r, g, b in pal) + xor + andm
    head = struct.pack("<HHH", 0, 1, 1) + struct.pack(
        "<BBBBHHII", w, h, 0, 0, 1, bits, len(body), 22)
    bgra = bytearray()
    for y in range(h):
        for x in range(w):
            r, g, b = pal[pix[y][x]] if bits <= 8 else pix[y][x]
            bgra += bytes((b, g, r, 0 if mask[y][x] else 255))
    save(name, head + body, bgra)


def main():
    png_multi()
    bmp_entry("ico_bmp4_mask", 4, 13, 9)
    bmp_entry("ico_bmp24_mask", 24, 7, 5)


if __name__ == "__main__":
    main()
