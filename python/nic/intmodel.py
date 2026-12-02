"""Integer versions of the networks that produce an entropy-model scale.

The scale that selects a CDF table must be identical in every implementation.
Float convolution is not: PyTorch and C accumulate in different orders and
differ by ~4e-6 relative, which on a 768x512 picture crosses a table boundary
for a few of the ~290k symbols and desynchronises the stream.

So h_s, cc, sc and the group heads — pure Conv2d + ReLU + PixelShuffle — run
as integer networks: int8 weights and activations, int32 accumulation, int8
output.  The same arithmetic also runs g_s (the sub-pixel convs and the
residual bodies), where it only affects the picture, never the bitstream.

Why this is exactly reproducible where float is not:

- int8 x int8 products summed in int32 are exact and order-independent, so
  the accumulator is identical no matter how a port orders its loops.
- every conversion between int and float is a single IEEE-754 operation
  (one division to quantise the input, one multiply to dequantise the output),
  which is correctly rounded and therefore identical across platforms.  Only
  a *chain* of float operations drifts; a single one does not.
- the requantisation acc -> int8 is a 64-bit multiply and a round-half-to-even
  shift, all integer.

The C port in coding/nic_int.c uses the exported parameters and the same
arithmetic; tests/test_nic_int.c checks it symbol for symbol.
"""

from __future__ import annotations

import torch
import torch.nn.functional as F

from .intops import (FRAC_BITS, INT8_MAX, INT8_MIN, _round_half_even,
                     quantise_per_channel)

# A layer record after calibration: enough for forward and for export.
#   conv:  wq int8 (cout,cin,kh,kw), w_scales f32 (cout,), bq int32 (cout,),
#          mult int64 (cout,), in_scale f32, out_scale f32, stride, pad, groups
# The dtype of the integer buffers is what the file stores.


class IntLayer:
    """One integer convolution and the numbers that requantise it."""

    __slots__ = ("wq", "w_scales", "bq", "mult", "in_scale", "out_scale",
                 "stride", "pad", "groups", "cout", "cin", "k")


def _quant_input(x, s_in):
    """float -> int8 with the exported scale.  One division, correctly
    rounded, identical in C ((float)x / s_in then rint)."""
    return torch.clamp(_round_half_even(x / s_in), INT8_MIN, INT8_MAX).to(torch.int8)


def _accumulate(layer, x_int8):
    bias_i = layer.bq.view(1, -1, 1, 1)
    return F.conv2d(x_int8.to(torch.int32), layer.wq.to(torch.int32), bias=None,
                    stride=layer.stride, padding=layer.pad, groups=layer.groups) + bias_i


def _requant(acc, mult):
    """int32 accumulator, per-channel fixed-point multiplier -> int8."""
    v = acc.to(torch.int64) * mult.view(1, -1, 1, 1)
    shift = FRAC_BITS
    half = 1 << (shift - 1)
    q = (v + half - ((v >> shift) & 1)) >> shift
    return torch.clamp(q, INT8_MIN, INT8_MAX).to(torch.int8)


class IntConvChain:
    """A Conv(or Subpel)/ReLU stack run in integers.

    calibrate() fixes every scale from one representative input; forward()
    then runs the integer path and returns the dequantised float output, which
    is what the entropy model consumes.
    """

    def __init__(self, convs, subpel_flags):
        # convs: list of nn.Conv2d; subpel_flags[i]: apply PixelShuffle(2) after
        self.convs = convs
        self.subpel = subpel_flags
        self.layers = []
        self.relu_after = [False] * len(convs)
        # residual=True: the chain is a residual bottleneck body, and its output
        # is (dequantised conv result) + (the float input it was given).  The
        # add is one float op, so it rounds identically everywhere.
        self.residual = False

    @torch.no_grad()
    def calibrate(self, x, more=None):
        """x: float input from the float model.  `more`: optional extra inputs
        the chain also sees (e.g. the other half of a head), so the fixed
        scales cover all of them.  Returns the float output for x."""
        inputs = [x] + (more or [])
        self.layers = []
        cur = x
        for i, conv in enumerate(self.convs):
            # range of this layer's input over every calibration input
            amax = max(float(t.abs().max()) for t in inputs)
            s_in = amax / INT8_MAX if amax > 0 else 1.0
            layer = IntLayer()
            layer.in_scale = s_in

            wq, w_scales = quantise_per_channel(conv.weight.detach())
            layer.wq, layer.w_scales = wq, w_scales
            layer.cout, layer.cin = conv.out_channels, conv.in_channels
            layer.k = conv.kernel_size[0]
            layer.stride, layer.pad, layer.groups = conv.stride, conv.padding, conv.groups
            layer.bq = _round_half_even(conv.bias.detach() / (w_scales * s_in)).to(torch.int32)

            # output range over every calibration input, feeding this layer
            out_amax = 0.0
            outs = []
            for t in inputs:
                xq = _quant_input(t, s_in)
                acc = _accumulate(layer, xq)
                real = acc.to(torch.float64) * w_scales.view(1, -1, 1, 1) * s_in
                out_amax = max(out_amax, float(real.abs().max()))
                outs.append((acc, real))
            layer.out_scale = out_amax / INT8_MAX if out_amax > 0 else 1.0
            m = w_scales.to(torch.float64) * s_in / layer.out_scale
            layer.mult = torch.clamp(torch.round(m * (1 << FRAC_BITS)).to(torch.int64),
                                     min=1, max=(1 << FRAC_BITS) - 1)
            self.layers.append(layer)

            # advance every calibration input to the next layer's real input
            nxt = []
            for (acc, _real) in outs:
                yq = _requant(acc, layer.mult)
                t = yq.to(torch.float32) * layer.out_scale
                if self.subpel[i]:
                    t = F.pixel_shuffle(t, 2)
                if self.relu_after[i]:
                    t = F.relu(t)
                nxt.append(t)
            inputs = nxt
            cur = nxt[0]
        if self.residual:
            cur = cur + x
        return cur

    @torch.no_grad()
    def forward(self, x):
        """x: float input; quantised with the calibrated first-layer scale."""
        cur = _quant_input(x, self.layers[0].in_scale)
        out = None
        for i, layer in enumerate(self.layers):
            acc = _accumulate(layer, cur)
            q = _requant(acc, layer.mult)
            if self.subpel[i]:
                q = F.pixel_shuffle(q, 2)
            out = q.to(torch.float32) * layer.out_scale
            if self.relu_after[i]:
                out = F.relu(out)
            if i + 1 < len(self.layers):
                cur = _quant_input(out, self.layers[i + 1].in_scale)
        if self.residual:
            out = out + x
        return out


def chain_from_subpel(subpel_modules):
    """Build an IntConvChain from a list of SubpelConv or Conv2d."""
    convs, flags, relus = [], [], []
    for mod in subpel_modules:
        if isinstance(mod, torch.nn.Sequential) and len(mod) == 2:
            convs.append(mod[0]); flags.append(True)
        else:
            convs.append(mod); flags.append(False)
    return IntConvChain(convs, flags)
