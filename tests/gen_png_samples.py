#!/usr/bin/env python3
"""Generate PNG samples the inline tests cannot build: Adam7 interlaced
images across colour types and bit depths, with tRNS transparency, plus the
B,G,R,A bytes each must decode to (<name>.bgra, width * height * 4).

The writer below is a plain reimplementation of the PNG spec (every filter
type, Adam7, packed sub-byte samples), independent of the decoder it
checks.  Regenerate with

    python3 tests/gen_png_samples.py

Needs only the Python standard library.
"""

import os
import random
import struct
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
random.seed(7)
ADAM7 = [(0,0,8,8),(4,0,8,8),(0,4,4,8),(2,0,4,4),(0,2,2,4),(1,0,2,2),(0,1,1,2)]
CH = {0:1, 2:3, 3:1, 4:2, 6:4}

def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)

def pack_row(samples, depth):
    if depth == 16: return b''.join(struct.pack('>H', s) for s in samples)
    if depth == 8: return bytes(samples)
    out = bytearray((len(samples) * depth + 7) // 8)
    for i, s in enumerate(samples):
        bit = i * depth
        out[bit >> 3] |= s << (8 - depth - (bit & 7))
    return bytes(out)

def filt(row, prev, bpp, ft):
    out = bytearray(len(row))
    for i in range(len(row)):
        a = row[i - bpp] if i >= bpp else 0; b = prev[i]; c = prev[i - bpp] if i >= bpp else 0
        if ft == 0: p = 0
        elif ft == 1: p = a
        elif ft == 2: p = b
        elif ft == 3: p = (a + b) // 2
        else:
            pp = a + b - c; pa, pb, pc = abs(pp - a), abs(pp - b), abs(pp - c)
            p = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
        out[i] = (row[i] - p) & 0xff
    return bytes(out)

def write_png(path, w, h, ct, depth, px, interlace, plte=None, trns=None):
    """px[y][x] is a tuple of raw samples for the colour type"""
    bpp = max(1, CH[ct] * depth // 8)
    passes = ADAM7 if interlace else [(0, 0, 1, 1)]
    raw = b''
    for (x0, y0, dx, dy) in passes:
        xs = list(range(x0, w, dx)); ys = list(range(y0, h, dy))
        if not xs or not ys: continue
        prev = bytes((len(xs) * CH[ct] * depth + 7) // 8)
        for y in ys:
            row = pack_row([s for x in xs for s in px[y][x]], depth)
            ft = random.randrange(5)
            raw += bytes([ft]) + filt(row, prev, bpp, ft); prev = row
    data = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, depth, ct, 0, 0, interlace))
    if plte: data += chunk(b'PLTE', b''.join(bytes(c) for c in plte))
    if trns is not None: data += chunk(b'tRNS', trns)
    data += chunk(b'IDAT', zlib.compress(raw)) + chunk(b'IEND', b'')
    open(path, 'wb').write(data)

def to8(v, d): return v >> 8 if d == 16 else v * 255 // ((1 << d) - 1)

def expect(ct, depth, s, plte, trns):
    if ct == 0:
        g = to8(s[0], depth); a = 255
        if trns is not None and s[0] == struct.unpack('>H', trns)[0]: a = 0
        return (g, g, g, a)
    if ct == 4: g = to8(s[0], depth); return (g, g, g, to8(s[1], depth))
    if ct == 2:
        a = 255
        if trns is not None and tuple(s) == struct.unpack('>HHH', trns): a = 0
        return tuple(to8(v, depth) for v in s) + (a,)
    if ct == 6: return tuple(to8(v, depth) for v in s)
    r, g, b = plte[s[0]]; a = trns[s[0]] if trns is not None and s[0] < len(trns) else 255
    return (r, g, b, a)


# name, colour type, bit depth, width, height
SAMPLES = [
    ("png_adam7_rgba16", 6, 16, 9, 11),
    ("png_adam7_gray2_trns", 0, 2, 17, 5),
    ("png_adam7_pal4_trns", 3, 4, 13, 9),
    ("png_adam7_rgb8_trns", 2, 8, 7, 7),
    ("png_adam7_graya8", 4, 8, 3, 2),
]


def main():
    for name, ct, depth, w, h in SAMPLES:
        maxv = (1 << depth) - 1
        plte = trns = None
        if ct == 3:
            n = 1 << depth
            plte = [tuple(random.randrange(256) for _ in range(3)) for _ in range(n)]
            trns = bytes(random.randrange(256) for _ in range(n // 2))
            px = [[(random.randrange(n),) for x in range(w)] for y in range(h)]
        else:
            px = [[tuple(random.randrange(maxv + 1) for _ in range(CH[ct]))
                   for x in range(w)] for y in range(h)]
            if ct == 0:
                trns = struct.pack('>H', px[0][0][0])
            if ct == 2:
                trns = struct.pack('>HHH', *px[0][0])
        path = os.path.join(DATA, name + ".png")
        write_png(path, w, h, ct, depth, px, 1, plte, trns)
        ref = bytearray()
        for y in range(h):
            for x in range(w):
                r, g, b, a = expect(ct, depth, px[y][x], plte, trns)
                ref += bytes((b, g, r, a))
        with open(os.path.join(DATA, name + ".bgra"), "wb") as f:
            f.write(ref)
        print(f"{name}: {w}x{h}, {os.path.getsize(path)} bytes")


if __name__ == "__main__":
    main()
