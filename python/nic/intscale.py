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
            first = False
        self.calibrated = True
        return self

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
    for cname, ch in chains:
        for i, layer in enumerate(ch.layers):
            p = "%s.%d" % (cname, i)
            tensors.append((p + ".wq", layer.wq.to(torch.int8).numpy()))
            tensors.append((p + ".wscale", layer.w_scales.float().numpy()))
            tensors.append((p + ".bq", layer.bq.to(torch.int32).numpy()))
            tensors.append((p + ".mult", layer.mult.to(torch.int64).numpy()))
            tensors.append((p + ".iscale", np.array([layer.in_scale], dtype=np.float32)))
            tensors.append((p + ".oscale", np.array([layer.out_scale], dtype=np.float32)))
            # per-layer post-ops: bit 0 subpel, bit 1 relu
            kick = (1 if ch.subpel[i] else 0) | (2 if ch.relu_after[i] else 0)
            tensors.append((p + ".kick", np.array([kick], dtype=np.int32)))
    return serialize(tensors)
