#!/usr/bin/env python3
"""Generate PSD samples and the B,G,R,A bytes each decodes to (<name>.bgra).

The writer follows Adobe's PSD file format (version 1): header, colour mode
data, image resources, layer and mask information (skipped by the decoder),
then the composite image as planar channels, raw or PackBits with a row
byte count table.  Regenerate with

    python3 tests/gen_psd_samples.py

Needs only the Python standard library.
"""

import os
import random
import struct

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
random.seed(13)

def packbits(row):
    out = bytearray(); i = 0
    while i < len(row):
        j = i
        while j + 1 < len(row) and row[j + 1] == row[i] and j - i < 127: j += 1
        if j > i:
            out += bytes([(1 - (j - i + 1)) & 0xff, row[i]]); i = j + 1
        else:
            j = i
            while j < len(row) and j - i < 128 and not (j + 1 < len(row) and row[j + 1] == row[j]): j += 1
            out += bytes([j - i - 1]) + row[i:j]; i = j
    return bytes(out)

def write_psd(w, h, mode, depth, planes, rle, palette=None):
    """planes: list of per-channel lists of rows (bytes)"""
    hdr = b'8BPS' + struct.pack('>H', 1) + bytes(6) + struct.pack('>HIIHH', len(planes), h, w, depth, mode)
    cmd = struct.pack('>I', 768) + palette if mode == 2 else struct.pack('>I', 0)
    res = struct.pack('>I', 12) + b'8BIM' + struct.pack('>H', 0x03ED) + bytes(2) + struct.pack('>I', 0)   # one empty resource
    layers = struct.pack('>I', 6) + bytes(6)            # skipped by length
    if rle:
        rows = [packbits(r) for ch in planes for r in ch]
        data = struct.pack('>H', 1) + b''.join(struct.pack('>H', len(r)) for r in rows) + b''.join(rows)
    else:
        data = struct.pack('>H', 0) + b''.join(r for ch in planes for r in ch)
    return hdr + cmd + res + layers + data



# name, mode (1 grey, 2 indexed, 3 RGB, 4 CMYK), depth, channels, PackBits
SAMPLES = [
    ("psd_rgba8_rle", 3, 8, 4, 1),
    ("psd_rgb16_raw", 3, 16, 3, 0),
    ("psd_cmyk8_rle", 4, 8, 4, 1),
    ("psd_gray8_alpha_raw", 1, 8, 2, 0),
    ("psd_indexed_rle", 2, 8, 1, 1),
]
W, H = 13, 6


def main():
    for name, mode, depth, nch, rle in SAMPLES:
        samp = [[[random.choice([random.randrange(256), 9, 9]) for x in range(W)]
                 for y in range(H)] for c in range(nch)]
        if depth == 16:
            planes = [[b"".join(struct.pack(">H", v * 256 + random.randrange(256))
                                for v in samp[c][y]) for y in range(H)] for c in range(nch)]
        else:
            planes = [[bytes(samp[c][y]) for y in range(H)] for c in range(nch)]
        pal = bytes(random.randrange(256) for _ in range(768)) if mode == 2 else None
        with open(os.path.join(DATA, name + ".psd"), "wb") as f:
            f.write(write_psd(W, H, mode, depth, planes, rle, pal))
        ref = bytearray()
        for y in range(H):
            for x in range(W):
                s = [samp[c][y][x] for c in range(nch)]
                if mode == 1:
                    r = g = b = s[0]
                    a = s[1] if nch > 1 else 255
                elif mode == 2:
                    r, g, b, a = pal[s[0]], pal[256 + s[0]], pal[512 + s[0]], 255
                elif mode == 3:
                    r, g, b = s[:3]
                    a = s[3] if nch > 3 else 255
                else:
                    r, g, b = ((v * s[3] + 127) // 255 for v in s[:3])
                    a = 255
                ref += bytes((b, g, r, a))
        with open(os.path.join(DATA, name + ".bgra"), "wb") as f:
            f.write(ref)
        print(name)


if __name__ == "__main__":
    main()
