"""Building blocks chosen to be easy to port to hand-written C."""

import torch
import torch.nn as nn
import torch.nn.functional as F


class _LowerBound(torch.autograd.Function):
    """max(x, bound) whose gradient still flows when it pushes x upwards."""

    @staticmethod
    def forward(ctx, x, bound):
        ctx.save_for_backward(x, bound)
        return torch.max(x, bound)

    @staticmethod
    def backward(ctx, grad):
        x, bound = ctx.saved_tensors
        pass_through = (x >= bound) | (grad < 0)
        return pass_through.to(grad.dtype) * grad, None


def lower_bound(x, bound):
    return _LowerBound.apply(x, torch.as_tensor(bound, dtype=x.dtype, device=x.device))


class GDN(nn.Module):
    """Simplified GDN (Johnston et al. 2019).

    forward:  y_i = x_i / (beta_i + sum_j gamma_ij |x_j|)
    inverse:  y_i = x_i * (beta_i + sum_j gamma_ij |x_j|)

    No square or square root, so a fixed-point port is straightforward.  The
    exporter writes the effective (bounded) beta and gamma.
    """

    def __init__(self, ch, inverse=False, beta_min=1e-6, gamma_init=0.1):
        super().__init__()
        self.inverse = inverse
        self.beta_min = beta_min
        self.beta = nn.Parameter(torch.ones(ch))
        self.gamma = nn.Parameter(gamma_init * torch.eye(ch))

    def effective(self):
        return lower_bound(self.beta, self.beta_min), lower_bound(self.gamma, 0.0)

    def forward(self, x):
        beta, gamma = self.effective()
        norm = F.conv2d(x.abs(), gamma[:, :, None, None], beta)
        return x * norm if self.inverse else x / norm


def conv(cin, cout, k=5, stride=2):
    return nn.Conv2d(cin, cout, k, stride=stride, padding=k // 2)


class SubpelConv(nn.Sequential):
    """Conv k x k to cout*r*r channels, then PixelShuffle(r).

    Used instead of transposed convolution: regular memory access for SIMD and
    GPU kernels and no checkerboard artefacts.
    """

    def __init__(self, cin, cout, k=3, r=2):
        super().__init__(nn.Conv2d(cin, cout * r * r, k, padding=k // 2), nn.PixelShuffle(r))


class ResBottleneck(nn.Module):
    """x + conv1x1(relu(conv3x3(relu(conv1x1(x))))), half width inside (ELIC)."""

    def __init__(self, ch):
        super().__init__()
        mid = ch // 2
        self.body = nn.Sequential(
            nn.Conv2d(ch, mid, 1), nn.ReLU(inplace=True),
            nn.Conv2d(mid, mid, 3, padding=1), nn.ReLU(inplace=True),
            nn.Conv2d(mid, ch, 1),
        )

    def forward(self, x):
        return x + self.body(x)


def _relative_index(ws):
    coords = torch.stack(torch.meshgrid(torch.arange(ws), torch.arange(ws), indexing="ij")).flatten(1)
    rel = (coords[:, :, None] - coords[:, None, :]).permute(1, 2, 0) + (ws - 1)
    return rel[..., 0] * (2 * ws - 1) + rel[..., 1]


class WindowAttention(nn.Module):
    """Multi-head self attention inside a ws x ws window, relative position bias."""

    def __init__(self, dim, heads, ws):
        super().__init__()
        if dim % heads:
            raise ValueError("dim %d not divisible by %d heads" % (dim, heads))
        self.heads, self.ws = heads, ws
        self.scale = (dim // heads) ** -0.5
        self.qkv = nn.Linear(dim, 3 * dim)
        self.proj = nn.Linear(dim, dim)
        self.rel_table = nn.Parameter(torch.zeros((2 * ws - 1) ** 2, heads))
        nn.init.trunc_normal_(self.rel_table, std=0.02)
        self.register_buffer("rel_index", _relative_index(ws), persistent=False)

    def rel_bias(self):
        """(heads, n, n) dense bias; the exporter writes this, not the table."""
        n = self.ws * self.ws
        return self.rel_table[self.rel_index.reshape(-1)].reshape(n, n, -1).permute(2, 0, 1)

    def forward(self, x, mask=None):
        b, n, c = x.shape
        qkv = self.qkv(x).reshape(b, n, 3, self.heads, c // self.heads).permute(2, 0, 3, 1, 4)
        q, k, v = qkv[0] * self.scale, qkv[1], qkv[2]
        attn = q @ k.transpose(-2, -1) + self.rel_bias()[None]
        if mask is not None:
            nw = mask.shape[0]
            attn = attn.reshape(b // nw, nw, self.heads, n, n) + mask[None, :, None]
            attn = attn.reshape(b, self.heads, n, n)
        attn = attn.softmax(dim=-1)
        return self.proj((attn @ v).transpose(1, 2).reshape(b, n, c))


def _window_mask(hp, wp, h, w, ws, shift, device):
    """Additive mask (nW, n, n): -100 between shifted regions and on padded keys."""
    if not shift and hp == h and wp == w:
        return None
    label = torch.zeros(hp, wp, device=device)
    if shift:
        cnt = 0
        for hs in (slice(0, -ws), slice(-ws, -shift), slice(-shift, None)):
            for wsl in (slice(0, -ws), slice(-ws, -shift), slice(-shift, None)):
                label[hs, wsl] = cnt
                cnt += 1
    valid = torch.zeros(hp, wp, dtype=torch.bool, device=device)
    valid[:h, :w] = True
    if shift:
        valid = torch.roll(valid, (-shift, -shift), (0, 1))

    def part(t):
        return t.reshape(hp // ws, ws, wp // ws, ws).permute(0, 2, 1, 3).reshape(-1, ws * ws)

    lw, vw = part(label), part(valid)
    bad = (lw[:, None, :] != lw[:, :, None]) | ~vw[:, None, :]
    return torch.zeros(bad.shape, device=device).masked_fill(bad, -100.0)


class SwinBlock(nn.Module):
    """Swin transformer block on (B, C, H, W).

    LayerNorm, window attention (cyclic shift by ws/2 when shift is set),
    LayerNorm, MLP (ratio 2, GELU), both residual.  The map is zero padded to
    a multiple of ws and padded keys are masked.  A map that fits in one
    window is never shifted.
    """

    def __init__(self, dim, heads, ws, shift):
        super().__init__()
        self.ws, self.shift = ws, shift
        self.norm1 = nn.LayerNorm(dim)
        self.attn = WindowAttention(dim, heads, ws)
        self.norm2 = nn.LayerNorm(dim)
        self.mlp = nn.Sequential(nn.Linear(dim, 2 * dim), nn.GELU(), nn.Linear(2 * dim, dim))

    def forward(self, x):
        b, c, h, w = x.shape
        ws = self.ws
        shift = ws // 2 if self.shift and (h > ws or w > ws) else 0
        t = x.permute(0, 2, 3, 1)
        y = F.pad(self.norm1(t), (0, 0, 0, (-w) % ws, 0, (-h) % ws))
        hp, wp = y.shape[1:3]
        if shift:
            y = torch.roll(y, (-shift, -shift), (1, 2))
        win = y.reshape(b, hp // ws, ws, wp // ws, ws, c).permute(0, 1, 3, 2, 4, 5).reshape(-1, ws * ws, c)
        win = self.attn(win, _window_mask(hp, wp, h, w, ws, shift, x.device))
        y = win.reshape(b, hp // ws, wp // ws, ws, ws, c).permute(0, 1, 3, 2, 4, 5).reshape(b, hp, wp, c)
        if shift:
            y = torch.roll(y, (shift, shift), (1, 2))
        t = t + y[:, :h, :w]
        t = t + self.mlp(self.norm2(t))
        return t.permute(0, 3, 1, 2)
