"""Quick checks that need no dataset:  python3 -m nic.selftest"""

from __future__ import annotations

import random

import numpy as np
import torch

from .codec import Codec
from .entropy import TOTAL, pmf_to_cdf
from .export import export_bytes, model_id
from .model import MeanScaleHyperprior
from .rans import RansDecoder, RansEncoder


def test_rans():
    rng = random.Random(1)
    cdfs = []
    for n in (1, 2, 7, 300):
        pmf = [rng.random() ** 4 for _ in range(n)]
        cdfs.append(pmf_to_cdf(pmf, 1e-6))
    for cdf in cdfs:
        assert cdf[0] == 0 and cdf[-1] == TOTAL
        assert all(b > a for a, b in zip(cdf, cdf[1:]))
    msgs = []
    for _ in range(20000):
        cdf = rng.choice(cdfs)
        n = len(cdf) - 2
        v = rng.randrange(n) if rng.random() < 0.97 else rng.choice([-1, -1000, n, n + 70000])
        msgs.append((v, cdf))
    enc = RansEncoder()
    for v, cdf in msgs:
        enc.encode(v, cdf)
    data = enc.finish()
    dec = RansDecoder(data)
    for i, (v, cdf) in enumerate(msgs):
        got = dec.decode(cdf)
        assert got == v, "symbol %d: %d != %d" % (i, got, v)
    print("rans: %d symbols, %d bytes ok" % (len(msgs), len(data)))


def test_codec():
    torch.manual_seed(0)
    model = MeanScaleHyperprior(N=16, M=24).eval()
    codec = Codec(model)
    rng = np.random.default_rng(0)
    yy, xx = np.mgrid[0:70, 0:100]
    rgb = np.stack([xx * 2, yy * 3, (xx + yy)], -1) + rng.integers(0, 20, (70, 100, 3))
    rgb = np.clip(rgb, 0, 255).astype(np.uint8)
    data, recon = codec.encode(rgb)
    out = codec.decode(data)
    assert out.shape == rgb.shape
    assert np.array_equal(out, recon), "decoder disagrees with encoder reconstruction"
    blob = export_bytes(model)
    assert model_id(blob) == codec.id
    print("codec: %d bytes for %dx%d, export %d bytes, id %s ok" % (
        len(data), rgb.shape[1], rgb.shape[0], len(blob), codec.id.hex()))


def test_train_step():
    torch.manual_seed(0)
    model = MeanScaleHyperprior(N=16, M=24).train()
    opt = torch.optim.Adam(model.main_parameters(), lr=1e-4)
    aux_opt = torch.optim.Adam(model.aux_parameters(), lr=1e-3)
    x = torch.rand(2, 3, 64, 64)
    out = model(x)
    bpp = sum(-torch.log2(l).sum() for l in out["likelihoods"].values()) / (2 * 64 * 64)
    loss = 0.013 * 255 ** 2 * torch.mean((out["x_hat"] - x) ** 2) + bpp
    opt.zero_grad()
    loss.backward()
    assert model.entropy_bottleneck.quantiles.grad is None
    opt.step()
    aux = model.entropy_bottleneck.aux_loss()
    aux_opt.zero_grad()
    model.entropy_bottleneck.matrices[0].grad = None
    aux.backward()
    assert model.entropy_bottleneck.matrices[0].grad is None, "aux loss leaked into the density"
    aux_opt.step()
    print("train step: loss %.3f bpp %.3f aux %.1f ok" % (loss.item(), bpp.item(), aux.item()))


if __name__ == "__main__":
    test_rans()
    test_train_step()
    test_codec()
