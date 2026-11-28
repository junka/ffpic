#!/usr/bin/env python3
"""Generate small, valid seed images for tests/fuzz_decode.py.

The decoder tests ship real samples for JPEG, GIF, WebP, HEIF, AVIF, BPG,
JPEG 2000 and PNM.  These seeds fill in the formats that have none there, in
the variants that take different decoder paths, so mutation fuzzing reaches
them too.  Images are tiny on purpose: the fuzzer mutates and decodes each
one many times.  Regenerate with

    python3 tests/gen_fuzz_seeds.py

Requires Pillow.
"""

import os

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


if __name__ == "__main__":
    main()
