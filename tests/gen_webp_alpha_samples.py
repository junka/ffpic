#!/usr/bin/env python3
"""Generate lossy and lossless WebP samples that carry alpha.

Alpha in a WebP file is lossless at the default alpha quality, so the
reference is simply the source alpha plane (``<name>.alpha``, width * height
bytes, row major).  Samples:

  webp_alpha_vp8l      lossy VP8 + ALPH, compression 1 (headerless VP8L
                       stream), as produced by libwebp through Pillow
  webp_alpha_raw_f0..3 the same VP8 frame with a hand built ALPH chunk,
                       compression 0 (raw bytes), filter 0 none, 1
                       horizontal, 2 vertical, 3 gradient
  webp_lossless_alpha  VP8L with is_alpha_used set

The 37x23 size is deliberately not a multiple of 16, so the lossy frame's
macroblock padded pitch differs from its width.  Regenerate with

    python3 tests/gen_webp_alpha_samples.py

Requires Pillow built with WebP support.
"""

import io
import os
import struct

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
W, H = 37, 23


def source():
    img = Image.new("RGBA", (W, H))
    px = img.load()
    state = 20261128
    for y in range(H):
        for x in range(W):
            state = (state * 1103515245 + 12345) & 0x7FFFFFFF
            noise = (state >> 16) & 0x3f
            # smooth ramps plus noise: every predictor sees non zero residuals
            a = (x * 7 + y * 5 + noise) & 0xff
            if x < 4:
                a = 255          # a fully opaque strip
            if y == H - 1:
                a = 0            # and a fully transparent row
            px[x, y] = ((x * 6) & 0xff, (y * 11) & 0xff, 128, a)
    return img


def chunks(data):
    assert data[:4] == b"RIFF" and data[8:12] == b"WEBP"
    pos, out = 12, {}
    while pos + 8 <= len(data):
        fourcc, size = data[pos:pos + 4], struct.unpack("<I", data[pos + 4:pos + 8])[0]
        out[fourcc] = data[pos + 8:pos + 8 + size]
        pos += 8 + size + (size & 1)
    return out


def chunk(fourcc, payload):
    pad = b"\0" if len(payload) & 1 else b""
    return fourcc + struct.pack("<I", len(payload)) + payload + pad


def riff(body):
    return b"RIFF" + struct.pack("<I", 4 + len(body)) + b"WEBP" + body


def vp8x(alpha):
    flags = 0x10 if alpha else 0
    size = struct.pack("<I", W - 1)[:3] + struct.pack("<I", H - 1)[:3]
    return chunk(b"VP8X", struct.pack("<I", flags) + size)


def filter_plane(alpha, method):
    """Apply the WebP alpha spatial filter, returning the residual bytes."""
    out = bytearray(len(alpha))
    for y in range(H):
        for x in range(W):
            i = y * W + x
            left = alpha[i - 1] if x else None
            up = alpha[i - W] if y else None
            if method == 0:
                pred = 0
            elif x == 0 and y == 0:
                pred = 0
            elif y == 0:
                pred = left
            elif x == 0:
                pred = up
            elif method == 1:
                pred = left
            elif method == 2:
                pred = up
            else:
                pred = max(0, min(255, left + up - alpha[i - W - 1]))
            out[i] = (alpha[i] - pred) & 0xff
    return bytes(out)


def main():
    img = source()
    alpha = img.getchannel("A").tobytes()

    def save(name, data):
        with open(os.path.join(DATA, name + ".webp"), "wb") as f:
            f.write(data)
        with open(os.path.join(DATA, name + ".alpha"), "wb") as f:
            f.write(alpha)
        print(f"{name}: {len(data)} bytes")

    buf = io.BytesIO()
    img.save(buf, "WEBP", lossless=False, quality=80, alpha_quality=100)
    lossy = buf.getvalue()
    c = chunks(lossy)
    assert c[b"ALPH"][0] & 3 == 1, "expected a VP8L compressed alpha plane"
    save("webp_alpha_vp8l", lossy)

    vp8 = c[b"VP8 "]
    for method in range(4):
        hdr = bytes([method << 2])          # compression 0, filter method
        alph = chunk(b"ALPH", hdr + filter_plane(alpha, method))
        save(f"webp_alpha_raw_f{method}",
             riff(vp8x(True) + alph + chunk(b"VP8 ", vp8)))

    buf = io.BytesIO()
    img.save(buf, "WEBP", lossless=True, quality=100, exact=True)
    save("webp_lossless_alpha", buf.getvalue())


if __name__ == "__main__":
    main()
