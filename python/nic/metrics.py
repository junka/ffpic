"""Fidelity metrics: SSIM and MS-SSIM, in torch, no extra dependency.

Conventions follow the image-compression literature (Wang et al. 2004 for
MS-SSIM, pytorch_msssim as the reference implementation):

- 11 x 11 Gaussian window, sigma 1.5, valid convolution;
- SSIM constants (0.01 L)^2 and (0.03 L)^2 with L = data_range;
- MS-SSIM averages 5 scales, luma-weighted, downsampled 2x by average
  pooling between scales, weights 0.0448 0.2856 0.3001 0.2363 0.1333.

Each metric is computed per channel and then averaged, so a (B, C, H, W)
batch gives one value per picture.  When a picture is too small for every
scale, the weights of the scales that fit are renormalised.
"""

from __future__ import annotations

import torch
import torch.nn.functional as F

MS_WEIGHTS = (0.0448, 0.2856, 0.3001, 0.2363, 0.1333)


def _gaussian_window(size, sigma, device, dtype):
    x = torch.arange(size, device=device, dtype=dtype) - (size - 1) / 2
    g = torch.exp(-(x ** 2) / (2.0 * sigma ** 2))
    g = g / g.sum()
    return (g[:, None] * g[None, :])[None, None]


def _filter(x, window):
    """Valid correlation with the same window on every channel."""
    c = x.shape[1]
    return F.conv2d(x, window.expand(c, 1, *window.shape[-2:]), groups=c)


def _ssim_cs(a, b, window, c1, c2):
    """Per-channel mean SSIM and contrast-structure terms, shape (B, C)."""
    mu_a, mu_b = _filter(a, window), _filter(b, window)
    var_a = _filter(a * a, window) - mu_a ** 2
    var_b = _filter(b * b, window) - mu_b ** 2
    cov = _filter(a * b, window) - mu_a * mu_b
    ssim = ((2 * mu_a * mu_b + c1) * (2 * cov + c2)) / (
        (mu_a ** 2 + mu_b ** 2 + c1) * (var_a + var_b + c2))
    cs = (2 * cov + c2) / (var_a + var_b + c2)
    return ssim.mean(dim=(2, 3)), cs.mean(dim=(2, 3))


def _check(a, b):
    if a.shape != b.shape:
        raise ValueError("shapes differ: %s vs %s" % (tuple(a.shape), tuple(b.shape)))
    if a.shape[-1] < 11 or a.shape[-2] < 11:
        raise ValueError("SSIM needs pictures of at least 11 x 11, got %s" % (tuple(a.shape),))


def _scales(a, b, data_range):
    """Per-scale (ssim, cs), coarse scales last, stopping when too small.

    At most len(MS_WEIGHTS) scales, as in the reference implementations.
    Both are mean-over-pixels tensors of shape (B, C).
    """
    win = _gaussian_window(11, 1.5, a.device, a.dtype)
    c1, c2 = (0.01 * data_range) ** 2, (0.03 * data_range) ** 2
    for i in range(len(MS_WEIGHTS)):
        s, c = _ssim_cs(a, b, win, c1, c2)
        yield s, c
        if i == len(MS_WEIGHTS) - 1:
            return
        if a.shape[-1] // 2 < 11 or a.shape[-2] // 2 < 11:
            return
        a, b = F.avg_pool2d(a, 2), F.avg_pool2d(b, 2)


def _weights(n, ref):
    w = torch.tensor(MS_WEIGHTS[:n], dtype=ref.dtype, device=ref.device)
    return w / w.sum()


def ssim(a, b, data_range=255.0):
    """Mean SSIM per picture, shape (B,), input (B, C, H, W) in data_range units."""
    _check(a, b)
    win = _gaussian_window(11, 1.5, a.device, a.dtype)
    c1, c2 = (0.01 * data_range) ** 2, (0.03 * data_range) ** 2
    s, _ = _ssim_cs(a, b, win, c1, c2)
    return s.mean(dim=1)


def ms_ssim(a, b, data_range=255.0):
    """MS-SSIM per picture, shape (B,), input (B, C, H, W) in data_range units.

    Scales that a small picture cannot produce are dropped and the remaining
    weights renormalised (standard implementations raise instead).
    """
    _check(a, b)
    pairs = list(_scales(a, b, data_range))
    # A picture can lose contrast structure early in training (negative CS);
    # the standard non-negative clamp keeps the fractional power finite.
    cs = torch.stack([c.clamp(0.0, 1.0) for _, c in pairs], dim=0)
    ss = torch.stack([s for s, _ in pairs], dim=0)
    ss[-1] = ss[-1].clamp(0.0, 1.0)
    w = _weights(len(pairs), a)
    return ((cs ** w[:, None, None]).prod(dim=0) * ss[-1] ** w[-1]).mean(dim=1)


_LOSS_EPS = 1e-6


def ms_ssim_loss(a, b, data_range=1.0, eps=_LOSS_EPS):
    """Per-picture 1 - MS-SSIM, differentiable, shape (B,).

    The reported ms_ssim() clamps a collapsed contrast term to zero, which
    leaves no gradient to push it back up and makes cs ** w infinite in
    slope as cs -> 0.  Here the small eps inside the power keeps the slope
    finite and non-zero there; away from the initial noise the value matches
    ms_ssim() to better than 1e-6.  No upper clamp: a contrast term above 1
    is not a failure and should still pass gradient.
    """
    _check(a, b)
    pairs = list(_scales(a, b, data_range))
    cs = torch.stack([c.relu() for _, c in pairs], dim=0)
    ss = torch.stack([s for s, _ in pairs], dim=0)
    w = _weights(len(pairs), a)
    val = ((cs + eps) ** w[:, None, None]).prod(dim=0) * (ss[-1].relu() + eps) ** w[-1]
    return 1.0 - val.mean(dim=1)


def psnr(a, b, data_range=255.0):
    """Mean PSNR per picture, shape (B,)."""
    mse = ((a - b) ** 2).mean(dim=(1, 2, 3))
    return 10.0 * torch.log10(data_range ** 2 / mse.clamp(min=1e-10))
