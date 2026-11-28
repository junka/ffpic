#!/usr/bin/env python3
"""Generate OpenEXR samples with ffmpeg and the B,G,R,A bytes each decodes to
(<name>.bgra).

ffmpeg encodes an RGBA picture as scanline EXR with each compression the
decoder supports, and decodes it again to linear float; the reference is
that float clipped to [0, 1] and sRGB encoded (alpha linear), as the decoder
does.  37x21 makes ZIP's 16 line blocks end short.  Regenerate with

    python3 tests/gen_exr_samples.py

Requires Pillow and ffmpeg.
"""

import os
import struct
import subprocess
import tempfile

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
W, H = 37, 21

# name, compression, pixel type
SAMPLES = [
    ("exr_rle_half", "rle", "half"),
    ("exr_zip1_float", "zip1", "float"),
    ("exr_zip16_half", "zip16", "half"),
]


def srgb(v):
    if not v > 0:
        return 0
    if v >= 1:
        return 255
    s = v * 12.92 if v <= 0.0031308 else 1.055 * v ** (1 / 2.4) - 0.055
    return int(s * 255 + 0.5)


def alpha8(v):
    if not v > 0:
        return 0
    return 255 if v >= 1 else int(v * 255 + 0.5)


def main():
    tmp = tempfile.mkdtemp(prefix="ffpic_exr_")
    src = os.path.join(tmp, "src.png")
    im = Image.new("RGBA", (W, H))
    px = im.load()
    for y in range(H):
        for x in range(W):
            px[x, y] = ((x * 7) % 256, (y * 11) % 256, ((x + y) * 5) % 256,
                        255 if (x + y) % 3 else 128)
    im.save(src)
    for name, comp, fmt in SAMPLES:
        out = os.path.join(DATA, name + ".exr")
        subprocess.run(["ffmpeg", "-y", "-loglevel", "error", "-i", src,
                        "-pix_fmt", "gbrapf32le", "-compression", comp,
                        "-format", fmt, out], check=True)
        raw = os.path.join(tmp, "ref.f32")
        subprocess.run(["ffmpeg", "-y", "-loglevel", "error", "-i", out,
                        "-pix_fmt", "gbrapf32le", "-f", "rawvideo", raw],
                       check=True)
        data = open(raw, "rb").read()
        n = W * H
        g, b, r, a = (struct.unpack(f"<{n}f", data[i * 4 * n:(i + 1) * 4 * n])
                      for i in range(4))
        ref = bytearray()
        for i in range(n):
            ref += bytes((srgb(b[i]), srgb(g[i]), srgb(r[i]), alpha8(a[i])))
        with open(os.path.join(DATA, name + ".bgra"), "wb") as f:
            f.write(ref)
        print(f"{name}: {os.path.getsize(out)} bytes")


if __name__ == "__main__":
    main()
