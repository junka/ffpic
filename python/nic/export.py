"""Write a trained model as the .bin weight file the C decoder loads.

Layout (all integers little-endian):

  "NICW"  u32 version  u32 tensor_count
  per tensor: u16 name_len, name (ASCII), u8 dtype, u8 ndim, u32 dims[ndim],
              raw data (C order)

dtype: 0 = f32, 1 = i32, 2 = i8, 3 = i64.  The model id carried in each .nic
bitstream is the first 8 bytes of SHA-256 over the whole file.  When the stream
uses the integer scale path (intscale.py) its parameters follow the float model
as a second NICW block; see export_scale_net_bytes().

Tensors:
  meta                 i32       arch 1: [1, N, M]
                                 arch 2: [2, N, M, heads, window, ctx, hidden,
                                          res_blocks, group count, groups...]
  arch 1: <conv>.weight/.bias f32 OIHW from g_a, g_s, h_a, h_s;
          <gdn>.beta/.gamma f32, effective (bounded) values
  arch 2: every parameter outside the entropy models by its PyTorch
          state_dict name (Conv2d OIHW, Linear out x in, LayerNorm), the
          window attention bias as <attn>.rel_bias f32 (heads, n, n)
  eb.medians           f32 [N]
  eb.offsets           i32 [N]   first symbol of each channel's table
  eb.cdf_len           i32 [N]   entries per CDF (n + 2)
  eb.cdfs              i32 []    all CDFs back to back
  gc.scale_table       f32 [S]
  gc.offsets, gc.cdf_len, gc.cdfs   likewise, one CDF per table scale
"""

from __future__ import annotations

import argparse
import copy
import hashlib
import struct

import numpy as np
import torch

from .model import load_checkpoint

MAGIC = b"NICW"
VERSION = 1
_DTYPES = {np.dtype(np.float32): 0, np.dtype(np.int32): 1,
           np.dtype(np.int8): 2, np.dtype(np.int64): 3}


@torch.no_grad()
def build_tables(model):
    """Integer coding tables; deterministic for a given set of weights."""
    model = copy.deepcopy(model).cpu().eval()
    med, eb_off, eb_cdfs = model.entropy_bottleneck.build_tables()
    scales, gc_off, gc_cdfs = model.gaussian.build_tables()
    return {"eb_medians": med, "eb_offsets": eb_off, "eb_cdfs": eb_cdfs,
            "scale_table": scales, "gc_offsets": gc_off, "gc_cdfs": gc_cdfs}


def _flat(cdfs):
    return (np.array([len(c) for c in cdfs], dtype=np.int32),
            np.concatenate([np.asarray(c, dtype=np.int32) for c in cdfs]))


@torch.no_grad()
def collect(model, tables=None):
    model = copy.deepcopy(model).cpu().eval()
    tables = tables or build_tables(model)
    out = [("meta", np.array(model.meta(), dtype=np.int32))]
    out += [(n, t.detach().float().numpy()) for n, t in model.export_tensors()]
    eb_len, eb_cdfs = _flat(tables["eb_cdfs"])
    gc_len, gc_cdfs = _flat(tables["gc_cdfs"])
    out += [
        ("eb.medians", tables["eb_medians"]),
        ("eb.offsets", tables["eb_offsets"]),
        ("eb.cdf_len", eb_len),
        ("eb.cdfs", eb_cdfs),
        ("gc.scale_table", tables["scale_table"]),
        ("gc.offsets", tables["gc_offsets"]),
        ("gc.cdf_len", gc_len),
        ("gc.cdfs", gc_cdfs),
    ]
    return [(n, np.ascontiguousarray(a, dtype=a.dtype.newbyteorder("<"))) for n, a in out]


def serialize(tensors):
    buf = bytearray(MAGIC)
    buf += struct.pack("<II", VERSION, len(tensors))
    for name, arr in tensors:
        dt = _DTYPES[np.dtype(arr.dtype.name)]
        raw = name.encode("ascii")
        buf += struct.pack("<H", len(raw)) + raw
        buf += struct.pack("<BB", dt, arr.ndim)
        buf += struct.pack("<%dI" % arr.ndim, *arr.shape)
        buf += arr.tobytes()
    return bytes(buf)


def model_id(blob):
    return hashlib.sha256(blob).digest()[:8]


def export_bytes(model, tables=None):
    return serialize(collect(model, tables))


def main():
    ap = argparse.ArgumentParser(description="export a NIC checkpoint for the C decoder")
    ap.add_argument("checkpoint")
    ap.add_argument("output")
    args = ap.parse_args()
    model, _ = load_checkpoint(args.checkpoint)
    blob = export_bytes(model)
    with open(args.output, "wb") as f:
        f.write(blob)
    print("%s: %d bytes, model id %s" % (args.output, len(blob), model_id(blob).hex()))


if __name__ == "__main__":
    main()
