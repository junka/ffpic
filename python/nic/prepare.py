"""Turn raw image collections into a clean training set.

For every source picture:
  1. drop it if it is a JPEG whose estimated quality is below --min-jpeg-q;
  2. apply the EXIF orientation, convert to RGB;
  3. drop it if its short side is below --min-side;
  4. downscale by a random factor in --scale (Lanczos, so antialiased) and cap
     the long side at --max-side.  Downscaling hides the JPEG blocking that
     nearly every web picture carries, so the model does not learn to code it;
  5. drop it if the result is smaller than --min-out on its short side;
  6. drop exact duplicates by a 64-bit difference hash, write PNG.

The random factor is seeded from the source path, so reruns are reproducible.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import os
import random
from multiprocessing import Pool
from pathlib import Path

import numpy as np
from PIL import Image, ImageOps

from .data import EXTS

# ITU-T T.81 Annex K luminance table
_STD_LUMA = [
    16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55,
    14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
    18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99,
]


def estimate_jpeg_quality(img):
    """libjpeg-style quality from the luma table, None when not a JPEG."""
    tables = getattr(img, "quantization", None)
    if not tables or 0 not in tables:
        return None
    scale = 100.0 * sum(tables[0]) / sum(_STD_LUMA)
    return (200.0 - scale) / 2 if scale <= 100 else 5000.0 / scale


def dhash(img):
    g = np.asarray(img.convert("L").resize((9, 8), Image.BILINEAR), dtype=np.int16)
    bits = (g[:, 1:] > g[:, :-1]).flatten()
    return int("".join("1" if b else "0" for b in bits), 2)


def process(job):
    path, dst, opt = job
    try:
        img = Image.open(path)
        if img.format == "JPEG":
            q = estimate_jpeg_quality(img)
            if q is not None and q < opt.min_jpeg_q:
                return "lowq"
        img = ImageOps.exif_transpose(img).convert("RGB")
        w, h = img.size
        if min(w, h) < opt.min_side:
            return "small"
        rng = random.Random(hashlib.sha1(str(path).encode()).digest())
        s = min(rng.uniform(*opt.scale), opt.max_side / max(w, h))
        if s < 1.0:
            img = img.resize((round(w * s), round(h * s)), Image.LANCZOS)
        if min(img.size) < opt.min_out:
            return "small"
        name = os.path.join(dst, "%016x.png" % dhash(img))
        buf = io.BytesIO()
        img.save(buf, "PNG", compress_level=1)
        try:
            with open(name, "xb") as f:
                f.write(buf.getvalue())
        except FileExistsError:
            return "dup"
        return "ok"
    except Exception as exc:  # corrupt or unsupported files are skipped
        return "error: %s" % exc.__class__.__name__


def main():
    ap = argparse.ArgumentParser(description="build a NIC training set")
    ap.add_argument("dst")
    ap.add_argument("src", nargs="+")
    ap.add_argument("--min-side", type=int, default=512)
    ap.add_argument("--min-out", type=int, default=256)
    ap.add_argument("--max-side", type=int, default=2048)
    ap.add_argument("--min-jpeg-q", type=float, default=85)
    ap.add_argument("--scale", type=float, nargs=2, default=(0.5, 1.0))
    ap.add_argument("--jobs", type=int, default=os.cpu_count())
    opt = ap.parse_args()

    os.makedirs(opt.dst, exist_ok=True)
    files = [p for s in opt.src for p in sorted(Path(s).rglob("*")) if p.suffix.lower() in EXTS]
    stats = {}
    with Pool(opt.jobs) as pool:
        for i, r in enumerate(pool.imap_unordered(process, [(p, opt.dst, opt) for p in files], 16)):
            key = r.split(":")[0]
            stats[key] = stats.get(key, 0) + 1
            if (i + 1) % 1000 == 0:
                print("%d/%d %s" % (i + 1, len(files), stats), flush=True)
    print("done: %d files %s" % (len(files), stats))


if __name__ == "__main__":
    main()
