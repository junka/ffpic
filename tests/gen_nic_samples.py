#!/usr/bin/env python3
"""Generate the NIC decoder samples in tests/data from python/nic.

  nic_tiny.bin   a tiny model (N=8, M=12) exported by nic.export
  nic_tiny.nic   a 150x100 picture coded by nic.codec with that model
  nic_tiny.rgb   the Python decoder's output, raw RGB, 150*100*3 bytes

The model is trained for a few hundred steps on synthetic pictures, enough
for its scales to spread over many tables and for some symbols to escape.
Regenerate with

    python3 tests/gen_nic_samples.py

Needs torch, numpy and pillow (python/nic/requirements.txt).  The files are
golden data: regenerating gives different weights, so commit all three.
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
from nic.model import MeanScaleHyperprior  # noqa: E402

W, H = 150, 100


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
    torch.manual_seed(7)
    rng = np.random.default_rng(7)
    model = MeanScaleHyperprior(N=8, M=12)
    opt = torch.optim.Adam(model.main_parameters(), lr=1e-3)
    aux_opt = torch.optim.Adam(model.aux_parameters(), lr=1e-2)
    for _ in range(300):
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
    with open(os.path.join(DATA, "nic_tiny.bin"), "wb") as f:
        f.write(export_bytes(model, codec.tables))
    with open(os.path.join(DATA, "nic_tiny.nic"), "wb") as f:
        f.write(data)
    with open(os.path.join(DATA, "nic_tiny.rgb"), "wb") as f:
        f.write(dec.tobytes())

    print("model id %s, stream %d bytes, %.3f bpp" % (codec.id.hex(), len(data), len(data) * 8 / (W * H)))


if __name__ == "__main__":
    main()
