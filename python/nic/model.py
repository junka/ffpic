"""NIC models.

Both share the hyperprior skeleton: g_a -> y, h_a -> z (factorised entropy
model), h_s(z_hat) -> hyper features, y coded with a Gaussian whose mean and
scale come from the hyper features (and, in arch 2, from already decoded y),
g_s(y_hat) -> picture.

Coding goes through code_y(y, hyper, coder), one function for both sides:
the encoder passes y and a coder that writes symbols, the decoder passes None
and a coder that reads them, so the two cannot disagree on the order or on
which table codes which symbol.

arch 1, MeanScaleHyperprior (stage 0)
  g_a: 3 x [conv5x5/2, GDN], conv5x5/2          -> y (M ch, /16)
  g_s: 3 x [subpel, IGDN], subpel
  hyper: mean and scale directly; y coded channel, row, column

arch 2, GroupedHyperprior (stage 1), "MTP" entropy model
  g_a: 3 x [conv5x5/2, 3 x ResBottleneck], conv5x5/2, 2 x SwinBlock
  g_s: 2 x SwinBlock, 3 x [subpel, 3 x ResBottleneck], subpel
  y is split into channel groups (e.g. 16, 16, 32, 64, 64), each in two
  checkerboard halves: 10 steps per picture, each step one light head over
  shared features, instead of one network pass per latent:
    trunk   = h_s(z_hat), computed once (2M channels)
    chan_k  = cc_k(y_hat of groups < k)            channel context
    head_k  = 1x1 convs on [trunk, chan_k, spat]   -> mean, scale of group k
    anchors ((row + col) even):  spat = 0
    the rest:                    spat = sc_k(y_hat of group k anchors), 5x5
  y coded group by group, anchors then the rest, each channel, row, column.
"""

from __future__ import annotations

import torch
import torch.nn as nn
import torch.nn.functional as F

from .entropy import EntropyBottleneck, GaussianConditional
from .layers import GDN, ResBottleneck, SubpelConv, SwinBlock, conv

ARCH_MEAN_SCALE = 1
ARCH_GROUPED = 2
ALIGN = 64


class _Base(nn.Module):
    """Pieces common to both architectures."""

    def aux_parameters(self):
        return [self.entropy_bottleneck.quantiles]

    def main_parameters(self):
        aux = {id(p) for p in self.aux_parameters()}
        return [p for p in self.parameters() if id(p) not in aux]

    def forward(self, x):
        y = self.g_a(x)
        z = self.h_a(y)
        z_hat, z_lik = self.entropy_bottleneck(z)
        y_hat, y_lik = self.y_likelihoods(y, self.h_s(z_hat))
        return {"x_hat": self.g_s(y_hat), "likelihoods": {"y": y_lik, "z": z_lik}}

    def _quant_step(self, y, mean, scale, coder):
        """Code one subset: y (or None), mean, scale of equal shape -> y_hat."""
        idx = self.gaussian.scale_index(scale)
        q = torch.round(y - mean) if y is not None else None
        return coder.code(q, idx) + mean


class MeanScaleHyperprior(_Base):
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

    def config(self):
        return {"N": self.N, "M": self.M}

    def meta(self):
        return [self.arch_id, self.N, self.M]

    def y_likelihoods(self, y, hyper):
        mean, scale = hyper.chunk(2, dim=1)
        return self.gaussian(y, mean, scale)

    def code_y(self, y, hyper, coder, scale_net=None):
        # scale_net is an arch 2 concept; arch 1 takes its mean/scale straight
        # from the hyperprior, so the argument is accepted and ignored.
        mean, scale = hyper.chunk(2, dim=1)
        return self._quant_step(y, mean, scale, coder)

    def export_tensors(self):
        out = []
        for part in ("g_a", "g_s", "h_a", "h_s"):
            for name, mod in getattr(self, part).named_modules():
                full = "%s.%s" % (part, name)
                if isinstance(mod, nn.Conv2d):
                    out.append((full + ".weight", mod.weight))
                    out.append((full + ".bias", mod.bias))
                elif isinstance(mod, GDN):
                    beta, gamma = mod.effective()
                    out.append((full + ".beta", beta))
                    out.append((full + ".gamma", gamma))
        return out


def default_groups(M):
    """Channel groups, small first so the context builds up early (ELIC)."""
    if M == 192:
        return [16, 16, 32, 64, 64]
    if M == 320:
        return [16, 16, 32, 64, 192]
    g = [M // 12, M // 12, M // 6, M // 3]
    if min(g) < 1:
        raise ValueError("M=%d too small for default groups" % M)
    return g + [M - sum(g)]


def anchor_mask(h, w, device=None):
    """True on checkerboard anchors, (row + col) even."""
    r = torch.arange(h, device=device)[:, None]
    c = torch.arange(w, device=device)[None, :]
    return (r + c) % 2 == 0


class GroupedHyperprior(_Base):
    arch_id = ARCH_GROUPED

    def __init__(self, N=128, M=192, groups=None, heads=8, window=8, ctx=64, hidden=None,
                 res_blocks=3):
        super().__init__()
        groups = list(groups or default_groups(M))
        if sum(groups) != M or min(groups) < 1:
            raise ValueError("groups %s do not split M=%d" % (groups, M))
        hidden = hidden or M
        self.N, self.M, self.groups = N, M, groups
        self.heads, self.window, self.ctx, self.hidden = heads, window, ctx, hidden
        self.res_blocks = res_blocks

        def res(ch):
            return [ResBottleneck(ch) for _ in range(res_blocks)]

        def swin(ch):
            return [SwinBlock(ch, heads, window, shift=False), SwinBlock(ch, heads, window, shift=True)]

        self.g_a = nn.Sequential(
            conv(3, N), *res(N),
            conv(N, N), *res(N),
            conv(N, N), *res(N),
            conv(N, M), *swin(M),
        )
        self.g_s = nn.Sequential(
            *swin(M),
            SubpelConv(M, N), *res(N),
            SubpelConv(N, N), *res(N),
            SubpelConv(N, N), *res(N),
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
        self.cc = nn.ModuleList()
        self.sc = nn.ModuleList()
        self.head = nn.ModuleList()
        for k, g in enumerate(groups):
            if k:
                self.cc.append(nn.Sequential(
                    conv(sum(groups[:k]), ctx, 3, 1), nn.ReLU(inplace=True),
                    conv(ctx, ctx, 3, 1)))
            self.sc.append(conv(g, ctx, 5, 1))
            cin = 2 * M + (ctx if k else 0) + ctx
            self.head.append(nn.Sequential(
                conv(cin, hidden, 1, 1), nn.ReLU(inplace=True),
                conv(hidden, hidden, 1, 1), nn.ReLU(inplace=True),
                conv(hidden, 2 * g, 1, 1)))
        self.entropy_bottleneck = EntropyBottleneck(N)
        self.gaussian = GaussianConditional()

    def config(self):
        return {"N": self.N, "M": self.M, "groups": self.groups, "heads": self.heads,
                "window": self.window, "ctx": self.ctx, "hidden": self.hidden,
                "res_blocks": self.res_blocks}

    def meta(self):
        return [self.arch_id, self.N, self.M, self.heads, self.window, self.ctx,
                self.hidden, self.res_blocks, len(self.groups)] + self.groups

    def coding_steps(self):
        return 2 * len(self.groups)

    def _params(self, k, ctx, spat):
        return self.head[k](torch.cat(ctx + [spat], dim=1)).chunk(2, dim=1)

    def y_likelihoods(self, y, hyper):
        """Training / evaluation: every step runs over the whole map, then the
        anchor or non-anchor half of its output is kept."""
        b, _, h, w = y.shape
        a = anchor_mask(h, w, y.device).to(y.dtype)[None, None]
        zero = y.new_zeros(b, self.ctx, h, w)
        hats, liks = [], []
        for k, yk in enumerate(y.split(self.groups, dim=1)):
            ctx = [hyper] + ([self.cc[k - 1](torch.cat(hats, dim=1))] if k else [])
            mean, scale = self._params(k, ctx, zero)
            hat_a, lik_a = self.gaussian(yk, mean, scale)
            mean, scale = self._params(k, ctx, self.sc[k](hat_a * a))
            hat_n, lik_n = self.gaussian(yk, mean, scale)
            hats.append(hat_a * a + hat_n * (1 - a))
            liks.append(lik_a * a + lik_n * (1 - a))
        return torch.cat(hats, dim=1), torch.cat(liks, dim=1)

    def code_y(self, y, hyper, coder, scale_net=None):
        """Code the latents y through the grouped entropy model.

        scale_net: an intscale.IntScaleModel.  When given, h_s is skipped (the
        caller passes z_hat as `hyper`) and cc / sc / the heads run as integer
        networks, so the scales that pick the CDF tables are identical across
        platforms.  When None (the float reference path) everything is float.
        """
        if hyper.shape[0] != 1:
            raise ValueError("coding works on one picture at a time")
        _, _, h, w = hyper.shape
        halves = (anchor_mask(h, w, hyper.device), ~anchor_mask(h, w, hyper.device))
        zero = hyper.new_zeros(1, self.ctx, h, w)
        hats, start = [], 0
        for k, g in enumerate(self.groups):
            if scale_net is not None:
                ctx = [hyper]
                if k:
                    ctx.append(scale_net.chan_context(k, hats))
            else:
                ctx = [hyper] + ([self.cc[k - 1](torch.cat(hats, dim=1))] if k else [])
            hat = hyper.new_zeros(1, g, h, w)
            for half, m in enumerate(halves):
                if scale_net is not None:
                    spat = zero if half == 0 else scale_net.spatial_context(k, hat * halves[0])
                    mean, scale = scale_net.params(k, ctx + [spat])
                else:
                    spat = zero if half == 0 else self.sc[k](hat * halves[0])
                    mean, scale = self._params(k, ctx, spat)
                ys = y[0, start:start + g][:, m] if y is not None else None
                hat[0][:, m] = self._quant_step(ys, mean[0][:, m], scale[0][:, m], coder)
            hats.append(hat)
            start += g
        return torch.cat(hats, dim=1)

    def export_tensors(self):
        """Every parameter outside the entropy models, by state_dict name.
        Window attention is written as its dense (heads, n, n) bias."""
        out = []
        modules = dict(self.named_modules())
        for name, t in self.state_dict().items():
            if name.startswith(("entropy_bottleneck.", "gaussian.")):
                continue
            if name.endswith(".rel_table"):
                owner = name[: -len(".rel_table")]
                out.append((owner + ".rel_bias", modules[owner].rel_bias()))
                continue
            out.append((name, t))
        return out


ARCHS = {ARCH_MEAN_SCALE: MeanScaleHyperprior, ARCH_GROUPED: GroupedHyperprior}
ARCH_NAMES = {"hyperprior": ARCH_MEAN_SCALE, "grouped": ARCH_GROUPED}


def build_model(arch, **config):
    return ARCHS[arch](**config)


def pad_to_align(x, align=ALIGN):
    """Replicate-pad (B, C, H, W) on the right and bottom to a multiple of align."""
    h, w = x.shape[-2:]
    ph, pw = (-h) % align, (-w) % align
    if ph == 0 and pw == 0:
        return x
    return F.pad(x, (0, pw, 0, ph), mode="replicate")


def save_checkpoint(path, model, **extra):
    torch.save({"arch": model.arch_id, "config": model.config(),
                "model": model.state_dict(), **extra}, path)


def load_checkpoint(path, map_location="cpu"):
    ckpt = torch.load(path, map_location=map_location)
    arch = ckpt.get("arch")
    if arch not in ARCHS:
        raise ValueError("unknown arch %r in %s" % (arch, path))
    config = ckpt.get("config") or {"N": ckpt["N"], "M": ckpt["M"]}
    model = build_model(arch, **config)
    model.load_state_dict(ckpt["model"])
    return model, ckpt
