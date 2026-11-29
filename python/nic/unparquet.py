"""Extract the pictures of a Hugging Face style parquet file as PNG.

ModelScope mirrors some evaluation sets this way, e.g. danjacobellis/kodak,
whose "kodimXX.png" entries are really lossless WebP (VP8L).  Lossy entries
are refused, since re-saving them would bake their artefacts into the set.

  python3 -m nic.unparquet validation-00000-of-00001.parquet data/kodak

Needs pyarrow.
"""

from __future__ import annotations

import argparse
import io
import os

from PIL import Image


def lossy(data):
    if data[:4] == b"RIFF" and data[8:12] == b"WEBP":
        return data[12:16] != b"VP8L"
    return data[:2] == b"\xff\xd8"


def main():
    ap = argparse.ArgumentParser(description="parquet image column -> PNG files")
    ap.add_argument("parquet")
    ap.add_argument("dst")
    ap.add_argument("--column", default="image")
    args = ap.parse_args()

    import pyarrow.parquet as pq

    os.makedirs(args.dst, exist_ok=True)
    rows = pq.read_table(args.parquet).to_pylist()
    for i, row in enumerate(rows):
        cell = row[args.column]
        data = cell["bytes"]
        if lossy(data):
            raise SystemExit("entry %d is lossy, refusing to use it" % i)
        name = row.get("path") or cell.get("path") or "%04d" % i
        stem = os.path.splitext(os.path.basename(name))[0]
        Image.open(io.BytesIO(data)).convert("RGB").save(os.path.join(args.dst, stem + ".png"))
    print("%s: %d pictures" % (args.dst, len(rows)))


if __name__ == "__main__":
    main()
