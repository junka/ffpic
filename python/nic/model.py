"""Stage 0: mean-scale hyperprior (Balle 2018, Minnen 2018 without context).

The C decoder hard-codes this topology (arch id 1); the exporter writes only
weights and tables.

  g_a: 3 x [conv5x5/2, GDN], conv5x5/2              -> y (M ch, /16)
  h_a: conv3x3, ReLU, conv5x5/2, ReLU, conv5x5/2    -> z (N ch, /64)
  h_s: subpel, ReLU, subpel, ReLU, conv3x3          -> mean, scale of y
  g_s: 3 x [subpel, IGDN], subpel                   -> x_hat
"""

from __future__ import annotations

import torch
import torch.nn as nn
import torch.nn.functional as F

from .entropy import EntropyBottleneck, GaussianConditional
from .layers import GDN, SubpelConv, conv

ARCH_MEAN_SCALE = 1
ALIGN = 64


class MeanScaleHyperprior(nn.Module):
    arch_id = ARCH_MEAN_SCALE

    def __init__(self, N=128, M=192):
        super().__init__()
        self.N, self.M = N, M
        self.g_a = nn.Sequential(
            conv(3, N), GDN(N),
            conv(N, N), GDN(N),
            conv(N, N), GDN(N),
            conv(N, M),
        )
        self.g_s = nn.Sequential(
            SubpelConv(M, N), GDN(N, inverse=True),
            SubpelConv(N, N), GDN(N, inverse=True),
            SubpelConv(N, N), GDN(N, inverse=True),
            SubpelConv(N, 3),
        )
        self.h_a = nn.Sequential(
            conv(M, N, 3, 1), nn.ReLU(inplace=True),
            conv(N, N), nn.ReLU(inplace=True),
            conv(N, N),
        )
        self.h_s = nn.Sequential(
            SubpelConv(N, N), nn.ReLU(inplace=True),
            SubpelConv(N, N * 3 // 2), nn.ReLU(inplace=True),
            conv(N * 3 // 2, 2 * M, 3, 1),
        )
        self.entropy_bottleneck = EntropyBottleneck(N)
        self.gaussian = GaussianConditional()

    def forward(self, x):
        y = self.g_a(x)
        z = self.h_a(y)
        z_hat, z_lik = self.entropy_bottleneck(z)
        mean, scale = self.h_s(z_hat).chunk(2, dim=1)
        y_hat, y_lik = self.gaussian(y, mean, scale)
        x_hat = self.g_s(y_hat)
        return {"x_hat": x_hat, "likelihoods": {"y": y_lik, "z": z_lik}}

    def aux_parameters(self):
        return [self.entropy_bottleneck.quantiles]

    def main_parameters(self):
        aux = {id(p) for p in self.aux_parameters()}
        return [p for p in self.parameters() if id(p) not in aux]


def pad_to_align(x, align=ALIGN):
    """Replicate-pad (B, C, H, W) on the right and bottom to a multiple of align."""
    h, w = x.shape[-2:]
    ph, pw = (-h) % align, (-w) % align
    if ph == 0 and pw == 0:
        return x
    return F.pad(x, (0, pw, 0, ph), mode="replicate")


def save_checkpoint(path, model, **extra):
    torch.save({"arch": model.arch_id, "N": model.N, "M": model.M,
                "model": model.state_dict(), **extra}, path)


def load_checkpoint(path, map_location="cpu"):
    ckpt = torch.load(path, map_location=map_location)
    if ckpt.get("arch") != ARCH_MEAN_SCALE:
        raise ValueError("unknown arch %r in %s" % (ckpt.get("arch"), path))
    model = MeanScaleHyperprior(ckpt["N"], ckpt["M"])
    model.load_state_dict(ckpt["model"])
    return model, ckpt
