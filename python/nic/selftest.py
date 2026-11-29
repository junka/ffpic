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
from .layers import SwinBlock, _window_mask
from .model import GroupedHyperprior, MeanScaleHyperprior, pad_to_align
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


def _tiny_grouped():
    return GroupedHyperprior(N=16, M=24, heads=2, window=4, ctx=8, hidden=16, res_blocks=1)


def test_swin():
    torch.manual_seed(0)
    assert _window_mask(8, 8, 8, 8, 4, 0, None) is None
    for hp, wp, h, w, shift in ((8, 8, 8, 8, 2), (8, 12, 6, 9, 0), (8, 12, 6, 9, 2)):
        m = _window_mask(hp, wp, h, w, 4, shift, None)
        assert m.shape == (hp * wp // 16, 16, 16)
        valid = torch.zeros(hp, wp, dtype=torch.bool)
        valid[:h, :w] = True
        if shift:
            valid = torch.roll(valid, (-shift, -shift), (0, 1))
        valid = valid.reshape(hp // 4, 4, wp // 4, 4).permute(0, 2, 1, 3).reshape(-1, 16)
        diag = torch.diagonal(m, dim1=1, dim2=2)
        assert (diag[valid] == 0).all(), "a real query cannot see itself"
        assert (m.transpose(1, 2)[~valid] != 0).all(), "a padded key is visible"
    for shift in (False, True):
        blk = SwinBlock(8, 2, 4, shift).eval()
        x = torch.randn(2, 8, 6, 9)
        y = blk(x)
        assert y.shape == x.shape and torch.isfinite(y).all()
        # the padded border must not leak in: the left 4 x 4 corner of a map
        # that is cut down sees the same keys only without shift
        if not shift:
            assert torch.allclose(blk(x[..., :4, :4])[..., :4, :4], y[..., :4, :4], atol=1e-5)
    print("swin: masks, padding, shift ok")


def test_grouped():
    torch.manual_seed(0)
    model = _tiny_grouped()
    opt = torch.optim.Adam(model.main_parameters(), lr=1e-4)
    x = torch.rand(2, 3, 64, 64)
    out = model(x)
    assert out["x_hat"].shape == x.shape
    assert out["likelihoods"]["y"].shape == (2, 24, 4, 4)
    bpp = sum(-torch.log2(l).sum() for l in out["likelihoods"].values()) / (2 * 64 * 64)
    loss = 0.013 * 255 ** 2 * torch.mean((out["x_hat"] - x) ** 2) + bpp
    opt.zero_grad()
    loss.backward()
    assert all(p.grad is not None for p in model.head.parameters()), "a head got no gradient"
    opt.step()

    model.eval()
    codec = Codec(model)
    nrng = np.random.default_rng(1)
    rgb = np.asarray(_photo(nrng, 90, 140))
    data, recon = codec.encode(rgb)
    assert np.array_equal(codec.decode(data), recon), "grouped decoder disagrees with encoder"
    with torch.no_grad():
        xp = pad_to_align(torch.from_numpy(rgb.copy()).permute(2, 0, 1)[None].float() / 255)
        ev = model(xp)
    est = float(sum(-torch.log2(l).sum() for l in ev["likelihoods"].values()))
    print("grouped: %d coding steps, %.0f bits estimated, %d coded, %.1fk params ok" % (
        model.coding_steps(), est, (len(data) - 26) * 8,
        sum(p.numel() for p in model.parameters()) / 1e3))


if __name__ == "__main__":
    test_prepare()
    test_rans()
    test_train_step()
    test_codec()
    test_swin()
    test_grouped()
