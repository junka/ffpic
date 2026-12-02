"""Reference encoder / decoder for the .nic bitstream.

Container (big-endian), mirrored by coding/nic_format.h and checked against
the C parser by tests/test_nic_format.c:

  off  size  field
    0     4  "NIC0"
    4     1  version
    5     8  model_id
   13     4  width
   17     4  height
   21     1  rate_idx
   22     4  z_len
   26     -  z rANS stream (z_len bytes), then the y rANS stream

z symbols are coded channel, row, column with the channel's table; y symbols
in the order the model's code_y() visits them, each with the table chosen by
scale_index() of its predicted scale.  The picture is
replicate-padded to a multiple of 64 before analysis; the decoder crops.

The decoder recomputes mean and scale (from z_hat, and in arch 2 from the
already decoded y) in floating point.  That is only safe on one machine; the
networks that feed the scales become integer networks before the C decoder
is expected to interoperate (see README).
"""

from __future__ import annotations

import argparse
import math
import struct

import numpy as np
import torch
from PIL import Image

from .export import build_tables, dequantised_model, export_bytes, model_id
from .model import load_checkpoint, pad_to_align
from . import metrics
from .rans import RansDecoder, RansEncoder

MAGIC = b"NIC0"
VERSION = 1
_HEADER = struct.Struct(">4sB8sIIBI")
HEADER_LEN = _HEADER.size
ALIGN = 64


class _Encoder:
    """code(): writes q with the tables idx selects, returns q."""

    def __init__(self, tables):
        self.rans = RansEncoder()
        self.cdfs, self.offs = tables["gc_cdfs"], tables["gc_offsets"]

    def code(self, q, idx):
        for s, i in zip(q.long().flatten().tolist(), idx.flatten().tolist()):
            self.rans.encode(s - int(self.offs[i]), self.cdfs[i])
        return q


class _Decoder:
    """code(): reads as many symbols as idx has, in the same order."""

    def __init__(self, tables, data):
        self.rans = RansDecoder(data)
        self.cdfs, self.offs = tables["gc_cdfs"], tables["gc_offsets"]

    def code(self, q, idx):
        vals = [self.rans.decode(self.cdfs[i]) + int(self.offs[i]) for i in idx.flatten().tolist()]
        return torch.tensor(vals, dtype=torch.float32).view(idx.shape)


class Codec:
    def __init__(self, model, scale_net=None, decoder=False, quantise=False):
        """scale_net: an intscale.IntScaleModel (arch 2 only).  When given, the
        entropy-model scales come from integer arithmetic, so a stream encodes
        and decodes identically on any platform.

        decoder / quantise: the export options that decide the .bin layout
        (export.collect).  The model id MUST be computed over exactly the bytes
        the C decoder will load, so pass the same flags here as to export_bytes;
        otherwise the stream's id will not match the file on disk."""
        self.model = model.cpu().eval()
        self.scale_net = scale_net
        self.tables = build_tables(self.model)
        blob = export_bytes(self.model, self.tables, decoder=decoder, quantise=quantise)
        if scale_net is not None:
            from .intscale import export_scale_net_bytes
            blob = blob + export_scale_net_bytes(scale_net)
        self.id = model_id(blob)
        # reference synthesis must use the weights the file actually holds
        self.ref_model = dequantised_model(self.model) if quantise else self.model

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

        coder = _Encoder(t)
        hyper = self.scale_net.hyper(z_hat) if self.scale_net is not None else m.h_s(z_hat)
        y_hat = m.code_y(y, hyper, coder, scale_net=self.scale_net)
        y_stream = coder.rans.finish()

        header = _HEADER.pack(MAGIC, VERSION, self.id, w, h, rate_idx, len(z_stream))
        return header + z_stream + y_stream, self._synthesize(y_hat, h, w)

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
        hp, wp = -(-h // ALIGN) * ALIGN, -(-w // ALIGN) * ALIGN
        body = data[_HEADER.size:]
        if z_len > len(body):
            raise ValueError("truncated z stream")

        dec = RansDecoder(body[:z_len])
        cdfs, offs = t["eb_cdfs"], t["eb_offsets"]
        zh, zw = hp // ALIGN, wp // ALIGN
        zs = [[dec.decode(cdfs[c]) + int(offs[c]) for _ in range(zh * zw)] for c in range(m.N)]
        med = torch.from_numpy(t["eb_medians"]).view(1, -1, 1, 1)
        z_hat = torch.tensor(zs, dtype=torch.float32).view(1, m.N, zh, zw) + med

        hyper = self.scale_net.hyper(z_hat) if self.scale_net is not None else m.h_s(z_hat)
        y_hat = m.code_y(None, hyper, _Decoder(t, body[z_len:]), scale_net=self.scale_net)
        return self._synthesize(y_hat, h, w)

    def _synthesize(self, y_hat, h, w):
        # with the integer scale model the g_s sub-pixel convs run in int8, the
        # same arithmetic as the C decoder, so the reference picture matches it
        m = self.ref_model
        if self.scale_net is not None:
            x_hat = self.scale_net.synthesize(y_hat, model=m)[0, :, :h, :w].clamp(0, 1)
        else:
            x_hat = m.g_s(y_hat)[0, :, :h, :w].clamp(0, 1)
        return torch.round(x_hat * 255).byte().permute(1, 2, 0).numpy()


def psnr(a, b):
    mse = np.mean((a.astype(np.float64) - b.astype(np.float64)) ** 2)
    return float("inf") if mse == 0 else 10 * math.log10(255 ** 2 / mse)


def ssim_rgb(a, b):
    """SSIM and MS-SSIM of two uint8 RGB pictures, averaged over channels."""
    ta = torch.from_numpy(a.copy()).permute(2, 0, 1)[None].float()
    tb = torch.from_numpy(b.copy()).permute(2, 0, 1)[None].float()
    return float(metrics.ssim(ta, tb)[0]), float(metrics.ms_ssim(ta, tb)[0])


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
        s, ms = ssim_rgb(rgb, recon)
        print("%s: %d bytes, %.4f bpp, PSNR %.2f dB, SSIM %.4f, MS-SSIM %.4f" % (
            args.output, len(data), bpp, psnr(rgb, recon), s, ms))
    else:
        with open(args.input, "rb") as f:
            rgb = codec.decode(f.read())
        Image.fromarray(rgb).save(args.output)
        print("%s: %dx%d" % (args.output, rgb.shape[1], rgb.shape[0]))


if __name__ == "__main__":
    main()
