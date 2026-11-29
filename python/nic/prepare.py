"""Turn raw image collections into a clean training set.

Two passes over the sources, both in a process pool.

Scan, for every source picture:
  1. drop it if it is a JPEG whose estimated quality is below --min-jpeg-q;
  2. apply the EXIF orientation, drop it if its short side is below --min-side;
  3. compute a 64-bit difference hash (dHash) of the whole picture.

Then, in source path order, in the main process:
  4. drop a picture within --exclude-dist bits of any picture under --exclude
     (the evaluation sets: Kodak, CLIC test, ...), so no test picture leaks
     into training even after a re-encode or a resize;
  5. drop a picture within --dup-dist bits of one already kept.

Write, for every kept picture:
  6. downscale by a random factor in --scale (Lanczos, so antialiased) and cap
     the long side at --max-side.  Downscaling hides the JPEG blocking that
     nearly every web picture carries, so the model does not learn to code it;
  7. drop it if the result is smaller than --min-out on its short side;
  8. with --tile T, cut T x T tiles that cover the whole picture (evenly
     spaced, overlapping where T does not divide the size), and drop the
     near-uniform ones whose mean luma gradient is below --min-detail;
  9. write PNG, and one line per file to manifest.tsv:
     file, source, scale, tile box (x0,y0,x1,y1 in the scaled picture).

The random factor is seeded from the source path, so reruns give the same set.
"""

from __future__ import annotations

import argparse
import hashlib
import math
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
    """64-bit difference hash; insensitive to scale, mild blur and re-encoding."""
    g = np.asarray(img.convert("L").resize((9, 8), Image.BILINEAR), dtype=np.int16)
    bits = (g[:, 1:] > g[:, :-1]).flatten()
    return int("".join("1" if b else "0" for b in bits), 2)


def hamming(a, b):
    return bin(a ^ b).count("1")


class HashIndex:
    """Finds a stored hash within maxdist bits of a query.

    The 64 bits are split into maxdist + 1 bands; two hashes that differ in at
    most maxdist bits agree on at least one whole band (pigeonhole), so only
    hashes sharing a band with the query are compared.
    """

    def __init__(self, maxdist):
        self.maxdist = maxdist
        n = maxdist + 1
        edges = [round(64 * i / n) for i in range(n + 1)]
        self.bands = [(lo, (1 << (hi - lo)) - 1) for lo, hi in zip(edges, edges[1:])]
        self.tables = [dict() for _ in self.bands]

    def near(self, h):
        for (shift, mask), table in zip(self.bands, self.tables):
            for other in table.get((h >> shift) & mask, ()):
                if hamming(h, other) <= self.maxdist:
                    return other
        return None

    def add(self, h):
        for (shift, mask), table in zip(self.bands, self.tables):
            table.setdefault((h >> shift) & mask, []).append(h)


def tile_starts(length, tile):
    """Evenly spaced starts of ceil(length / tile) tiles covering [0, length)."""
    n = math.ceil(length / tile)
    if n <= 1:
        return [0]
    return [round(i * (length - tile) / (n - 1)) for i in range(n)]


def detail(img):
    """Mean absolute horizontal plus vertical luma gradient, 0..510."""
    g = np.asarray(img.convert("L"), dtype=np.int16)
    return float(np.abs(np.diff(g, axis=1)).mean() + np.abs(np.diff(g, axis=0)).mean())


def _open(path):
    img = Image.open(path)
    q = estimate_jpeg_quality(img) if img.format == "JPEG" else None
    return img, q


def scan(job):
    """(path, status, hash): status is ok, lowq, small or error.

    opt None hashes without filtering, for the evaluation sets."""
    path, opt = job
    try:
        img, q = _open(path)
        if opt is not None and q is not None and q < opt.min_jpeg_q:
            return path, "lowq", None
        img = ImageOps.exif_transpose(img)
        if opt is not None and min(img.size) < opt.min_side:
            return path, "small", None
        img.draft("RGB", (img.size[0] // 8, img.size[1] // 8))   # JPEG only: fast thumbnail
        return path, "ok", dhash(img.convert("RGB"))
    except Exception as exc:  # corrupt or unsupported files are skipped
        return path, "error: %s" % exc.__class__.__name__, None


def write(job):
    """Scale, tile, filter and save one kept picture; returns (status, rows)."""
    path, h, dst, opt = job
    try:
        img = ImageOps.exif_transpose(Image.open(path)).convert("RGB")
        w, hh = img.size
        rng = random.Random(hashlib.sha1(str(path).encode()).digest())
        s = min(rng.uniform(*opt.scale), opt.max_side / max(w, hh), 1.0)
        if s < 1.0:
            img = img.resize((round(w * s), round(hh * s)), Image.LANCZOS)
        w, hh = img.size
        if min(w, hh) < opt.min_out:
            return "small", [], 0
        t = opt.tile
        if t and min(w, hh) >= t:
            boxes = [(x, y, x + t, y + t) for y in tile_starts(hh, t) for x in tile_starts(w, t)]
        else:
            boxes = [(0, 0, w, hh)]
        rows, flat = [], 0
        for i, box in enumerate(boxes):
            part = img.crop(box)
            if t and detail(part) < opt.min_detail:
                flat += 1
                continue
            name = "%016x.png" % h if len(boxes) == 1 else "%016x_%02d.png" % (h, i)
            part.save(os.path.join(dst, name), "PNG", compress_level=1)
            rows.append("%s\t%s\t%.4f\t%d,%d,%d,%d" % ((name, path, s) + box))
        return ("ok" if rows else "flat"), rows, flat
    except Exception as exc:
        return "error: %s" % exc.__class__.__name__, [], 0


def list_sources(dirs):
    return [p for d in dirs for p in sorted(Path(d).rglob("*")) if p.suffix.lower() in EXTS]


def main():
    ap = argparse.ArgumentParser(description="build a NIC training set")
    ap.add_argument("dst")
    ap.add_argument("src", nargs="+")
    ap.add_argument("--exclude", nargs="*", default=[], metavar="DIR",
                    help="evaluation sets that must not leak into training")
    ap.add_argument("--exclude-dist", type=int, default=8)
    ap.add_argument("--dup-dist", type=int, default=3)
    ap.add_argument("--min-side", type=int, default=512)
    ap.add_argument("--min-out", type=int, default=256)
    ap.add_argument("--max-side", type=int, default=2048)
    ap.add_argument("--min-jpeg-q", type=float, default=85)
    ap.add_argument("--scale", type=float, nargs=2, default=(0.5, 1.0))
    ap.add_argument("--tile", type=int, default=0,
                    help="cut T x T tiles (0: keep whole pictures); small files load "
                         "much faster than 2K pictures during training")
    ap.add_argument("--min-detail", type=float, default=0.5,
                    help="drop tiles whose mean luma gradient is below this")
    ap.add_argument("--jobs", type=int, default=os.cpu_count())
    opt = ap.parse_args()

    os.makedirs(opt.dst, exist_ok=True)
    files = list_sources(opt.src)
    stats = {}

    def count(key, n=1):
        stats[key] = stats.get(key, 0) + n

    with Pool(opt.jobs) as pool:
        excluded = []
        if opt.exclude:
            for path, status, h in pool.imap(scan, [(p, None) for p in list_sources(opt.exclude)], 8):
                if h is None:
                    raise SystemExit("cannot read evaluation picture %s (%s)" % (path, status))
                excluded.append(h)
            print("%d evaluation pictures to keep out" % len(excluded), flush=True)

        index, keep = HashIndex(opt.dup_dist), []
        for i, (path, status, h) in enumerate(pool.imap(scan, [(p, opt) for p in files], 16)):
            if h is None:
                count(status.split(":")[0])
            elif any(hamming(h, e) <= opt.exclude_dist for e in excluded):
                count("eval")
            elif index.near(h) is not None:
                count("dup")
            else:
                index.add(h)
                keep.append((path, h))
            if (i + 1) % 5000 == 0:
                print("scan %d/%d %s" % (i + 1, len(files), stats), flush=True)
        print("scan done: %d of %d kept %s" % (len(keep), len(files), stats), flush=True)

        rows = []
        jobs = [(p, h, opt.dst, opt) for p, h in keep]
        for i, (status, r, flat) in enumerate(pool.imap(write, jobs, 8)):
            count("written" if status == "ok" else status.split(":")[0])
            count("flat tiles", flat)
            rows += r
            if (i + 1) % 1000 == 0:
                print("write %d/%d" % (i + 1, len(jobs)), flush=True)

    with open(os.path.join(opt.dst, "manifest.tsv"), "w") as f:
        f.write("file\tsource\tscale\tbox\n")
        f.write("".join(r + "\n" for r in rows))
    print("done: %d files from %d sources %s" % (len(rows), len(files), stats))


if __name__ == "__main__":
    main()
