"""Reference encoder / decoder for the .nic bitstream.

Container (big-endian):

  "NIC0"  u8 version  u8[8] model_id  u32 width  u32 height  u8 rate_idx
  u32 z_len  z rANS stream (z_len bytes)  y rANS stream (rest of the file)

z symbols are coded channel, row, column with the channel's table; y symbols
in the same order with the table chosen by scale_index().  The picture is
replicate-padded to a multiple of 64 before analysis; the decoder crops.

The decoder recomputes mean and scale from z_hat in floating point.  That is
only safe on one machine; h_s becomes an integer network before the C
decoder is expected to interoperate (see README).
"""

from __future__ import annotations

import argparse
import math
import struct

import numpy as np
import torch
from PIL import Image

from .export import build_tables, export_bytes, model_id
from .model import load_checkpoint, pad_to_align
from .rans import RansDecoder, RansEncoder

MAGIC = b"NIC0"
VERSION = 1
_HEADER = struct.Struct(">4sB8sIIBI")


class Codec:
    def __init__(self, model):
        self.model = model.cpu().eval()
        self.tables = build_tables(self.model)
        self.id = model_id(export_bytes(self.model, self.tables))

    @torch.no_grad()
    def encode(self, rgb, rate_idx=0):
        """rgb: uint8 array (H, W, 3).  Returns (bitstream, reconstruction)."""
        h, w = rgb.shape[:2]
        m, t = self.model, self.tables
        x = torch.from_numpy(np.array(rgb, dtype=np.uint8)).permute(2, 0, 1)[None].float() / 255
        y = m.g_a(pad_to_align(x))
        z = m.h_a(y)
        med = torch.from_numpy(t["eb_medians"]).view(1, -1, 1, 1)
        zs = torch.round(z - med)
        z_hat = zs + med

        enc = RansEncoder()
        cdfs, offs = t["eb_cdfs"], t["eb_offsets"]
        for c, plane in enumerate(zs[0].long().tolist()):
            cdf, off = cdfs[c], int(offs[c])
            for row in plane:
                for s in row:
                    enc.encode(s - off, cdf)
        z_stream = enc.finish()

        mean, scale = m.h_s(z_hat).chunk(2, dim=1)
        idx = m.gaussian.scale_index(scale)
        q = torch.round(y - mean)
        enc = RansEncoder()
        cdfs, offs = t["gc_cdfs"], t["gc_offsets"]
        for s, i in zip(q.long().flatten().tolist(), idx.flatten().tolist()):
            enc.encode(s - int(offs[i]), cdfs[i])
        y_stream = enc.finish()

        header = _HEADER.pack(MAGIC, VERSION, self.id, w, h, rate_idx, len(z_stream))
        return header + z_stream + y_stream, self._synthesize(q + mean, h, w)

    @torch.no_grad()
    def decode(self, data):
        if len(data) < _HEADER.size:
            raise ValueError("truncated header")
        magic, ver, mid, w, h, _rate, z_len = _HEADER.unpack_from(data)
        if magic != MAGIC or ver != VERSION:
            raise ValueError("not a NIC v%d stream" % VERSION)
        if mid != self.id:
            raise ValueError("stream needs model %s, have %s" % (mid.hex(), self.id.hex()))
        m, t = self.model, self.tables
        hp, wp = -(-h // 64) * 64, -(-w // 64) * 64
        body = data[_HEADER.size:]
        if z_len > len(body):
            raise ValueError("truncated z stream")

        dec = RansDecoder(body[:z_len])
        cdfs, offs = t["eb_cdfs"], t["eb_offsets"]
        zh, zw = hp // 64, wp // 64
        zs = [[dec.decode(cdfs[c]) + int(offs[c]) for _ in range(zh * zw)] for c in range(m.N)]
        med = torch.from_numpy(t["eb_medians"]).view(1, -1, 1, 1)
        z_hat = torch.tensor(zs, dtype=torch.float32).view(1, m.N, zh, zw) + med

        mean, scale = m.h_s(z_hat).chunk(2, dim=1)
        idx = m.gaussian.scale_index(scale).flatten().tolist()
        dec = RansDecoder(body[z_len:])
        cdfs, offs = t["gc_cdfs"], t["gc_offsets"]
        q = [dec.decode(cdfs[i]) + int(offs[i]) for i in idx]
        q = torch.tensor(q, dtype=torch.float32).view_as(mean)
        return self._synthesize(q + mean, h, w)

    def _synthesize(self, y_hat, h, w):
        x_hat = self.model.g_s(y_hat)[0, :, :h, :w].clamp(0, 1)
        return torch.round(x_hat * 255).byte().permute(1, 2, 0).numpy()


def psnr(a, b):
    mse = np.mean((a.astype(np.float64) - b.astype(np.float64)) ** 2)
    return float("inf") if mse == 0 else 10 * math.log10(255 ** 2 / mse)


def main():
    ap = argparse.ArgumentParser(description="NIC reference codec")
    sub = ap.add_subparsers(dest="cmd", required=True)
    e = sub.add_parser("encode")
    e.add_argument("checkpoint")
    e.add_argument("input")
    e.add_argument("output")
    d = sub.add_parser("decode")
    d.add_argument("checkpoint")
    d.add_argument("input")
    d.add_argument("output")
    args = ap.parse_args()

    model, _ = load_checkpoint(args.checkpoint)
    codec = Codec(model)
    if args.cmd == "encode":
        rgb = np.asarray(Image.open(args.input).convert("RGB"))
        data, recon = codec.encode(rgb)
        with open(args.output, "wb") as f:
            f.write(data)
        bpp = len(data) * 8 / (rgb.shape[0] * rgb.shape[1])
        print("%s: %d bytes, %.4f bpp, PSNR %.2f dB" % (args.output, len(data), bpp, psnr(rgb, recon)))
    else:
        with open(args.input, "rb") as f:
            rgb = codec.decode(f.read())
        Image.fromarray(rgb).save(args.output)
        print("%s: %dx%d" % (args.output, rgb.shape[1], rgb.shape[0]))


if __name__ == "__main__":
    main()
