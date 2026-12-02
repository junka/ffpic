#!/usr/bin/env python3
"""Generate the arch 2 (grouped) format samples for the C format test.

  nic_grouped.bin   a tiny GroupedHyperprior exported by nic.export
  nic_grouped.nic   a 96x64 picture coded with it, so the header fields and
                    the two rANS stream lengths are real
  nic_grouped.rgb   the Python decoder's output, for symmetry with nic_tiny

The C side does not decode arch 2 yet; these files exist so the format test
can check that the C parser reads the same header fields and the same tensor
directory as Python wrote, and that nic_model_load() reports the arch.  The
model is trained for a few hundred steps only to give the tables realistic
scale spreads.

Regenerate with

    python3 tests/gen_nic_grouped_samples.py
"""

import os
import sys

import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
sys.path.insert(0, os.path.join(HERE, "..", "python"))

from nic.codec import Codec  # noqa: E402
from nic.export import export_bytes  # noqa: E402
from nic.model import GroupedHyperprior  # noqa: E402

W, H = 96, 64


def picture(rng, h, w):
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    fx, fy, ph = rng.uniform(0.02, 0.3, 3)
    a = np.stack([
        np.sin(xx * fx + ph) * 0.4 + 0.5,
        np.cos(yy * fy) * 0.4 + 0.5,
        (xx + yy) / (h + w),
    ], -1)
    a += rng.normal(0, 0.03, a.shape)
    return np.clip(a, 0, 1)


def main():
    torch.manual_seed(11)
    rng = np.random.default_rng(11)
    model = GroupedHyperprior(N=8, M=12, groups=[4, 8], heads=2, window=4,
                              ctx=8, hidden=16, res_blocks=1)
    opt = torch.optim.Adam(model.main_parameters(), lr=1e-3)
    aux_opt = torch.optim.Adam(model.aux_parameters(), lr=1e-2)
    for _ in range(200):
        x = torch.tensor(np.stack([picture(rng, 64, 64) for _ in range(4)]),
                         dtype=torch.float32).permute(0, 3, 1, 2)
        out = model(x)
        bpp = sum(-torch.log2(l).sum() for l in out["likelihoods"].values()) / (4 * 64 * 64)
        loss = 0.05 * 255 ** 2 * torch.mean((out["x_hat"] - x) ** 2) + bpp
        opt.zero_grad()
        loss.backward()
        opt.step()
        aux = model.entropy_bottleneck.aux_loss()
        aux_opt.zero_grad()
        aux.backward()
        aux_opt.step()
    model.eval()

    codec = Codec(model)
    rgb = (picture(rng, H, W) * 255).round().astype(np.uint8)
    data, _ = codec.encode(rgb)
    dec = codec.decode(data)

    os.makedirs(DATA, exist_ok=True)
    with open(os.path.join(DATA, "nic_grouped.bin"), "wb") as f:
        f.write(export_bytes(model, codec.tables))
    with open(os.path.join(DATA, "nic_grouped.nic"), "wb") as f:
        f.write(data)
    with open(os.path.join(DATA, "nic_grouped.rgb"), "wb") as f:
        f.write(dec.tobytes())

    print("model id %s, stream %d bytes, %.3f bpp, %d coding steps" % (
        codec.id.hex(), len(data), len(data) * 8 / (W * H), model.coding_steps()))

    # Same model, but coded through the integer scale path: a second sample
    # pair whose stream only decodes correctly if the C int8 path matches
    # Python's.  Calibration uses a few synthetic pictures.
    from nic.intscale import IntScaleModel, export_scale_net_bytes
    calib = [(picture(rng, 64, 96) * 255).round().astype(np.uint8) for _ in range(3)]
    ism = IntScaleModel(model).calibrate(calib)
    icodec = Codec(model, scale_net=ism)
    idata, _ = icodec.encode(rgb)
    idec = icodec.decode(idata)
    with open(os.path.join(DATA, "nic_grouped_int.bin"), "wb") as f:
        f.write(export_bytes(model, icodec.tables) + export_scale_net_bytes(ism))
    with open(os.path.join(DATA, "nic_grouped_int.nic"), "wb") as f:
        f.write(idata)
    with open(os.path.join(DATA, "nic_grouped_int.rgb"), "wb") as f:
        f.write(idec.tobytes())
    print("int scale path: stream %d bytes, %.3f bpp, id %s" % (
        len(idata), len(idata) * 8 / (W * H), icodec.id.hex()))

    # Quantised decoder export: g_a/h_a dropped, 4D conv weights int8 with a
    # per-channel scale.  Smallest .bin; exercises the loader's wq/wscale path.
    qcodec = Codec(model, scale_net=ism, decoder=True, quantise=True)
    qdata, _ = qcodec.encode(rgb)
    qdec = qcodec.decode(qdata)
    with open(os.path.join(DATA, "nic_grouped_q.bin"), "wb") as f:
        f.write(export_bytes(model, qcodec.tables, decoder=True, quantise=True)
                + export_scale_net_bytes(ism))
    with open(os.path.join(DATA, "nic_grouped_q.nic"), "wb") as f:
        f.write(qdata)
    with open(os.path.join(DATA, "nic_grouped_q.rgb"), "wb") as f:
        f.write(qdec.tobytes())
    print("quantised: stream %d bytes, id %s" % (len(qdata), qcodec.id.hex()))


if __name__ == "__main__":
    main()
