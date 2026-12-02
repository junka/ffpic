"""Integer (fixed-point) layers for the scale path, so C and PyTorch pick the
same CDF table without relying on float agreement.

Only the networks that produce a *scale* need this: h_s, cc, sc and the group
heads.  They are made of Conv2d, ReLU and PixelShuffle, all of which have an
exact integer form:

    y = requantise(sum_i w_i * x_i + b)

with the weights and activations stored as int8 and the accumulation in
int32.  Every step is integer arithmetic, so two implementations that use the
same rounding rule produce identical bits, and the scale that reaches the CDF
table lookup is identical.

Quantisation is uniform and symmetric:

    real = q * s                    (per-tensor scale s)
    q    = clamp(round(real / s), -127, 127)

requantise with the standard gemmlowp-style rounding of a fixed-point
multiplier, and round-half-to-even, so a C port that does the same gets the
same integers.

The reference here is slow (plain Python over int8 tensors).  It exists to
prove the scheme is reproducible and to generate the golden data the C
decoder is tested against; it is not the decoder's speed path.
"""

from __future__ import annotations

import torch
import torch.nn as nn
import torch.nn.functional as F

INT8_MIN, INT8_MAX = -127, 127
# fractional bits of the requantisation multiplier
FRAC_BITS = 31


def _round_half_even(x):
    return torch.round(x)   # torch.round is half-to-even


def quantise_per_tensor(x, bits=8):
    """Symmetric per-tensor int8 quantisation.  Returns (q int8, scale float)."""
    qmax = 2 ** (bits - 1) - 1
    amax = float(x.abs().max())
    scale = amax / qmax if amax > 0 else 1.0
    q = torch.clamp(_round_half_even(x / scale), -qmax, qmax).to(torch.int8)
    return q, scale


def quantise_per_channel(w, bits=8):
    """Per-output-channel int8 weights: returns (q int8, scales float[cout]).

    Conv weights are (cout, cin, kh, kw); each output channel gets its own
    scale so a large dynamic range in one filter does not crush another.
    """
    qmax = 2 ** (bits - 1) - 1
    cout = w.shape[0]
    flat = w.reshape(cout, -1)
    amax = flat.abs().amax(dim=1)
    scales = torch.where(amax > 0, amax / qmax, torch.ones_like(amax))
    q = torch.clamp(_round_half_even(flat / scales[:, None]), -qmax, qmax)
    return q.reshape(w.shape).to(torch.int8), scales


def requantise(acc, multiplier, shift, out_scale_zero_point=0):
    """int32 accumulator -> int8 via a fixed-point multiplier.

    acc is int32; the real result is acc * 2^-(shift) * multiplier, rounded
    half to even.  multiplier is a positive integer in [2^(FRAC_BITS-1), 2^FRAC_BITS).
    C mirrors exactly this with a 64-bit multiply and a rounding shift.
    """
    # acc * multiplier in int64 to avoid overflow, then round-shift
    v = acc.to(torch.int64) * int(multiplier)
    # arithmetic shift with round-half-to-even: add half then shift
    half = 1 << (shift - 1)
    # round half to even: (v + half - ((v >> shift) & 1)) >> shift
    q = (v + half - ((v >> shift) & 1)) >> shift
    q = q + out_scale_zero_point
    return torch.clamp(q, INT8_MIN, INT8_MAX).to(torch.int8)


class IntConv(nn.Module):
    """A Conv2d whose forward is integer: int8 in, int8 out.

    Holds the quantised weight (int8, per output channel), its per-channel
    scales, the quantised bias (int32, folded into the accumulator) and the
    requantisation multipliers that bring the int32 accumulator back to int8.
    forward() runs the same integer steps the C decoder will.
    """

    def __init__(self, conv, in_scale, out_bits=8):
        super().__init__()
        self.stride = conv.stride
        self.padding = conv.padding
        self.groups = conv.groups
        wq, w_scales = quantise_per_channel(conv.weight.detach())
        self.register_buffer("wq", wq)                    # int8 (cout, cin, kh, kw)
        self.register_buffer("w_scales", w_scales)        # float (cout,)
        self.in_scale = in_scale
        self.out_bits = out_bits
        # bias as int32 in the accumulator's integer domain: b / (in_scale * w_scale)
        b = conv.bias.detach()
        bq = _round_half_even(b / (w_scales * in_scale)).to(torch.int32)
        self.register_buffer("bq", bq)
        self.out_scale = None   # set by calibrate()

    def calibrate(self, x_int8):
        """Pick out_scale so the layer's integer output spans int8, and derive
        the requantisation multiplier/shift.  Call once on representative
        input; the result is exported and frozen."""
        acc = self._accumulate(x_int8)
        # real value = acc * in_scale * w_scale ; choose out_scale = max|real| / 127
        real = acc.to(torch.float64) * self.w_scales.view(1, -1, 1, 1) * self.in_scale
        amax = float(real.abs().max())
        self.out_scale = amax / INT8_MAX if amax > 0 else 1.0
        # multiplier/shift such that acc * w_scale * in_scale / out_scale
        #   == acc * m * 2^-shift, per output channel
        m = (self.w_scales.to(torch.float64) * self.in_scale / self.out_scale)
        self.register_buffer("multiplier", self._fixed_multiplier(m))
        return self.out_scale

    @staticmethod
    def _fixed_multiplier(m):
        """float multiplier -> integer in [2^(FRAC_BITS-1), 2^FRAC_BITS)."""
        m = torch.clamp(m, min=1e-12)
        shift = FRAC_BITS
        mult = torch.round(m * (1 << shift)).to(torch.int64)
        return mult.clamp(min=1, max=(1 << shift) - 1)

    def _accumulate(self, x_int8):
        """int32 accumulator; convolution in int, bias added as int32."""
        acc = F.conv2d(x_int8.to(torch.int32), self.wq.to(torch.int32),
                       bias=self.bq, stride=self.stride, padding=self.padding,
                       groups=self.groups)
        return acc

    def forward(self, x_int8):
        if self.out_scale is None:
            raise RuntimeError("IntConv.calibrate() must run before forward")
        acc = self._accumulate(x_int8)
        # write the multiplier on the channel axis implicitly: acc (N,cout,H,W)
        v = acc.to(torch.int64)
        mult = self.multiplier.view(1, -1, 1, 1)
        v = v * mult
        shift = FRAC_BITS
        half = 1 << (shift - 1)
        q = (v + half - ((v >> shift) & 1)) >> shift
        return torch.clamp(q, INT8_MIN, INT8_MAX).to(torch.int8)
