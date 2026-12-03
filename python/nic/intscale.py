"""The integer scale path of arch 2: h_s, cc, sc and the group heads.

Built from a trained GroupedHyperprior.  Calibration runs the real forward
pass in dependency order, feeding each chain its predecessor's integer output,
so every layer's int8 scale is fixed from the values it will actually see.

After calibrate(), forward_encode_stateless() and the decode helpers produce
exactly reproducible scales; the C decoder shares the exported parameters and
the same integer arithmetic (intmodel.py describes why that is bit-exact).
"""

from __future__ import annotations

import numpy as np
import torch
import torch.nn.functional as F

from .intmodel import IntConvChain


def _chain(specs):
    """specs: [(name, conv_module, subpel, relu)] -> IntConvChain with names.
    A SubpelConv is a Sequential(Conv2d, PixelShuffle); we keep the Conv2d."""
    convs = []
    for (_, c, _, _) in specs:
        convs.append(c[0] if isinstance(c, torch.nn.Sequential) else c)
    ch = IntConvChain(convs, [sp for (_, _, sp, _) in specs])
    ch.relu_after = [r for (_, _, _, r) in specs]
    ch.names = [n for (n, _, _, _) in specs]
    return ch


class IntScaleModel:
    def __init__(self, model):
        self.model = model
        self.M, self.N = model.M, model.N
        self.ctx = model.ctx
        self.groups = list(model.groups)
        self.hidden = model.hidden
        self.hs = _chain([
            ("hs.0", model.h_s[0], True, True),
            ("hs.2", model.h_s[2], True, True),
            ("hs.4", model.h_s[4], False, False),
        ])
        n = len(self.groups)
        self.cc = [None] * n
        self.sc = [None] * n
        self.head = [None] * n
        for k in range(n):
            if k:
                self.cc[k] = _chain([
                    ("cc.%d.0" % (k - 1), model.cc[k - 1][0], False, True),
                    ("cc.%d.2" % (k - 1), model.cc[k - 1][2], False, False),
                ])
            self.sc[k] = _chain([("sc.%d" % k, model.sc[k], False, False)])
            self.head[k] = _chain([
                ("head.%d.0" % k, model.head[k][0], False, True),
                ("head.%d.2" % k, model.head[k][2], False, True),
                ("head.%d.4" % k, model.head[k][4], False, False),
            ])
        # g_s sub-pixel stages (the four k=3 convs that dominate g_s time);
        # they are pure conv + PixelShuffle, no residual, so a plain chain
        # suffices.  The residual blocks between them also run in int8; each is
        # a 1x1 / 3x3 / 1x1 body whose output is added back to its float input.
        self.gs_sub = [
            _chain([("gss%d" % i, model.g_s[2 + i * (model.res_blocks + 1)][0], True, False)])
            for i in range(4)
        ]
        self.gs_res = [[] for _ in range(3)]
        for st in range(3):
            base = 2 + st * (model.res_blocks + 1) + 1
            for b in range(model.res_blocks):
                body = model.g_s[base + b].body
                ch = _chain([
                    ("gsr%d_%d.0" % (st, b), body[0], False, True),
                    ("gsr%d_%d.1" % (st, b), body[2], False, True),
                    ("gsr%d_%d.2" % (st, b), body[4], False, False),
                ])
                ch.residual = True
                self.gs_res[st].append(ch)
        self.calibrated = False

    # ---------------------------------------------------------- calibrate

    @torch.no_grad()
    def calibrate(self, pictures):
        """pictures: uint8 HxWx3 or float 1x3xHxW.  Runs the float model to get
        y and z_hat, then walks the integer chains in dependency order, each
        calibrated on the integer output of its predecessors."""
        from .model import pad_to_align, anchor_mask
        first = True
        for pic in pictures:
            if isinstance(pic, np.ndarray):
                x = torch.from_numpy(pic.copy()).permute(2, 0, 1)[None].float() / 255
            else:
                x = pic
            x = pad_to_align(x)
            y = self.model.g_a(x)
            z = self.model.h_a(y)
            med = self.model.entropy_bottleneck.medians().view(1, -1, 1, 1)
            z_hat = torch.round(z - med) + med

            hyper = self.hs.calibrate(z_hat) if first else self.hs.forward(z_hat)
            hh, ww = hyper.shape[2], hyper.shape[3]
            a = anchor_mask(hh, ww, hyper.device).to(hyper.dtype)
            zero = torch.zeros(1, self.ctx, hh, ww)
            hats = []
            for k, yk in enumerate(y.split(self.groups, dim=1)):
                ctx = [hyper]
                if k:
                    cc_in = torch.cat(hats, dim=1)
                    ctx.append(self.cc[k].calibrate(cc_in) if first
                               else self.cc[k].forward(cc_in))
                # spatial context: anchors of this group, from the float path's
                # own reconstruction so sc sees a realistic anchor map
                hat_float = self._float_group_hat(k, yk, ctx, a, hh, ww)
                anch = hat_float * a
                sc_out = self.sc[k].calibrate(anch) if first else self.sc[k].forward(anch)
                cat0 = torch.cat(ctx + [zero], dim=1)
                cat1 = torch.cat(ctx + [sc_out], dim=1)
                if first:
                    self.head[k].calibrate(cat0, more=[cat1])
                hats.append(hat_float)
            if first:
                self._calibrate_gs(y, hyper, hats, hh, ww, a)
            first = False
        self.calibrated = True
        return self

    @torch.no_grad()
    def _calibrate_gs(self, y, hyper, hats, hh, ww, a):
        """Run the float g_s to get each sub-pixel stage's real input, and fix
        the integer chain there.  The activation scale at each stage must cover
        what synthesis actually feeds it, not a random tensor."""
        g = self.model.g_s
        rb = self.model.res_blocks
        cur = torch.cat(hats, dim=1)       # y_hat, the g_s input
        cur = g[0](cur)
        cur = g[1](cur)
        for i in range(4):
            base = 2 + i * (rb + 1)
            cur = self.gs_sub[i].calibrate(cur)  # calibrate on this stage's input
            # advance through the residual blocks that follow, the same way the
            # decoder will (int8 body added to the float input)
            if i < 3:
                for b in range(rb):
                    self.gs_res[i][b].calibrate(cur)
                    cur = self.gs_res[i][b].forward(cur)

    @torch.no_grad()
    def gs_subpel(self, i, x):
        """Integer sub-pixel stage i on a float input; returns float, already
        pixel-shuffled, matching g_s[2 + i*(rb+1)]."""
        return self.gs_sub[i].forward(x)

    @torch.no_grad()
    def synthesize(self, y_hat, model=None):
        """g_s with its sub-pixel convs and residual bodies in integers, exactly
        the order the C decoder runs (coding/nic_grouped.c grouped_synthesize).
        The Swin blocks stay float, as they do there.

        model: unused now that the residual bodies are integer too; kept so
        callers that pass a dequantised copy still work."""
        m = model or self.model
        g = m.g_s
        rb = m.res_blocks
        cur = g[1](g[0](y_hat))
        for i in range(4):
            cur = self.gs_sub[i].forward(cur)
            if i < 3:
                for b in range(rb):
                    cur = self.gs_res[i][b].forward(cur)
        return cur

    @torch.no_grad()
    def _float_group_hat(self, k, yk, ctx, a, hh, ww):
        """The float model's y_hat for group k, from the same ctx; used to
        calibrate sc and to feed the next group's cc."""
        zero = torch.zeros(1, self.ctx, hh, ww)
        mean, scale = self.model._params(k, ctx, zero)
        ha, _ = self.model.gaussian(yk, mean, scale)
        mean, scale = self.model._params(k, ctx, self.model.sc[k](ha * a))
        hn, _ = self.model.gaussian(yk, mean, scale)
        return ha * a + hn * (1 - a)

    # ------------------------------------------------------------- forward

    @torch.no_grad()
    def hyper(self, z_hat):
        return self.hs.forward(z_hat)

    @torch.no_grad()
    def chan_context(self, k, hats):
        return None if k == 0 else self.cc[k].forward(torch.cat(hats, dim=1))

    @torch.no_grad()
    def spatial_context(self, k, anchors):
        return self.sc[k].forward(anchors)

    @torch.no_grad()
    def params(self, k, ctx_and_spat):
        """ctx_and_spat: list of tensors [trunk, optional cc, spat] to concat."""
        return self.head[k].forward(torch.cat(ctx_and_spat, dim=1)).chunk(2, dim=1)


# --------------------------------------------------------------- export

def export_scale_net_bytes(scale_net):
    """Serialise the integer scale networks as a second NICW block the C
    decoder appends after the float model.

    Each chain (h_s, cc_k, sc_k, head_k) contributes, per conv layer:
      <chain>.<i>.wq      i8   (cout, cin, kh, kw)
      <chain>.<i>.wscale  f32  (cout,)
      <chain>.<i>.bq      i32  (cout,)
      <chain>.<i>.mult    i64  (cout,)
      <chain>.<i>.iscale  f32  (1,)   input activation scale
      <chain>.<i>.oscale  f32  (1,)   output activation scale
    plus one i32 tensor "intmeta" = [M, N, ctx, hidden, ngroups, groups...]
    and, per chain, the layer count and per-layer kick (subpel, relu) flags
    are implied by the chain name and geometry (see coding/nic_int.c).
    """
    import numpy as np
    from .export import serialize

    m = scale_net.model
    tensors = [("intmeta", np.array([scale_net.M, scale_net.N, scale_net.ctx,
                                     scale_net.hidden, len(scale_net.groups)] +
                                    list(scale_net.groups), dtype=np.int32))]

    chains = [("hs", scale_net.hs)]
    for k in range(len(scale_net.groups)):
        if scale_net.cc[k] is not None:
            chains.append(("cc%d" % (k - 1), scale_net.cc[k]))
        chains.append(("sc%d" % k, scale_net.sc[k]))
        chains.append(("head%d" % k, scale_net.head[k]))
    for i, ch in enumerate(scale_net.gs_sub):
        chains.append(("gss%d" % i, ch))
    for st, blks in enumerate(scale_net.gs_res):
        for b, ch in enumerate(blks):
            chains.append(("gsr%d_%d" % (st, b), ch))
    for cname, ch in chains:
        for i, layer in enumerate(ch.layers):
            p = "%s.%d" % (cname, i)
            tensors.append((p + ".wq", layer.wq.to(torch.int8).numpy()))
            # transposed weights (kh*kw, cout, cin) for the NHWC maddubs and
            # GPU paths.  A 1x1 layer only gets it for the g_s chains: the 1x1
            # GEMM operand is the better CPU layout there, so the copy would
            # be dead weight in the file.
            if cname.startswith("gss") or cname.startswith("gsr") or layer.k > 1:
                k = layer.k
                # wq is (cout, cin, k, k); -> (k*k, cout, cin)
                wt = layer.wq.permute(2, 3, 0, 1).reshape(k * k, layer.cout, layer.cin)
                tensors.append((p + ".wqT", wt.contiguous().to(torch.int8).numpy()))
            tensors.append((p + ".wscale", layer.w_scales.float().numpy()))
            tensors.append((p + ".bq", layer.bq.to(torch.int32).numpy()))
            tensors.append((p + ".mult", layer.mult.to(torch.int64).numpy()))
            tensors.append((p + ".iscale", np.array([layer.in_scale], dtype=np.float32)))
            tensors.append((p + ".oscale", np.array([layer.out_scale], dtype=np.float32)))
            # per-layer post-ops: bit 0 subpel, bit 1 relu, bit 2 residual add
            # (the residual flag belongs to the chain, applied after the last
            # layer, so it is carried on every layer's kick and read from the
            # last one)
            kick = ((1 if ch.subpel[i] else 0) | (2 if ch.relu_after[i] else 0) |
                    (4 if ch.residual else 0))
            tensors.append((p + ".kick", np.array([kick], dtype=np.int32)))
    return serialize(tensors)
