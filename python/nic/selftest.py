"""Quick checks that need no dataset:  python3 -m nic.selftest"""

from __future__ import annotations

import os
import random
import sys
import tempfile

import numpy as np
import torch
from PIL import Image

from .codec import Codec
from .entropy import TOTAL, pmf_to_cdf
from .export import export_bytes, model_id
from .model import MeanScaleHyperprior
from . import prepare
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


def _photo(rng, h, w):
    """Smooth random field with edges: hashes differ between seeds."""
    small = rng.random((h // 32 + 2, w // 32 + 2, 3))
    img = Image.fromarray((small * 255).astype(np.uint8)).resize((w, h), Image.BICUBIC)
    a = np.asarray(img).astype(np.int16) + rng.integers(-6, 7, (h, w, 3))
    return Image.fromarray(np.clip(a, 0, 255).astype(np.uint8))


def test_prepare():
    rng = random.Random(3)
    for length, tile in ((1020, 512), (512, 512), (1500, 512), (300, 512), (2040, 256)):
        starts = prepare.tile_starts(length, tile)
        assert starts[0] == 0 and (length < tile or starts[-1] + tile == length), (length, starts)
        assert all(b - a <= tile for a, b in zip(starts, starts[1:])), "gap between tiles"

    stored = [rng.getrandbits(64) for _ in range(3000)]
    for maxdist in (0, 3, 6):
        index = prepare.HashIndex(maxdist)
        for h in stored:
            index.add(h)
        for _ in range(300):
            q = rng.choice(stored)
            for b in rng.sample(range(64), rng.randrange(0, 9)):
                q ^= 1 << b
            brute = any(prepare.hamming(q, h) <= maxdist for h in stored)
            assert (index.near(q) is not None) == brute, "band index disagrees with brute force"

    nrng = np.random.default_rng(5)
    with tempfile.TemporaryDirectory() as tmp:
        src, ev, dst = (os.path.join(tmp, d) for d in ("src", "eval", "dst"))
        for d in (src, ev):
            os.makedirs(d)
        for i in range(4):
            _photo(nrng, 700, 1100).save(os.path.join(src, "p%d.png" % i))
        base = Image.open(os.path.join(src, "p0.png"))
        base.save(os.path.join(src, "p0_copy.jpg"), quality=95)              # near duplicate
        base.resize((550, 350), Image.LANCZOS).save(os.path.join(ev, "e.png"))  # test picture
        _photo(nrng, 700, 1100).save(os.path.join(src, "p9_low.jpg"), quality=40)
        Image.new("RGB", (600, 600), (90, 120, 200)).save(os.path.join(src, "sky.png"))

        argv = sys.argv
        sys.argv = ["prepare", dst, src, "--exclude", ev, "--tile", "256", "--jobs", "2"]
        try:
            prepare.main()
        finally:
            sys.argv = argv
        with open(os.path.join(dst, "manifest.tsv")) as f:
            rows = [line.rstrip("\n").split("\t") for line in f][1:]
        sources = {os.path.basename(r[1]) for r in rows}
        assert sources == {"p1.png", "p2.png", "p3.png"}, sources
        for name, _, scale, box in rows:
            x0, y0, x1, y1 = map(int, box.split(","))
            assert Image.open(os.path.join(dst, name)).size == (256, 256) == (x1 - x0, y1 - y0)
            assert 0.5 <= float(scale) <= 1.0
    print("prepare: tiling, hash index, eval exclusion, dedupe, filters ok")


if __name__ == "__main__":
    test_prepare()
    test_rans()
    test_train_step()
    test_codec()
