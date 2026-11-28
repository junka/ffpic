#!/usr/bin/env python3
"""Generate small, valid seed images for tests/fuzz_decode.py.

The decoder tests ship real samples for JPEG, GIF, WebP, HEIF, AVIF, BPG,
JPEG 2000, PNM and PSD.  These seeds fill in the formats that have none there, in
the variants that take different decoder paths, so mutation fuzzing reaches
them too.  Images are tiny on purpose: the fuzzer mutates and decodes each
one many times.  Regenerate with

    python3 tests/gen_fuzz_seeds.py

Requires Pillow.
"""

import os
import struct

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "data", "fuzz_seeds")
W, H = 23, 13   # odd sizes, so row padding and partial blocks are exercised


def rgba():
    img = Image.new("RGBA", (W, H))
    px = img.load()
    for y in range(H):
        for x in range(W):
            px[x, y] = ((x * 11) & 0xff, (y * 19) & 0xff, ((x ^ y) * 7) & 0xff,
                        255 if x < W - 3 else (x * 40) & 0xff)
    return img


def exr(path, half):
    """A scanline OpenEXR file, no compression, B G R channels, 5x3"""
    w, h = 5, 3
    ptype, size = (1, 2) if half else (2, 4)

    def attr(name, typ, val):
        return name.encode() + b"\0" + typ.encode() + b"\0" + struct.pack("<I", len(val)) + val

    chlist = b"".join(c + b"\0" + struct.pack("<iBxxxii", ptype, 0, 1, 1)
                      for c in (b"B", b"G", b"R")) + b"\0"
    box = struct.pack("<iiii", 0, 0, w - 1, h - 1)
    head = (struct.pack("<II", 20000630, 2) +
            attr("channels", "chlist", chlist) +
            attr("compression", "compression", b"\0") +
            attr("dataWindow", "box2i", box) +
            attr("displayWindow", "box2i", box) +
            attr("lineOrder", "lineOrder", b"\0") +
            attr("pixelAspectRatio", "float", struct.pack("<f", 1.0)) +
            attr("screenWindowCenter", "v2f", struct.pack("<ff", 0, 0)) +
            attr("screenWindowWidth", "float", struct.pack("<f", 1.0)) + b"\0")
    rows = []
    for y in range(h):
        data = b""
        for c in range(3):
            for x in range(w):
                v = (x + 1) * (c + 1) / 16.0 + y / 8.0
                data += struct.pack("<e" if half else "<f", v)
        rows.append(struct.pack("<iI", y, len(data)) + data)
    offset = len(head) + 8 * h
    table = b""
    for r in rows:
        table += struct.pack("<Q", offset)
        offset += len(r)
    with open(path, "wb") as f:
        f.write(head + table + b"".join(rows))
    print(f"{os.path.basename(path)}: {os.path.getsize(path)} bytes")


SVG = """<?xml version="1.0" encoding="UTF-8"?>
<svg xmlns="http://www.w3.org/2000/svg" width="40" height="30" viewBox="0 0 40 30">
  <!-- a comment the lexer has to skip -->
  <g fill="none" stroke="#c33" stroke-width="2">
    <rect x="2" y="2" width="20" height="12" rx="3"/>
    <circle cx="30" cy="20" r="6" fill="rgb(20,40,200)"/>
    <path d="M2 28 L20 18 Q30 10 38 28 Z"/>
  </g>
  <text x="4" y="26" font-family="sans-serif">hi &amp; bye</text>
</svg>
"""


def main():
    os.makedirs(OUT, exist_ok=True)
    img = rgba()
    rgb = img.convert("RGB")
    pal = rgb.quantize(colors=16)
    gray = rgb.convert("L")
    mono = rgb.convert("1")

    seeds = [
        ("png_rgb.png", rgb, {}),
        ("png_rgba.png", img, {}),
        ("png_palette.png", pal, {}),
        ("png_gray.png", gray, {}),
        ("png_mono.png", mono, {}),
        ("png_interlaced.png", rgb, {"interlace": 1}),
        ("bmp_24.bmp", rgb, {}),
        ("bmp_8.bmp", pal, {}),
        ("bmp_1.bmp", mono, {}),
        ("bmp_32.bmp", img, {}),
        ("tiff_raw.tif", rgb, {}),
        ("tiff_lzw.tif", rgb, {"compression": "tiff_lzw"}),
        ("tiff_packbits.tif", rgb, {"compression": "packbits"}),
        ("tiff_gray.tif", gray, {}),
        ("tga_raw.tga", rgb, {}),
        ("tga_rle.tga", img, {"compression": "tga_rle"}),
        # Pillow drops icon sizes larger than the image, so give it a square
        ("ico_32.ico", img.resize((16, 16)),
         {"sizes": [(16, 16)], "bitmap_format": "bmp"}),
        ("gif_static.gif", pal, {}),
    ]
    for name, im, kw in seeds:
        path = os.path.join(OUT, name)
        im.save(path, **kw)
        print(f"{name}: {os.path.getsize(path)} bytes")

    frames = [rgb.rotate(a).quantize(colors=8) for a in (0, 90, 180)]
    path = os.path.join(OUT, "gif_anim_interlaced.gif")
    frames[0].save(path, save_all=True, append_images=frames[1:], duration=40,
                   loop=0, disposal=2, interlace=True)
    print(f"gif_anim_interlaced.gif: {os.path.getsize(path)} bytes")

    exr(os.path.join(OUT, "exr_half.exr"), True)
    exr(os.path.join(OUT, "exr_float.exr"), False)
    with open(os.path.join(OUT, "shapes.svg"), "w") as f:
        f.write(SVG)


if __name__ == "__main__":
    main()
